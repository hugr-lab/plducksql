#include "pl_function.hpp"

#include "pl_connection.hpp"
#include "pl_executor.hpp"
#include "pl_grammar.hpp"
#include "pl_inline.hpp"
#include "pl_operators.hpp"
#include "pl_storage.hpp"
#include "pl_threads.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

#include <algorithm>

namespace plducksql {

namespace {

//! Of contexts: a call takes one, and one more for its queries. A function that calls itself takes the stack of the
//! thread, 512 KB in a worker of DuckDB on macOS
constexpr const idx_t MAX_DEPTH = 48;
//! How often a call starts again when an error elsewhere stopped its query
constexpr const idx_t MAX_ATTEMPTS = 100;

//===--------------------------------------------------------------------===//
// The call
//===--------------------------------------------------------------------===//
struct CallData : public FunctionData {
	PlHeader header;
	string body;
	vector<CatalogSearchEntry> path;
	PlSignature signature;

	//! Compiled at the first call and not when it is bound: a function that calls itself would never end
	mutable mutex lock;
	mutable shared_ptr<PlProgram> program;

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<CallData>();
		result->header = header;
		result->body = body;
		result->path = path;
		result->signature = signature;
		const lock_guard<mutex> guard(lock);
		result->program = program;
		return std::move(result);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<CallData>();
		auto &others = other.signature.parameters;
		for (idx_t i = 0; i < signature.parameters.size(); i++) {
			// ANY has that of the argument
			if (i >= others.size() || signature.parameters[i].type != others[i].type) {
				return false;
			}
		}
		return body == other.body && Value::NotDistinctFrom(header.ToValue(), other.header.ToValue());
	}

