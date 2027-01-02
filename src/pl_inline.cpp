#include "pl_inline.hpp"

#include "pl_batch.hpp"
#include "pl_connection.hpp"
#include "pl_effects.hpp"
#include "pl_function.hpp"
#include "pl_grammar.hpp"
#include "pl_marks.hpp"
#include "pl_operators.hpp"
#include "pl_storage.hpp"
#include "pl_threads.hpp"
#include "pl_variables.hpp"

#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <algorithm>

namespace plducksql {

bool IsPlSettingOn(ClientContext &context, const char *name) {
	Value value;
	return !context.TryGetCurrentSetting(Identifier(name), value) || value.IsNull() || BooleanValue::Get(value);
}

bool IsConsistent(const Expression &expression) {
	bool result = expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION ||
	              expression.Cast<BoundFunctionExpression>().Function().GetStability() == FunctionStability::CONSISTENT;
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](const Expression &child) { result = result && IsConsistent(child); });
	return result;
}

namespace {

constexpr const char *INLINING = "plducksql_inlining";
//! Of bodies in each other. What is deeper is planned when it runs
constexpr const idx_t MAX_BODIES = 16;

struct InlinedBody {
	const PlStoredObject &object;
	identifier_map_t<Value> variables;
};

//! The bodies whose queries are bound at this moment, the innermost one last
struct InliningState : public ClientContextState {
	vector<reference<const InlinedBody>> bodies;
};

//! For as long as it lives, the names in a context are those of the author: the search path, and none of the temporary
//! tables of the caller. A binder keeps the context of its statement, so that one cannot be another
class AuthorNames {
public:
	AuthorNames(ClientContext &context, ClientContext &home, InliningState &state, const InlinedBody &body)
	    : data(ClientData::Get(context)), home(ClientData::Get(home)), state(state) {
		state.bodies.push_back(body);
		Swap();
	}
	~AuthorNames() {
		Swap();
		state.bodies.pop_back();
	}

private:
	void Swap() {
		std::swap(data.catalog_search_path, home.catalog_search_path);
		std::swap(data.default_database, home.default_database);
		std::swap(data.temporary_objects, home.temporary_objects);
	}

	ClientData &data;
	ClientData &home;
	InliningState &state;
};

//! What a body computes before its query, when that is known without running anything
class Variables {
public:
	Variables(ClientContext &home, const PlTableCall &call) : home(home) {
		for (idx_t i = 0; i < call.arguments.size(); i++) {
			auto &parameter = call.signature.parameters[i];
			Declare(parameter.name, call.signature.name, parameter.type, call.arguments[i]);
		}
	}

	vector<PlQueryVariable> names;
	vector<Value> values;

	//! False: the body has to run
	bool Read(const PlBlock &block) {
		for (auto &variable : block.variables) {
			if (variable.is_table || variable.is_transaction || variable.IsRecord()) {
				return false;
			}
			auto type = variable.type;
			Binder::CreateBinder(home)->BindLogicalType(type);
			auto value = Value(type);
			if (variable.value && !Compute(*variable.value, type, value)) {
				return false;
			}
			Declare(variable.name, block.label, type, std::move(value));
		}
		return true;
	}

	bool Assign(const PlAssign &assign) {
		if (!assign.expression || assign.targets.size() != 1) {
			return false;
		}
		for (idx_t i = 0; i < names.size(); i++) {
			if (names[i].name == assign.targets[0]) {
				return Compute(*assign.expression, names[i].type, values[i]);
			}
		}
		return false;
	}

private:
	void Declare(const Identifier &name, const Identifier &label, const LogicalType &type, Value value) {
		visible.push_back({name, names.size(), label});
		types.push_back(type);
		names.push_back({name, type, label});
		values.push_back(std::move(value));
	}

	bool Compute(const ParsedExpression &expression, const LogicalType &type, Value &result) {
		if (expression.HasSubquery()) {
			return false;
		}
		StatementProperties properties;
		auto bound = BindPlExpression(home, expression.Copy(), type, visible, types, properties);
		if (!properties.IsReadOnly() || properties.always_require_rebind || !IsConsistent(*bound)) {
			return false;
		}
		DataChunk row;
		if (!types.empty()) {
			row.Initialize(home, types, 1);
			for (idx_t i = 0; i < values.size(); i++) {
				row.data[i].SetValue(0, values[i]);
			}
		}
		row.SetChildCardinality(1);
		Vector computed(type, 1);
		ExpressionExecutor executor(home, *bound);
		executor.ExecuteExpression(row, computed);
		result = computed.GetValue(0);
		return true;
	}

