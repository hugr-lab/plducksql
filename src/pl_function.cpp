#include "pl_function.hpp"

#include "pl_connection.hpp"
#include "pl_executor.hpp"
#include "pl_grammar.hpp"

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
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace plducksql {

namespace {

//! What the macro calls. The name tells DuckDB how far the result may be reused
constexpr const char *CALL_IMMUTABLE = "plducksql_call_immutable";
constexpr const char *CALL_STABLE = "plducksql_call_stable";
constexpr const char *CALL_VOLATILE = "plducksql_call_volatile";
//! Of the second argument of the call
constexpr const char *FORMAT_VERSION = "1";
//! Of contexts: a call takes one, and one more for its queries. A function that calls itself takes the stack of the
//! thread, 512 KB in a worker of DuckDB on macOS
constexpr const idx_t MAX_DEPTH = 48;
//! How often a call starts again when an error elsewhere stopped its query
constexpr const idx_t MAX_ATTEMPTS = 100;

//! What the macro keeps next to the body. All of it is text, to be read in the catalog and to survive an EXPORT
struct FunctionHeader {
	string version = FORMAT_VERSION;
	string kind = "function";
	//! Where it was created
	string database;
	string schema;
	string name;
	vector<string> parameters;
	vector<string> types;
	string returns;
	//! The search path of the author, for the names in the body
	string path;

	Value ToValue() const {
		child_list_t<Value> result;
		result.emplace_back(Identifier("version"), Value(version));
		result.emplace_back(Identifier("kind"), Value(kind));
		result.emplace_back(Identifier("database"), Value(database));
		result.emplace_back(Identifier("schema"), Value(schema));
		result.emplace_back(Identifier("name"), Value(name));
		result.emplace_back(Identifier("parameters"), ToList(parameters));
		result.emplace_back(Identifier("types"), ToList(types));
		result.emplace_back(Identifier("returns"), Value(returns));
		result.emplace_back(Identifier("path"), Value(path));
		return Value::STRUCT(std::move(result));
	}

	static FunctionHeader FromValue(const Value &value) {
		FunctionHeader result;
		auto expected = result.ToValue().type();
		if (value.IsNull() || value.type().id() != LogicalTypeId::STRUCT ||
		    StructType::GetChildCount(value.type()) != StructType::GetChildCount(expected)) {
			throw BinderException("the function was made by another version of plducksql, create it again");
		}
		auto header = value.DefaultCastAs(expected);
		auto &fields = StructValue::GetChildren(header);
		for (auto &field : fields) {
			if (field.IsNull()) {
				throw BinderException("the header of the function is damaged, create it again");
			}
		}
		result.version = StringValue::Get(fields[0]);
		if (result.version != FORMAT_VERSION) {
			throw BinderException("the function was made by another version of plducksql, create it again");
		}
		result.kind = StringValue::Get(fields[1]);
		result.database = StringValue::Get(fields[2]);
		result.schema = StringValue::Get(fields[3]);
		result.name = StringValue::Get(fields[4]);
		result.parameters = FromList(fields[5]);
		result.types = FromList(fields[6]);
		result.returns = StringValue::Get(fields[7]);
		result.path = StringValue::Get(fields[8]);
		return result;
	}

private:
	static Value ToList(const vector<string> &texts) {
		vector<Value> result;
		for (auto &text : texts) {
			result.emplace_back(text);
		}
		return Value::LIST(LogicalType::VARCHAR, std::move(result));
	}
	static vector<string> FromList(const Value &list) {
		vector<string> result;
		for (auto &text : ListValue::GetChildren(list)) {
			result.push_back(text.ToString());
		}
		return result;
	}
};

//! Whether the entry is the macro of this very function
bool HasBody(const CatalogEntry &entry, const string &body) {
	if (entry.type != CatalogType::MACRO_ENTRY) {
		return false;
	}
	auto &macro = *entry.Cast<ScalarMacroCatalogEntry>().macros[0];
	auto &expression = *macro.Cast<ScalarMacroFunction>().expression;
	if (expression.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	auto &arguments = expression.Cast<FunctionExpression>().GetArguments();
	if (arguments.empty() || arguments[0].GetExpression().GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	return arguments[0].GetExpression().Equals(*ConstantExpression::String(body));
}

//! The search path of the author. The file of the database may be attached under another name than it was then, and
//! another file under its name
vector<CatalogSearchEntry> GetAuthorPath(ClientContext &context, const FunctionHeader &header, const string &body) {
	auto path = CatalogSearchEntry::ParseList(header.path);
	Identifier made_in(header.database);
	auto is_here = [&](const Identifier &database) {
		EntryLookupInfo lookup(CatalogType::MACRO_ENTRY,
		                       QualifiedName(database, Identifier(header.schema), Identifier(header.name)));
		auto entry = Catalog::GetEntry(context, lookup, OnEntryNotFound::RETURN_NULL);
		return entry && HasBody(*entry, body);
	};
	auto &manager = DatabaseManager::Get(context);
	if (manager.GetDatabase(context, made_in) && is_here(made_in)) {
		return path;
	}
	for (auto &database : manager.GetDatabases(context)) {
		if (!is_here(database->GetName())) {
			continue;
		}
		for (auto &part : path) {
			if (part.GetCatalog() == made_in) {
				part.SetCatalog(database->GetName());
			}
		}
		break;
	}
	return path;
}

LogicalType ParseType(ClientContext &context, const string &text) {
	auto type = TransformStringToLogicalType(text, context);
	Binder::CreateBinder(context)->BindLogicalType(type);
	return type;
}

//===--------------------------------------------------------------------===//
// The call
//===--------------------------------------------------------------------===//
struct CallData : public FunctionData {
	FunctionHeader header;
	string body;
	vector<CatalogSearchEntry> path;
	vector<LogicalType> types;
	LogicalType returns;

	//! Compiled at the first call and not when it is bound: a function that calls itself would never end
	mutable mutex lock;
	mutable shared_ptr<PlProgram> program;

	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<CallData>();
		result->header = header;
		result->body = body;
		result->path = path;
		result->types = types;
		result->returns = returns;
		const lock_guard<mutex> guard(lock);
		result->program = program;
		return std::move(result);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<CallData>();
		return body == other.body && Value::NotDistinctFrom(header.ToValue(), other.header.ToValue());
	}

	//! In a context where the names are those of the author
	const PlProgram &GetProgram(ClientContext &home) const {
		const lock_guard<mutex> guard(lock);
		if (!program) {
			vector<PlParameter> parameters;
			for (idx_t i = 0; i < types.size(); i++) {
				parameters.push_back({Identifier(header.parameters[i]), types[i]});
			}
			PlSignature signature {Identifier(header.name), std::move(parameters), returns};
			auto block = ParsePlFunctionBody(home, body, signature);
			program = CompilePlPlan(home, BuildPlPlan(std::move(block)), body, signature);
		}
		return *program;
	}
};

unique_ptr<CallData> ReadCall(ClientContext &context, const Value &body, const Value &header) {
	CheckDuckDBSource(DuckDB::SourceID());
	auto result = make_uniq<CallData>();
	result->header = FunctionHeader::FromValue(header);
	result->body = StringValue::Get(body);
	result->path = GetAuthorPath(context, result->header, result->body);
	PlConnection home(context, result->path);
	for (auto &type : result->header.types) {
		result->types.push_back(ParseType(home.GetContext(), type));
	}
	result->returns = ParseType(home.GetContext(), result->header.returns);
	return result;
}

//! The arguments get the types of the parameters here, before DuckDB casts them
void ResolveCall(ResolveScalarFunctionTypesInput &input) {
	auto call = ReadCall(input.GetClientContext(), input.GetNonNullConstant(0), input.GetNonNullConstant(1));
	auto &function = input.GetBoundFunction();
	auto &arguments = function.GetArguments();
	if (input.GetArgumentCount() != call->types.size() + 2 || call->header.parameters.size() != call->types.size()) {
		throw BinderException("the header of the function \"%s\" is damaged, create it again", call->header.name);
	}
	arguments.resize(2);
	for (auto &type : call->types) {
		arguments.push_back(type);
	}
	function.SetReturnType(call->returns);
	if (input.GetClientContext().internal_depth > 0) {
		// DuckDB computes a call with constants while it plans, and once more when that fails: twice at each level of a
		// function that calls itself. The header still says that one call serves equal arguments
		function.SetStability(FunctionStability::VOLATILE);
	}
}

unique_ptr<FunctionData> BindCall(BindScalarFunctionInput &input) {
	return ReadCall(input.GetClientContext(), input.GetNonNullConstant(0), input.GetNonNullConstant(1));
}

void RunCall(const CallData &call, ClientContext &context, DataChunk &arguments, idx_t count, bool is_constant,
             Vector &result) {
	// not longer than this call: it must be gone before the transaction ends
	PlConnection home(context, call.path);
	PlExecutor executor(home.GetContext(), call.GetProgram(home.GetContext()), count);
	for (idx_t i = 0; i < call.types.size(); i++) {
		VectorOperations::Copy(arguments.data[i + 2], executor.frame.data[i], count, 0, 0);
	}
	executor.frame.SetChildCardinality(count);
	executor.Run();
	auto &value = executor.frame.data[call.program->result_slot];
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
	if (context.internal_depth >= MAX_DEPTH) {
		throw InvalidInputException("the calls are nested too deep at the function \"%s\"", call.header.name);
	}
	auto is_constant = function.GetName() != Identifier(CALL_VOLATILE) && arguments.AllConstant();
	auto count = is_constant ? 1 : arguments.size();
	if (count == 0) {
		return;
	}
	for (idx_t attempt = 0;; attempt++) {
		ErrorData error;
		try {
			RunCall(call, context, arguments, count, is_constant, result);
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
		if (!PlConnection::IsAborted(error) || attempt == MAX_ATTEMPTS) {
			error.Throw();
		}
	}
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
		}
	}
	void VisitExpression(unique_ptr<ParsedExpression> &expression) override {
		Expression(*expression);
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

//! What a function of a single RETURN becomes. Nothing if that would change what a name in it means: a macro is
//! looked at with the names of its caller
class Inliner {
public:
	//! The definition has the types as they were written, the signature has them bound
	Inliner(ClientContext &context, const PlFunctionDefinition &definition, const PlSignature &signature)
	    : context(context), definition(definition), signature(signature) {
	}

	unique_ptr<ParsedExpression> Inline(const PlBlock &block) {
		if (!block.variables.empty() || block.statements.size() != 1 || block.statements[0]->type != PlNodeType::EXIT) {
			return nullptr;
		}
		auto &exit = block.statements[0]->Cast<PlExit>();
		if (!exit.value || !signature.returns || !IsBuiltIn(definition.returns)) {
			return nullptr;
		}
		for (auto &parameter : definition.parameters) {
			if (!IsBuiltIn(parameter.type)) {
				return nullptr;
			}
		}
		auto result = exit.value->Copy();
		Expression(result);
		return is_possible ? make_uniq<CastExpression>(*signature.returns, std::move(result)) : nullptr;
	}

private:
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
		ParsedExpressionIterator::EnumerateChildren(*expression,
		                                            [&](unique_ptr<ParsedExpression> &child) { Expression(child); });
	}

	ClientContext &context;
	const PlFunctionDefinition &definition;
	const PlSignature &signature;
	bool is_possible = true;
};

const char *CallName(FunctionStability stability) {
	switch (stability) {
	case FunctionStability::CONSISTENT:
		return CALL_IMMUTABLE;
	case FunctionStability::CONSISTENT_WITHIN_QUERY:
		return CALL_STABLE;
	default:
		return CALL_VOLATILE;
	}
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
	result->returns = returns;
	result->stability = stability;
	result->body = body;
	result->block = block->CopyBlock();
	return result;
}

string PlFunctionDefinition::ToString() const {
	auto list = StringUtil::Join(parameters, parameters.size(), ", ", [](const PlParameter &parameter) {
		return SQLIdentifier::ToString(parameter.name) + " " + parameter.type.ToString();
	});
	string volatility;
	if (stability) {
		volatility = *stability == FunctionStability::CONSISTENT ? " IMMUTABLE"
		             : *stability == FunctionStability::VOLATILE ? " VOLATILE"
		                                                         : " STABLE";
	}
	return string("CREATE ") + (or_replace ? "OR REPLACE " : "") + "FUNCTION " + name.ToString() + "(" + list +
	       ") RETURNS " + returns.ToString() + volatility + " AS " + SQLString::ToString(body);
}

void CreatePlFunction(ClientContext &context, const PlFunctionDefinition &definition) {
	auto path = PlConnection::GetPath(context);
	if (path.empty()) {
		path.emplace_back(DatabaseManager::GetDefaultDatabase(context), Identifier(DEFAULT_SCHEMA));
	}
	PlConnection home(context, path);
	auto &home_context = home.GetContext();

	FunctionHeader header;
	PlSignature signature {definition.name.Name(), {}, definition.returns};
	auto binder = Binder::CreateBinder(home_context);
	binder->BindLogicalType(*signature.returns);
	for (auto &parameter : definition.parameters) {
		signature.parameters.push_back(parameter);
		binder->BindLogicalType(signature.parameters.back().type);
		header.parameters.push_back(parameter.name.GetIdentifierName());
		header.types.push_back(parameter.type.ToString());
	}

	auto info = make_uniq<CreateMacroInfo>(CatalogType::MACRO_ENTRY);
	info->SetQualifiedName(definition.name);
	info->on_conflict =
	    definition.or_replace ? OnCreateConflict::REPLACE_ON_CONFLICT : OnCreateConflict::ERROR_ON_CONFLICT;
	// the full name, it refuses the temporary catalog too
	binder->SearchSchema(*info);
	auto full_name = info->GetQualifiedName();
	header.database = full_name.Catalog().GetIdentifierName();
	header.schema = full_name.Schema().GetIdentifierName();
	header.name = definition.name.Name().GetIdentifierName();
	header.returns = definition.returns.ToString();
	header.path = CatalogSearchEntry::ListToString(path);
	if (Catalog::GetEntry(home_context, EntryLookupInfo(CatalogType::TABLE_MACRO_ENTRY, full_name),
	                      OnEntryNotFound::RETURN_NULL)) {
		throw BinderException("there is already a table function or a procedure \"%s\"", full_name.ToString());
	}

	BodyCheck check(home_context);
	auto block = definition.block->CopyBlock();
	check.VisitNode(*block);
	auto stability = definition.stability ? *definition.stability : check.stability;

	auto macro = make_uniq<ScalarMacroFunction>();
	if (stability != FunctionStability::VOLATILE) {
		macro->expression = Inliner(home_context, definition, signature).Inline(*block);
	}
	auto is_inlined = macro->expression != nullptr;
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(ConstantExpression::String(definition.body));
	arguments.push_back(ConstantExpression::FromValue(header.ToValue()));
	for (auto &parameter : definition.parameters) {
		macro->parameters.push_back(make_uniq<ColumnRefExpression>(parameter.name));
		macro->types.push_back(LogicalType::UNKNOWN);
		arguments.push_back(make_uniq<ColumnRefExpression>(parameter.name));
	}
	if (!is_inlined) {
		macro->expression = make_uniq<FunctionExpression>(
		    QualifiedName(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA), Identifier(CallName(stability))),
		    std::move(arguments));
	}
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
	// only now: the body may call the function itself. An error takes the macro away again
	CompilePlPlan(home_context, BuildPlPlan(std::move(block)), definition.body, signature);
}

bool IsRepeatableCall(const Identifier &function) {
	return function == Identifier(CALL_IMMUTABLE) || function == Identifier(CALL_STABLE);
}

void RegisterPlFunctions(ExtensionLoader &loader) {
	RegisterCall(loader, FunctionStability::CONSISTENT);
	RegisterCall(loader, FunctionStability::CONSISTENT_WITHIN_QUERY);
	RegisterCall(loader, FunctionStability::VOLATILE);
}

} // namespace plducksql