	//! In a context where the names are those of the author
	const PlProgram &GetProgram(ClientContext &home) const {
		const lock_guard<mutex> guard(lock);
		if (!program) {
			auto block = ParsePlFunctionBody(home, body, signature);
			program = CompilePlBody(home, std::move(block), body, signature);
		}
		return *program;
	}
};

unique_ptr<CallData> ReadCall(ClientContext &context, const Value &body, const Value &header) {
	CheckDuckDBSource(DuckDB::SourceID());
	auto result = make_uniq<CallData>();
	result->header = PlHeader::FromValue(header);
	result->body = StringValue::Get(body);
	if (result->header.kind == PlHeader::PROCEDURE) {
		throw BinderException("\"%s\" is a procedure: use CALL %s(..)", result->header.name, result->header.name);
	}
	result->path = GetAuthorPath(context, result->header, result->body);
	PlConnection home(context, result->path);
	result->signature = result->header.GetSignature(home.GetContext());
	return result;
}

//! The arguments get the types of the parameters here, before DuckDB casts them
void ResolveCall(ResolveScalarFunctionTypesInput &input) {
	auto call = ReadCall(input.GetClientContext(), input.GetNonNullConstant(0), input.GetNonNullConstant(1));
	auto &function = input.GetBoundFunction();
	auto &arguments = function.GetArguments();
	auto &parameters = call->signature.parameters;
	auto &signature = call->signature;
	if (input.GetArgumentCount() != parameters.size() + 2 || (!signature.returns && !signature.returns_rows)) {
		throw BinderException("the header of the function \"%s\" is damaged, create it again", call->header.name);
	}
	arguments.resize(2);
	for (idx_t i = 0; i < parameters.size(); i++) {
		if (IsMissingArgument(input.GetArgumentType(i + 2))) {
			throw BinderException("the function \"%s\" needs the parameter \"%s\"", call->header.name,
			                      parameters[i].name.GetIdentifierName());
		}
		parameters[i].SetArgumentType(input.GetArgumentType(i + 2));
		arguments.push_back(parameters[i].type);
	}
	function.SetReturnType(signature.returns_rows ? LogicalType::LIST(*signature.returns_rows) : *signature.returns);
	if (input.GetClientContext().internal_depth > 0) {
		// DuckDB computes a call with constants while it plans, and once more when that fails: twice at each level of a
		// function that calls itself. The header still says that one call serves equal arguments
		function.SetStability(FunctionStability::VOLATILE);
	}
}

unique_ptr<FunctionData> BindCall(BindScalarFunctionInput &input) {
	auto result = ReadCall(input.GetClientContext(), input.GetNonNullConstant(0), input.GetNonNullConstant(1));
	auto &arguments = input.GetBoundFunction().GetArguments();
	auto &parameters = result->signature.parameters;
	for (idx_t i = 0; i < parameters.size(); i++) {
		parameters[i].SetArgumentType(arguments[i + 2]);
	}
	return std::move(result);
}

void RunOneByOne(const CallData &call, const PlProgram &program, ClientContext &home, DataChunk &arguments, idx_t count,
                 Vector &result) {
	Vector values(result.GetType(), count);
	for (idx_t row = 0; row < count; row++) {
		PlExecutor executor(home, program, 1);
		for (idx_t i = 0; i < call.signature.parameters.size(); i++) {
			VectorOperations::Copy(arguments.data[i + 2], executor.frame.data[i], row + 1, row, 0);
		}
		executor.frame.SetChildCardinality(1);
		executor.Run();
		if (call.signature.returns_rows) {
			Vector list(result.GetType(), 1);
			executor.GetLists(list);
			VectorOperations::Copy(list, values, 1, 0, row);
		} else {
			VectorOperations::Copy(executor.frame.data[program.result_slot], values, 1, 0, row);
		}
	}
	FlatVector::SetSize(values, count_t(count));
	result.Reference(values);
}

void RunCall(const CallData &call, ClientContext &context, DataChunk &arguments, idx_t count, bool is_constant,
             Vector &result) {
	PlAlone alone(context, call.header.no_parallel);
	// not longer than this call: it must be gone before the transaction ends
	PlConnection home(context, call.path);
	alone.Enter(home.GetContext());
	auto &program = call.GetProgram(home.GetContext());
	if (program.is_row_by_row && count > 1) {
		return RunOneByOne(call, program, home.GetContext(), arguments, count, result);
	}
	PlExecutor executor(home.GetContext(), program, count);
	for (idx_t i = 0; i < call.signature.parameters.size(); i++) {
		VectorOperations::Copy(arguments.data[i + 2], executor.frame.data[i], count, 0, 0);
	}
	executor.frame.SetChildCardinality(count);
	executor.Run();
	Vector lists(result.GetType(), count);
	if (call.signature.returns_rows) {
		executor.GetLists(lists);
	}
	auto &value = call.signature.returns_rows ? lists : executor.frame.data[call.program->result_slot];
	if (is_constant) {
		result.Reference(value.GetValue(0), count_t(arguments.size()));
	} else {
		result.Reference(value);
	}
}

void ExecuteCall(DataChunk &arguments, ExpressionState &state, Vector &result) {
	auto &call = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<CallData>();
	auto &function = state.expr.Cast<BoundFunctionExpression>().Function();
	auto &context = state.GetContext();
	CheckPlDepth(context, "function", call.header.name);
	auto is_constant = function.GetName() != Identifier(PL_CALL_VOLATILE) && arguments.AllConstant();
	auto count = is_constant ? 1 : arguments.size();
	if (count == 0) {
		return;
	}
	RunPlFunction(context, true, [&]() { RunCall(call, context, arguments, count, is_constant, result); });
}

//===--------------------------------------------------------------------===//
// CREATE FUNCTION
//===--------------------------------------------------------------------===//
//! Goes through the functions a body calls, in its queries too
class BodyCheck : public PlVisitor {
public:
	explicit BodyCheck(ClientContext &context) : context(context) {
	}

	bool has_query = false;
	FunctionStability stability = FunctionStability::CONSISTENT;