	ClientContext &home;
	vector<PlVisibleVariable> visible;
	vector<LogicalType> types;
};

//! The query of a body that is assignments, one RETURN QUERY and maybe a RETURN
unique_ptr<SQLStatement> ReadBody(PlBlock &block, Variables &variables) {
	if (!block.handlers.empty() || !variables.Read(block)) {
		return nullptr;
	}
	auto &statements = block.statements;
	idx_t current = 0;
	for (; current < statements.size() && statements[current]->type == PlNodeType::ASSIGN; current++) {
		if (!variables.Assign(statements[current]->Cast<PlAssign>())) {
			return nullptr;
		}
	}
	if (current == statements.size() || statements[current]->type != PlNodeType::RETURN_ROWS) {
		return nullptr;
	}
	auto &rows = statements[current++]->Cast<PlReturnRows>();
	if (!rows.query || rows.query->type != StatementType::SELECT_STATEMENT) {
		return nullptr;
	}
	if (current < statements.size()) {
		if (current + 1 != statements.size() || statements[current]->type != PlNodeType::EXIT) {
			return nullptr;
		}
		auto &exit = statements[current]->Cast<PlExit>();
		if (exit.kind != PlExitKind::RETURN || exit.condition) {
			return nullptr;
		}
	}
	return std::move(rows.query);
}

//! What looks at the names of the session when it runs: they are those of the caller by then
bool AsksForNames(const Expression &expression) {
	static const identifier_set_t NAMES {Identifier("current_schema"),   Identifier("current_schemas"),
	                                     Identifier("current_database"), Identifier("in_search_path"),
	                                     Identifier("current_setting"),  Identifier("current_query")};
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY) {
		// DuckDB has not made a part of the plan of it, so nobody looks into it
		return true;
	}
	bool result = false;
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &call = expression.Cast<BoundFunctionExpression>();
		result = NAMES.count(call.Function().GetName()) > 0;
		if (call.Function().HasBindLambdaCallback() && call.BindInfo()) {
			auto lambda = call.BindInfo()->Cast<LambdaFunctionData>().GetLambdaExpression();
			result = result || (lambda && AsksForNames(*lambda));
		}
	}
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](const Expression &child) { result = result || AsksForNames(child); });
	return result;
}

//! Whether the plan gives the same in the context of the caller. Of the functions in FROM only known ones do:
//! duckdb_tables() would list the temporary tables of the caller
bool IsPortable(LogicalOperator &plan) {
	if (plan.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = plan.Cast<LogicalGet>();
		auto &name = get.function.GetName();
		if (!get.GetTable() && !IsReadingTableFunction(name) && name != Identifier(PL_ROWS_IMMUTABLE) &&
		    name != Identifier(PL_ROWS_STABLE) && name != Identifier(PL_ROWS_VOLATILE)) {
			return false;
		}
	}
	bool result = true;
	LogicalOperatorVisitor::EnumerateExpressions(
	    plan, [&](unique_ptr<Expression> *expression) { result = result && !AsksForNames(**expression); });
	for (auto &child : plan.children) {
		result = result && IsPortable(*child);
	}
	return result;
}