	void VisitStatement(unique_ptr<SQLStatement> &statement) override {
		if (statement->type == StatementType::SELECT_STATEMENT) {
			Query(*statement->Cast<SelectStatement>().node);
		} else if (statement->type == StatementType::INSERT_STATEMENT) {
			// into a table variable, no other is allowed in a function
			Query(*statement->Cast<InsertStatement>().node);
		}
	}
	void VisitExpression(unique_ptr<ParsedExpression> &expression) override {
		Expression(*expression);
	}
	void VisitDynamicSql(PlDynamicSql &dynamic) override {
		has_query = true;
		// nobody knows what it will call
		AtLeast(FunctionStability::VOLATILE);
		PlVisitor::VisitDynamicSql(dynamic);
	}

private:
	void Query(QueryNode &node) {
		has_query = true;
		AtLeast(FunctionStability::CONSISTENT_WITHIN_QUERY);
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [&](unique_ptr<ParsedExpression> &expression) { Expression(*expression); });
	}

	void Expression(ParsedExpression &expression) {
		if (expression.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			Query(*expression.Cast<SubqueryExpression>().SubqueryMutable()->node);
		} else if (expression.GetExpressionClass() == ExpressionClass::FUNCTION) {
			Function(expression.Cast<FunctionExpression>().GetQualifiedName());
		}
		ParsedExpressionIterator::EnumerateChildren(expression,
		                                            [&](unique_ptr<ParsedExpression> &child) { Expression(*child); });
	}

	void Function(const QualifiedName &name) {
		auto in_from = Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_MACRO_ENTRY, name),
		                                 OnEntryNotFound::RETURN_NULL);
		if (in_from) {
			auto object = ReadPlObject(*in_from);
			AtLeast(object && object->volatility == "VOLATILE" ? FunctionStability::VOLATILE
			                                                   : FunctionStability::CONSISTENT_WITHIN_QUERY);
		}
		auto entry = Catalog::GetEntry(context, EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, name),
		                               OnEntryNotFound::RETURN_NULL);
		if (!entry) {
			return;
		}
		if (entry->type == CatalogType::SCALAR_FUNCTION_ENTRY) {
			auto &functions = entry->Cast<ScalarFunctionCatalogEntry>().functions;
			for (idx_t i = 0; i < functions.Size(); i++) {
				AtLeast(functions.GetFunctionByOffset(i)->GetStability());
			}
		} else if (entry->type == CatalogType::MACRO_ENTRY && visited.insert(*entry).second) {
			for (auto &macro : entry->Cast<ScalarMacroCatalogEntry>().macros) {
				Expression(*macro->Cast<ScalarMacroFunction>().expression->Copy());
			}
		}
	}

	void AtLeast(FunctionStability other) {
		if (other == FunctionStability::VOLATILE || stability == FunctionStability::CONSISTENT) {
			stability = other;
		}
	}

	ClientContext &context;
	reference_set_t<CatalogEntry> visited;
};

//! What a function becomes that is a single RETURN, or has assignments before it that go into its expression. Nothing
//! if that would change what a name in it means: a macro is looked at with the names of its caller
class Inliner {
public:
	//! The definition has the types as they were written, the signature has them bound
	Inliner(ClientContext &context, const PlFunctionDefinition &definition, const PlSignature &signature)
	    : context(context), definition(definition), signature(signature) {
	}

	unique_ptr<ParsedExpression> Inline(const PlBlock &block) {
		if (!block.handlers.empty() || block.statements.empty() || block.statements.back()->type != PlNodeType::EXIT) {
			return nullptr;
		}
		auto &exit = block.statements.back()->Cast<PlExit>();
		if (!exit.value || !signature.returns || !IsBuiltIn(definition.returns)) {
			return nullptr;
		}
		bool has_default = false;
		for (idx_t i = 0; i < definition.parameters.size(); i++) {
			// only the call sees that an argument is missing behind one with a default. ANY: a macro would see a
			// literal '1', which DuckDB takes for a number too
			if (signature.parameters[i].IsAny() || definition.parameters[i].mode == PlParameterMode::VARIADIC ||
			    !IsBuiltIn(definition.parameters[i].type) || (has_default && !definition.defaults[i])) {
				return nullptr;
			}
			has_default = has_default || definition.defaults[i];
		}
		if (!Assignments(block)) {
			return nullptr;
		}
		auto result = exit.value->Copy();
		Expression(result);
		for (auto &variable : variables) {
			// the error of a value that nobody reads would be lost
			is_possible = is_possible && variable.IsDone();
		}
		return is_possible ? make_uniq<CastExpression>(*signature.returns, std::move(result)) : nullptr;
	}

private:
	//! What stands for a variable at this point of the body
	struct Variable {
		Identifier name;
		LogicalType type;
		//! Not set: NULL
		unique_ptr<ParsedExpression> value;
		bool is_used = false;

		bool IsDone() const {
			return !value || is_used;
		}
	};

	bool Assignments(const PlBlock &block) {
		label = block.label;
		for (auto &variable : block.variables) {
			if (variable.is_table || variable.is_transaction || variable.IsRecord() || !IsBuiltIn(variable.type)) {
				return false;
			}
			auto type = variable.type;
			Binder::CreateBinder(context)->BindLogicalType(type);
			auto value = variable.value ? variable.value->Copy() : nullptr;
			if (value) {
				Expression(value);
			}
			variables.push_back({variable.name, std::move(type), std::move(value)});
		}
		for (idx_t i = 0; i + 1 < block.statements.size() && is_possible; i++) {
			if (block.statements[i]->type != PlNodeType::ASSIGN) {
				return false;
			}
			auto &assign = block.statements[i]->Cast<PlAssign>();
			if (!assign.expression || assign.targets.size() != 1) {
				return false;
			}
			auto value = assign.expression->Copy();
			Expression(value);
			auto target = std::find_if(variables.begin(), variables.end(),
			                           [&](const Variable &variable) { return variable.name == assign.targets[0]; });
			if (target == variables.end() || !target->IsDone()) {
				return false;
			}
			target->value = std::move(value);
			target->is_used = false;
		}
		return is_possible;
	}

	//! A value goes to one place: two would compute it twice. Not to one that may be skipped, where its error would be
	void Use(unique_ptr<ParsedExpression> &expression, Variable &variable) {
		if (!variable.value) {
			expression = make_uniq<CastExpression>(variable.type, ConstantExpression::FromValue(Value()));
			return;
		}
		if (variable.is_used || optional_depth > 0) {
			is_possible = false;
			return;
		}
		variable.is_used = true;
		expression = make_uniq<CastExpression>(variable.type, variable.value->Copy());
	}

	bool IsBuiltIn(const LogicalType &type) {
		return !TypeVisitor::Contains(type, [&](const LogicalType &part) {
			return part.id() == LogicalTypeId::UNBOUND ? !IsBuiltIn(*UnboundType::GetTypeExpression(part))
			                                           : part.HasAlias() || part.id() == LogicalTypeId::ENUM;
		});
	}

	//! By the names in the type: a bound one may not tell where it comes from
	bool IsBuiltIn(const ParsedExpression &type) {
		if (type.GetExpressionClass() == ExpressionClass::TYPE) {
			auto entry = Catalog::GetEntry(
			    context, EntryLookupInfo(CatalogType::TYPE_ENTRY, type.Cast<TypeExpression>().GetQualifiedName()),
			    OnEntryNotFound::RETURN_NULL);
			if (entry && !entry->internal) {
				return false;
			}
		}
		bool result = true;
		ParsedExpressionIterator::EnumerateChildren(
		    type, [&](const ParsedExpression &child) { result = result && IsBuiltIn(child); });
		return result;
	}