unique_ptr<LogicalOperator> BindBody(Binder &binder, const PlTableCall &call, TableIndex table_index,
                                     InliningState &state) {
	auto &rows = call.signature.returns_rows;
	if (!rows) {
		return nullptr;
	}
	auto &columns = StructType::GetChildTypes(*rows);
	auto &context = binder.context;
	PlConnection connection(context, call.path);
	auto &home = connection.GetContext();
	auto block = ParsePlFunctionBody(home, call.object.body, call.signature);
	MarkPlNames(*block, call.object.body, call.signature);
	Variables variables(home, call);
	auto query = ReadBody(*block, variables);
	if (!query) {
		return nullptr;
	}
	InlinedBody body {call.object, {}};
	for (auto &used : MarkVariables(*query, variables.names).used) {
		body.variables[used.parameter] = variables.values[used.index];
	}
	query->named_param_map.clear();

	auto query_binder = Binder::CreateBinder(context, binder, BinderType::VIEW_BINDER);
	query_binder->SetCanContainNulls(true);
	query_binder->macro_binding = nullptr;
	query_binder->lambda_bindings = nullptr;
	BoundStatement bound;
	{
		const AuthorNames names(context, home, state, body);
		// a view around the call has set the path of its own
		query_binder->EntryRetriever().SetSearchPath(call.path);
		bound = query_binder->Bind(*query->Cast<SelectStatement>().node);
	}
	auto &properties = binder.GetStatementProperties();
	if (!query_binder->correlated_columns.empty() || !properties.IsReadOnly() || ReadsRemote(context, properties) ||
	    bound.types.size() != columns.size() || !IsPortable(*bound.plan)) {
		return nullptr;
	}
	auto bindings = bound.plan->GetColumnBindings();
	vector<unique_ptr<Expression>> expressions;
	for (idx_t i = 0; i < columns.size(); i++) {
		if (BoundCastExpression::CastCanThrow(bound.types[i], columns[i].second, false)) {
			// its error must come also when nobody reads the column
			return nullptr;
		}
		expressions.push_back(BoundCastExpression::AddCastToType(
		    context, make_uniq<BoundColumnRefExpression>(bound.types[i], bindings[i]), columns[i].second));
	}
	auto result = make_uniq<LogicalProjection>(table_index, std::move(expressions));
	result->children.push_back(std::move(bound.plan));
	return std::move(result);
}

} // namespace

optional_ptr<const Value> FindInlinedVariable(ClientContext &context, const Identifier &parameter) {
	auto state = context.registered_state->Get<InliningState>(INLINING);
	if (!state || state->bodies.empty()) {
		return nullptr;
	}
	auto &variables = state->bodies.back().get().variables;
	auto entry = variables.find(parameter);
	return entry == variables.end() ? nullptr : optional_ptr<const Value>(entry->second);
}

unique_ptr<LogicalOperator> PlanPlBody(Binder &binder, const PlTableCall &call, TableIndex table_index) {
	auto &context = binder.context;
	if (!IsPlSettingOn(context, PL_INLINE_SETTING) || !IsPlSettingOn(context, PL_OPTIMIZER_SETTING) ||
	    HasPlThreadLimit(context) || call.signature.no_parallel) {
		return nullptr;
	}
	auto state = context.registered_state->GetOrCreate<InliningState>(INLINING);
	// a function that calls itself would never end
	auto is_open = std::any_of(state->bodies.begin(), state->bodies.end(), [&](const InlinedBody &body) {
		return body.object.body == call.object.body &&
		       Value::NotDistinctFrom(body.object.header.ToValue(), call.object.header.ToValue());
	});
	if (is_open || state->bodies.size() >= MAX_BODIES) {
		return nullptr;
	}
	auto &properties = binder.GetStatementProperties();
	const auto outer = properties;
	// only what the body does
	properties.read_databases.clear();
	properties.modified_databases.clear();
	unique_ptr<LogicalOperator> result;
	ErrorData error;
	try {
		result = BindBody(binder, call, table_index, *state);
	} catch (std::exception &ex) {
		error = ErrorData(ex);
	}
	if (error.HasError() &&
	    (error.Type() == ExceptionType::INTERRUPT || Exception::InvalidatesDatabase(error.Type()))) {
		error.Throw();
	}
	if (!result) {
		// the call runs the body. An error comes again there, with its place
		properties = outer;
		return nullptr;
	}
	properties.read_databases.insert(outer.read_databases.begin(), outer.read_databases.end());
	properties.modified_databases = outer.modified_databases;
	return result;
}

void RegisterPlInline(ExtensionLoader &loader) {
	DBConfig::GetConfig(loader.GetDatabaseInstance())
	    .AddExtensionOption(
	        Identifier(PL_INLINE_SETTING),
	        "Whether the query of a plducksql function with rows becomes a part of the plan that calls it",
	        LogicalType::BOOLEAN, Value::BOOLEAN(true));
}

} // namespace plducksql