	void Expression(unique_ptr<ParsedExpression> &expression) {
		switch (expression->GetExpressionClass()) {
		case ExpressionClass::COLUMN_REF: {
			auto &names = expression->Cast<ColumnRefExpression>().ColumnNames();
			for (auto &variable : variables) {
				if (names.size() > 1 && variable.name == names[0]) {
					// a field goes before a label of the same name
					is_possible = false;
					return;
				}
				if ((names.size() == 1 && variable.name == names[0]) ||
				    (names.size() == 2 && !label.empty() && label == names[0] && variable.name == names[1])) {
					return Use(expression, variable);
				}
			}
			auto labelled = names.size() > 1 && names[0] == signature.name;
			auto &name = names[labelled ? 1 : 0];
			for (auto &parameter : signature.parameters) {
				if (parameter.name == name && names.size() == (labelled ? 2 : 1)) {
					expression = make_uniq<CastExpression>(parameter.type, make_uniq<ColumnRefExpression>(name));
					return;
				}
			}
			// a field, or a name such as current_date
			is_possible = false;
			return;
		}
		case ExpressionClass::CAST: {
			is_possible = is_possible && IsBuiltIn(expression->Cast<CastExpression>().TargetType());
			break;
		}
		case ExpressionClass::FUNCTION: {
			auto &function = expression->Cast<FunctionExpression>();
			if (function.IsOperator()) {
				break;
			}
			auto entry = Catalog::GetEntry(
			    context, EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, function.GetQualifiedName()),
			    OnEntryNotFound::RETURN_NULL);
			if (!entry || entry->type != CatalogType::SCALAR_FUNCTION_ENTRY || !entry->internal) {
				is_possible = false;
				return;
			}
			function.SetQualifiedName(
			    QualifiedName(entry->ParentCatalog().GetName(), entry->ParentSchema().name, entry->name));
			break;
		}
		case ExpressionClass::LAMBDA:
		case ExpressionClass::SUBQUERY:
			is_possible = false;
			return;
		default:
			break;
		}
		auto type = expression->GetExpressionClass();
		// CASE, AND, OR, and among the operators COALESCE and TRY
		auto is_optional =
		    type == ExpressionClass::CASE || type == ExpressionClass::CONJUNCTION || type == ExpressionClass::OPERATOR;
		optional_depth += is_optional ? 1 : 0;
		ParsedExpressionIterator::EnumerateChildren(*expression,
		                                            [&](unique_ptr<ParsedExpression> &child) { Expression(child); });
		optional_depth -= is_optional ? 1 : 0;
	}

	ClientContext &context;
	Identifier label;
	vector<Variable> variables;
	//! How many of the expressions around this place may leave out a part of theirs
	idx_t optional_depth = 0;
	const PlFunctionDefinition &definition;
	const PlSignature &signature;
	bool is_possible = true;
};

const char *StabilityName(FunctionStability stability) {
	return stability == FunctionStability::CONSISTENT ? "IMMUTABLE"
	       : stability == FunctionStability::VOLATILE ? "VOLATILE"
	                                                  : "STABLE";
}

const char *CallName(FunctionStability stability, bool has_rows = false) {
	switch (stability) {
	case FunctionStability::CONSISTENT:
		return has_rows ? PL_ROWS_IMMUTABLE : PL_CALL_IMMUTABLE;
	case FunctionStability::CONSISTENT_WITHIN_QUERY:
		return has_rows ? PL_ROWS_STABLE : PL_CALL_STABLE;
	default:
		return has_rows ? PL_ROWS_VOLATILE : PL_CALL_VOLATILE;
	}
}

string ColumnsToString(const child_list_t<LogicalType> &columns) {
	return StringUtil::Join(columns, columns.size(), ", ", [](const pair<Identifier, LogicalType> &column) {
		return SQLIdentifier::ToString(column.first) + " " + column.second.ToString();
	});
}

void RegisterCall(ExtensionLoader &loader, FunctionStability stability) {
	ScalarFunction function(CallName(stability), {LogicalType::VARCHAR, LogicalType::ANY}, LogicalType::ANY,
	                        ExecuteCall, BindCall, nullptr, nullptr, LogicalType::ANY, stability,
	                        FunctionNullHandling::SPECIAL_HANDLING);
	function.SetResolveTypesCallback(ResolveCall);
	function.SetFallible();
	loader.RegisterFunction(std::move(function));
}

} // namespace

unique_ptr<PlFunctionDefinition> PlFunctionDefinition::Copy() const {
	auto result = make_uniq<PlFunctionDefinition>();
	result->name = name;
	result->or_replace = or_replace;
	result->parameters = parameters;
	for (auto &value : defaults) {
		result->defaults.push_back(value ? value->Copy() : nullptr);
	}
	result->is_procedure = is_procedure;
	result->returns = returns;
	result->columns = columns;
	result->stability = stability;
	result->no_parallel = no_parallel;
	result->body = body;
	result->block = block->CopyBlock();
	return result;
}

string PlFunctionDefinition::ToString() const {
	vector<string> list;
	for (idx_t i = 0; i < parameters.size(); i++) {
		auto &parameter = parameters[i];
		string mode = parameter.mode == PlParameterMode::IN      ? ""
		              : parameter.mode == PlParameterMode::OUT   ? "OUT "
		              : parameter.mode == PlParameterMode::INOUT ? "INOUT "
		                                                         : "VARIADIC ";
		list.push_back(mode + SQLIdentifier::ToString(parameter.name) + " " + parameter.type.ToString() +
		               (defaults[i] ? " DEFAULT " + defaults[i]->ToString() : ""));
	}
	auto result = string("CREATE ") + (or_replace ? "OR REPLACE " : "") + (is_procedure ? "PROCEDURE " : "FUNCTION ") +
	              name.ToString() + "(" + StringUtil::Join(list, ", ") + ")";
	if (!columns.empty()) {
		result += " RETURNS TABLE (" + ColumnsToString(columns) + ")";
	} else if (!is_procedure) {
		result += " RETURNS " + returns.ToString();
	}
	if (stability) {
		result += string(" ") + StabilityName(*stability);
	}
	if (no_parallel) {
		result += string(" WITH (") + PL_NO_PARALLEL + ")";
	}
	return result + " AS " + SQLString::ToString(body);
}

namespace {

//! DuckDB computes a default once, when the macro is created: one that changes would stand still
void CheckDefault(ClientContext &context, const ParsedExpression &value, const PlParameter &parameter) {
	auto name = parameter.name.GetIdentifierName();
	if (value.HasSubquery()) {
		throw BinderException("the default of \"%s\" is a constant, it cannot hold a query", name);
	}
	StatementProperties properties;
	auto bound = BindPlExpression(context, value.Copy(), parameter.GetTargetType(), {}, {}, properties);
	if (!bound->IsFoldable() || !IsConsistent(*bound)) {
		throw BinderException("the default of \"%s\" is a constant: use NULL and compute the value in the body", name);
	}
	ExpressionExecutor::EvaluateScalar(context, *bound);
}

//! One name is one object
void CheckName(ClientContext &context, const QualifiedName &name, const string &kind) {
	auto find = [&](CatalogType type) {
		return Catalog::GetEntry(context, EntryLookupInfo(type, name), OnEntryNotFound::RETURN_NULL);
	};
	auto table_function = find(CatalogType::TABLE_MACRO_ENTRY);
	if (kind == PlHeader::FUNCTION) {
		if (table_function) {
			throw BinderException("there is already a table function or a procedure \"%s\"", name.ToString());
		}
		return;
	}
	auto is_procedure = table_function && IsPlObject(*table_function, PlHeader::PROCEDURE);
	if (kind == PlHeader::TABLE_FUNCTION && is_procedure) {
		throw BinderException("there is already a procedure \"%s\"", name.ToString());
	}
	if (find(CatalogType::MACRO_ENTRY) || (kind == PlHeader::PROCEDURE && table_function && !is_procedure)) {
		throw BinderException("there is already a function \"%s\"", name.ToString());
	}
}

unique_ptr<FunctionExpression> MakeCall(const char *function, vector<unique_ptr<ParsedExpression>> arguments) {
	return make_uniq<FunctionExpression>(
	    QualifiedName(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA), Identifier(function)),
	    std::move(arguments));
}

//! SELECT * FROM function(body, header, row(parameters))
unique_ptr<MacroFunction> MakeTableMacro(const char *function, const PlFunctionDefinition &definition,
                                         const PlHeader &header) {
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(ConstantExpression::String(definition.body));
	arguments.push_back(ConstantExpression::FromValue(header.ToValue()));
	if (!definition.parameters.empty()) {
		// one by one DuckDB would take a default for a named parameter of our function
		arguments.push_back(MakeCall("row", GetPlArguments(definition.parameters)));
	}
	auto from = make_uniq<TableFunctionRef>();
	from->function = MakeCall(function, std::move(arguments));
	auto node = make_uniq<SelectNode>();
	node->select_list.push_back(make_uniq<StarExpression>());
	node->from_table = std::move(from);
	return make_uniq<TableMacroFunction>(std::move(node));
}

} // namespace

void CreatePlFunction(ClientContext &context, const PlFunctionDefinition &definition) {
	auto path = PlConnection::GetPath(context);
	if (path.empty()) {
		path.emplace_back(DatabaseManager::GetDefaultDatabase(context), Identifier(DEFAULT_SCHEMA));
	}
	PlConnection home(context, path);
	auto &home_context = home.GetContext();

	PlHeader header;
	auto has_rows = !definition.columns.empty();
	header.kind = definition.is_procedure ? PlHeader::PROCEDURE
	              : has_rows              ? PlHeader::TABLE_FUNCTION
	                                      : PlHeader::FUNCTION;
	header.no_parallel = definition.no_parallel;
	PlSignature signature {definition.name.Name(), {}, {}, {}, definition.is_procedure};
	auto binder = Binder::CreateBinder(home_context);
	if (has_rows) {
		auto columns = definition.columns;
		for (auto &column : columns) {
			binder->BindLogicalType(column.second);
		}
		signature.returns_rows = LogicalType::STRUCT(std::move(columns));
		header.returns = "STRUCT(" + ColumnsToString(definition.columns) + ")";
	} else if (!definition.is_procedure) {
		signature.returns = definition.returns;
		binder->BindLogicalType(*signature.returns);
		header.returns = definition.returns.ToString();
	}
	for (idx_t i = 0; i < definition.parameters.size(); i++) {
		auto &parameter = definition.parameters[i];
		signature.parameters.push_back(parameter);
		if (!parameter.IsAny()) {
			binder->BindLogicalType(signature.parameters.back().type);
		}
		if (parameter.mode == PlParameterMode::VARIADIC &&
		    signature.parameters.back().type.id() != LogicalTypeId::LIST) {
			throw BinderException(
			    "the VARIADIC parameter \"%s\" is a list of the values: its type is that of a list, as "
			    "INT[]",
			    parameter.name.GetIdentifierName());
		}
		header.parameters.push_back(parameter.name.GetIdentifierName());
		header.types.push_back(parameter.type.ToString());
		header.modes.push_back(parameter.mode == PlParameterMode::IN      ? "in"
		                       : parameter.mode == PlParameterMode::OUT   ? "out"
		                       : parameter.mode == PlParameterMode::INOUT ? "inout"
		                                                                  : "variadic");
		if (definition.defaults[i]) {
			CheckDefault(home_context, *definition.defaults[i], signature.parameters.back());
		}
	}

	auto info = make_uniq<CreateMacroInfo>(header.kind == PlHeader::FUNCTION ? CatalogType::MACRO_ENTRY
	                                                                         : CatalogType::TABLE_MACRO_ENTRY);
	info->SetQualifiedName(definition.name);
	info->on_conflict =
	    definition.or_replace ? OnCreateConflict::REPLACE_ON_CONFLICT : OnCreateConflict::ERROR_ON_CONFLICT;
	// the full name, it refuses the temporary catalog too
	binder->SearchSchema(*info);
	auto full_name = info->GetQualifiedName();
	header.database = full_name.Catalog().GetIdentifierName();
	header.schema = full_name.Schema().GetIdentifierName();
	header.name = definition.name.Name().GetIdentifierName();
	header.path = CatalogSearchEntry::ListToString(path);
	CheckName(home_context, full_name, header.kind);

	auto block = definition.block->CopyBlock();
	unique_ptr<MacroFunction> macro;
	BodyCheck check(home_context);
	if (!definition.is_procedure) {
		check.VisitNode(*block);
	}
	auto stability = definition.stability ? *definition.stability : check.stability;
	if (definition.is_procedure) {
		macro = MakeTableMacro(PL_CALL_PROCEDURE, definition, header);
	} else if (has_rows) {
		macro = MakeTableMacro(CallName(stability, true), definition, header);
	} else {
		auto scalar_macro = make_uniq<ScalarMacroFunction>();
		// the body may be volatile though its author says it is not: its value is the same for equal arguments then
		// NO_PARALLEL needs a call that can wait
		if (stability != FunctionStability::VOLATILE && check.stability != FunctionStability::VOLATILE &&
		    !definition.no_parallel) {
			scalar_macro->expression = Inliner(home_context, definition, signature).Inline(*block);
		}
		if (scalar_macro->expression) {
			TagInlined(*info, header, definition.body, StabilityName(stability));
		} else {
			vector<unique_ptr<ParsedExpression>> arguments;
			arguments.push_back(ConstantExpression::String(definition.body));
			arguments.push_back(ConstantExpression::FromValue(header.ToValue()));
			for (auto &argument : GetPlArguments(definition.parameters)) {
				arguments.push_back(std::move(argument));
			}
			scalar_macro->expression = MakeCall(CallName(stability), std::move(arguments));
		}
		macro = std::move(scalar_macro);
	}
	AddPlParameters(*macro, definition.parameters, definition.defaults);
	info->macros.push_back(std::move(macro));

	{
		PlConnection connection(home_context);
		auto create = make_uniq<CreateStatement>();
		create->info = std::move(info);
		identifier_map_t<BoundParameterData> no_parameters;
		auto stream = connection.Start(std::move(create), no_parameters);
		while (PlConnection::Fetch(*stream)) {
		}
	}
	for (auto &parameter : signature.parameters) {
		if (parameter.IsAny()) {
			// as a variable of a FOR: what reads it is checked when the type is there
			parameter.type = LogicalType::UNKNOWN;
		}
	}
	// only now: the body may call the function itself. An error takes the macro away again
	CompilePlBlock(home_context, std::move(block), definition.body, signature);
}

bool IsRepeatableCall(const Identifier &function) {
	return function == Identifier(PL_CALL_IMMUTABLE) || function == Identifier(PL_CALL_STABLE);
}

const char *GetListFunction(const Identifier &table_function) {
	return table_function == Identifier(PL_ROWS_IMMUTABLE) ? PL_CALL_IMMUTABLE
	       : table_function == Identifier(PL_ROWS_STABLE)  ? PL_CALL_STABLE
	                                                       : PL_CALL_VOLATILE;
}

bool IsPlCall(const Expression &expression) {
	if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &name = expression.Cast<BoundFunctionExpression>().Function().GetName();
	return IsRepeatableCall(name) || name == Identifier(PL_CALL_VOLATILE);
}

bool IsNoParallelCall(const Expression &expression) {
	if (!IsPlCall(expression)) {
		return false;
	}
	auto &info = expression.Cast<BoundFunctionExpression>().BindInfo();
	return info && info->Cast<CallData>().header.no_parallel;
}

void CheckPlDepth(ClientContext &context, const char *kind, const string &name) {
	if (context.internal_depth >= MAX_DEPTH) {
		throw InvalidInputException("the calls are nested too deep at the %s \"%s\"", kind, name);
	}
}

void RunPlFunction(ClientContext &context, bool can_repeat, const std::function<void()> &run) {
	for (idx_t attempt = 0;; attempt++) {
		ErrorData error;
		try {
			run();
			return;
		} catch (std::exception &ex) {
			error = ErrorData(ex);
		}
		// thrown here and not in the catch, see ErrorAtPlace
		if (Exception::InvalidatesDatabase(error.Type())) {
			error.Throw();
		}
		// a function writes nothing. Who caught the error, as TRY or the planner of DuckDB, may go on
		PlConnection::ForgetError(context);
		// the error of a call on another thread, which will show it
		if (!can_repeat || !PlConnection::IsAborted(error) || attempt == MAX_ATTEMPTS) {
			error.Throw();
		}
	}
}

void RegisterPlFunctions(ExtensionLoader &loader) {
	RegisterCall(loader, FunctionStability::CONSISTENT);
	RegisterCall(loader, FunctionStability::CONSISTENT_WITHIN_QUERY);
	RegisterCall(loader, FunctionStability::VOLATILE);
	RegisterPlValues(loader);
}

} // namespace plducksql
