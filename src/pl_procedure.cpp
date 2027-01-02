#include "pl_procedure.hpp"

#include "pl_executor.hpp"
#include "pl_grammar.hpp"
#include "pl_operators.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/planner/planner_extension.hpp"

namespace plducksql {

PlHome::PlHome(ClientContext &context) : context(context) {
}

PlHome::PlHome(ClientContext &caller, vector<CatalogSearchEntry> path)
    : author(make_uniq<PlConnection>(caller, std::move(path))), context(author->GetContext()) {
}

PlCallStack::PlCallStack(ClientContext &context, PlExecutor &root) : context(context), root(root) {
}

PlCallStack::~PlCallStack() {
	while (!calls.empty()) {
		calls.pop_back();
	}
}

namespace {

unique_ptr<PlProgram> CompileProcedure(ClientContext &home, const PlStoredObject &object,
                                       const PlSignature &signature) {
	auto block = ParsePlFunctionBody(home, object.body, signature);
	auto program = CompilePlBody(home, std::move(block), object.body, signature);
	program->identity = object.header.ToValue().ToString() + object.body;
	return program;
}

} // namespace

optional_ptr<CatalogEntry> FindPlProcedure(ClientContext &context, const QualifiedName &name) {
	auto entry =
	    Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_MACRO_ENTRY, name), OnEntryNotFound::RETURN_NULL);
	if (entry && !IsPlObject(*entry, PlHeader::PROCEDURE)) {
		throw BinderException("%s is not a procedure", name.ToString());
	}
	if (!entry &&
	    Catalog::GetEntry(context, EntryLookupInfo(CatalogType::MACRO_ENTRY, name), OnEntryNotFound::RETURN_NULL)) {
		throw BinderException("%s is a function, not a procedure", name.ToString());
	}
	return entry;
}

shared_ptr<PlProcedure> PlCallStack::Find(ClientContext &caller, const QualifiedName &name) {
	auto entry = FindPlProcedure(caller, name);
	if (!entry) {
		throw BinderException("there is no procedure %s", name.ToString());
	}
	auto object = ReadPlObject(*entry);
	if (!object) {
		throw BinderException("the header of the procedure %s is damaged, create it again", name.ToString());
	}
	auto key =
	    entry->ParentCatalog().GetName().GetIdentifierName() + object->header.ToValue().ToString() + object->body;
	for (auto &value : object->defaults) {
		key += value ? "," + value->ToString() : ",";
	}
	auto &procedure = procedures[key];
	if (!procedure) {
		auto path = GetAuthorPath(context, object->header, object->body);
		auto &home = homes[CatalogSearchEntry::ListToString(path)];
		if (!home) {
			// not of the caller: its context may be gone before this one
			home = make_uniq<PlHome>(context, std::move(path));
		}
		auto signature = object->header.GetSignature(home->context);
		auto program = signature.HasAny() ? nullptr : CompileProcedure(home->context, *object, signature);
		procedure = make_shared_ptr<PlProcedure>(
		    PlProcedure {key, std::move(*object), std::move(signature), *home, std::move(program)});
	}
	return procedure;
}

shared_ptr<PlProcedure> PlCallStack::FindForTypes(const PlProcedure &procedure, PlSignature signature) {
	auto key = procedure.key;
	for (auto &parameter : signature.parameters) {
		key += "|" + parameter.type.ToString();
	}
	auto &result = procedures[key];
	// two types may look alike in a text
	bool is_same = result != nullptr;
	for (idx_t i = 0; is_same && i < signature.parameters.size(); i++) {
		is_same = result->signature.parameters[i].type == signature.parameters[i].type;
	}
	if (!is_same) {
		PlStoredObject object;
		object.header = procedure.object.header;
		object.body = procedure.object.body;
		auto program = CompileProcedure(procedure.home.context, object, signature);
		result = make_shared_ptr<PlProcedure>(
		    PlProcedure {key, std::move(object), std::move(signature), procedure.home, std::move(program)});
	}
	return result;
}

void DropPlProcedure(ClientContext &context, const QualifiedName &name, bool if_exists) {
	auto entry = FindPlProcedure(context, name);
	if (!entry) {
		if (if_exists) {
			return;
		}
		throw BinderException("there is no procedure %s", name.ToString());
	}
	auto drop = make_uniq<DropStatement>();
	drop->info->type = CatalogType::TABLE_MACRO_ENTRY;
	drop->info->SetQualifiedName(entry->ParentSchema().GetQualifiedName(entry->name));
	PlConnection connection(context);
	identifier_map_t<BoundParameterData> no_parameters;
	auto stream = connection.Start(std::move(drop), no_parameters);
	while (PlConnection::Fetch(*stream)) {
	}
}

namespace {

//===--------------------------------------------------------------------===//
// CALL of a client
//===--------------------------------------------------------------------===//
constexpr const char *CALLED = "plducksql_called";

//! DuckDB makes SELECT * FROM p() of a CALL p(). This remembers which of the two is being planned
struct CalledProcedure : public ClientContextState {
	Identifier name;
	bool is_call = false;
};

void RememberCall(PlannerExtensionInput &input, SQLStatement &statement) {
	reference<SQLStatement> planned(statement);
	if (statement.type == StatementType::EXPLAIN_STATEMENT) {
		planned = *statement.Cast<ExplainStatement>().stmt;
	}
	Identifier name;
	if (planned.get().type == StatementType::CALL_STATEMENT) {
		name = planned.get().Cast<CallStatement>().function->Cast<FunctionExpression>().FunctionName();
	} else if (statement.type == StatementType::CREATE_STATEMENT) {
		// DuckDB plans the body of a macro without parameters: this may be that of the procedure itself
		auto &info = *statement.Cast<CreateStatement>().info;
		if (info.type == CatalogType::TABLE_MACRO_ENTRY) {
			name = info.Cast<CreateMacroInfo>().GetFunctionName();
		}
	}
	auto &states = *input.context.registered_state;
	if (name.empty() && !states.Get<CalledProcedure>(CALLED)) {
		return;
	}
	auto state = states.GetOrCreate<CalledProcedure>(CALLED);
	state->name = name;
	state->is_call = planned.get().type == StatementType::CALL_STATEMENT;
}

struct CallProcedureData : public TableFunctionData {
	PlTableCall call;
	//! The parameters that make the result
	vector<idx_t> results;
};

struct CallProcedureState : public GlobalTableFunctionState {
	bool is_done = false;
	unique_ptr<PlRows> rows;
};

unique_ptr<FunctionData> BindProcedure(ClientContext &context, TableFunctionBindInput &input,
                                       vector<LogicalType> &return_types, vector<Identifier> &names) {
	CheckDuckDBSource(DuckDB::SourceID());
	auto header = PlHeader::FromValue(input.inputs[1]);
	auto called = context.registered_state->Get<CalledProcedure>(CALLED);
	if (!called || called->name != Identifier(header.name)) {
		throw BinderException("\"%s\" is a procedure: use CALL %s(..)", header.name, header.name);
	}
	auto result = make_uniq<CallProcedureData>();
	result->call = ReadPlTableCall(context, input.inputs, PlHeader::PROCEDURE);
	auto &signature = result->call.signature;
	for (idx_t i = 0; i < signature.parameters.size(); i++) {
		auto &parameter = signature.parameters[i];
		if (parameter.GivesResult()) {
			result->results.push_back(i);
			names.push_back(parameter.name);
			return_types.push_back(parameter.type);
		}
	}
	if (signature.returns_rows) {
		if (!names.empty()) {
			throw BinderException("the procedure \"%s\" gives both rows and OUT parameters, CALL has one result",
			                      header.name);
		}
		for (auto &column : StructType::GetChildTypes(*signature.returns_rows)) {
			names.push_back(column.first);
			return_types.push_back(column.second);
		}
	}
	if (names.empty()) {
		// a statement has a column even when it returns nothing
		names = {Identifier("Success")};
		return_types = {LogicalType::BOOLEAN};
		input.table_function.call_return_type = StatementReturnType::NOTHING;
	}
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> InitProcedure(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<CallProcedureState>();
}

//! The whole procedure in one call, on one thread: it runs to its end even if nobody reads all of its rows
void RunProcedure(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<CallProcedureState>();
	if (state.is_done) {
		if (state.rows) {
			state.rows->Scan(output);
		}
		return;
	}
	state.is_done = true;
	auto &data = input.bind_data->Cast<CallProcedureData>();
	auto &call = data.call;
	PlConnection home(context, call.path);
	auto program = CompileProcedure(home.GetContext(), call.object, call.signature);
	PlExecutor executor(home.GetContext(), *program, 1);
	for (idx_t i = 0; i < call.arguments.size(); i++) {
		executor.frame.data[i].SetValue(0, call.arguments[i]);
	}
	executor.Run();
	if (call.signature.returns_rows) {
		state.rows = executor.TakeRows();
		state.rows->Scan(output);
		return;
	}
	if (data.results.empty()) {
		return;
	}
	for (idx_t i = 0; i < data.results.size(); i++) {
		output.data[i].SetValue(0, executor.frame.GetValue(data.results[i], 0));
	}
	output.SetChildCardinality(1);
}

//===--------------------------------------------------------------------===//
// plducksql_functions()
//===--------------------------------------------------------------------===//
LogicalType ParameterType() {
	return LogicalType::STRUCT({{Identifier("name"), LogicalType::VARCHAR},
	                            {Identifier("type"), LogicalType::VARCHAR},
	                            {Identifier("mode"), LogicalType::VARCHAR},
	                            {Identifier("default"), LogicalType::VARCHAR}});
}

struct ListState : public GlobalTableFunctionState {
	vector<vector<Value>> rows;
	idx_t position = 0;
};

unique_ptr<FunctionData> BindList(ClientContext &, TableFunctionBindInput &, vector<LogicalType> &return_types,
                                  vector<Identifier> &names) {
	names = {Identifier("database_name"), Identifier("schema_name"), Identifier("name"),
	         Identifier("kind"),          Identifier("parameters"),  Identifier("returns"),
	         Identifier("volatility"),    Identifier("source"),      Identifier("properties")};
	return_types = vector<LogicalType>(names.size(), LogicalType::VARCHAR);
	return_types[4] = LogicalType::LIST(ParameterType());
	return_types[8] = LogicalType::LIST(LogicalType::VARCHAR);
	return nullptr;
}

vector<Value> ListRow(const CatalogEntry &entry, const PlStoredObject &object) {
	vector<Value> parameters;
	auto &header = object.header;
	for (idx_t i = 0; i < header.parameters.size(); i++) {
		auto &value = object.defaults[i];
		// that of an OUT parameter is only for DuckDB
		auto has_default = value && header.modes[i] != "out";
		parameters.push_back(
		    Value::STRUCT(ParameterType(), {Value(header.parameters[i]), Value(header.types[i]), Value(header.modes[i]),
		                                    has_default ? Value(value->ToString()) : Value()}));
	}
	vector<Value> properties;
	for (auto &property : header.GetProperties()) {
		properties.emplace_back(property);
	}
	auto text = [](const string &value) {
		return value.empty() ? Value() : Value(value);
	};
	return {Value(entry.ParentCatalog().GetName().GetIdentifierName()),
	        Value(entry.ParentSchema().name.GetIdentifierName()),
	        Value(entry.name.GetIdentifierName()),
	        Value(header.kind),
	        Value::LIST(ParameterType(), std::move(parameters)),
	        text(header.ReturnsToString()),
	        text(object.volatility),
	        Value(object.body),
	        Value::LIST(LogicalType::VARCHAR, std::move(properties))};
}

unique_ptr<GlobalTableFunctionState> InitList(ClientContext &context, TableFunctionInitInput &) {
	auto result = make_uniq<ListState>();
	for (auto &schema : Catalog::GetAllSchemas(context)) {
		for (auto type : {CatalogType::MACRO_ENTRY, CatalogType::TABLE_MACRO_ENTRY}) {
			// DuckDB keeps macros and functions in one set, and gives both
			schema.get().Scan(context, type, [&](CatalogEntry &entry) {
				if (entry.type != type || entry.internal) {
					return;
				}
				if (auto object = ReadPlObject(entry)) {
					result->rows.push_back(ListRow(entry, *object));
				}
			});
		}
	}
	return std::move(result);
}

void RunList(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<ListState>();
	idx_t count = 0;
	for (; count < STANDARD_VECTOR_SIZE && state.position < state.rows.size(); count++, state.position++) {
		auto &row = state.rows[state.position];
		for (idx_t column = 0; column < row.size(); column++) {
			output.data[column].SetValue(count, row[column]);
		}
	}
	output.SetChildCardinality(count);
}

} // namespace

PlTableCall ReadPlTableCall(ClientContext &context, const vector<Value> &inputs, const string &kind) {
	PlTableCall result;
	auto &header = result.object.header;
	header = PlHeader::FromValue(inputs[1]);
	vector<Value> arguments;
	if (inputs.size() > 2) {
		arguments = StructValue::GetChildren(inputs[2]);
	}
	if (header.kind != kind || inputs[0].IsNull() || arguments.size() != header.parameters.size()) {
		throw BinderException("the header of the %s \"%s\" is damaged, create it again", header.kind, header.name);
	}
	result.object.body = StringValue::Get(inputs[0]);
	result.path = GetAuthorPath(context, header, result.object.body);
	PlConnection home(context, result.path);
	result.signature = header.GetSignature(home.GetContext());
	for (idx_t i = 0; i < arguments.size(); i++) {
		auto &parameter = result.signature.parameters[i];
		if (parameter.mode == PlParameterMode::OUT) {
			result.arguments.emplace_back(parameter.type);
			continue;
		}
		if (IsMissingArgument(arguments[i].type())) {
			throw BinderException("the %s \"%s\" needs the parameter \"%s\"", header.kind, header.name,
			                      parameter.name.GetIdentifierName());
		}
		parameter.SetArgumentType(arguments[i].type());
		result.arguments.push_back(arguments[i].CastAs(home.GetContext(), parameter.type));
	}
	return result;
}

bool IsCalled(ClientContext &context, const string &name) {
	auto called = context.registered_state->Get<CalledProcedure>(CALLED);
	return called && called->is_call && called->name == Identifier(name);
}

void RegisterPlProcedures(ExtensionLoader &loader) {
	TableFunctionSet call {Identifier(PL_CALL_PROCEDURE)};
	call.AddFunction(
	    TableFunction({LogicalType::VARCHAR, LogicalType::ANY}, RunProcedure, BindProcedure, InitProcedure));
	call.AddFunction(TableFunction({LogicalType::VARCHAR, LogicalType::ANY, LogicalType::ANY}, RunProcedure,
	                               BindProcedure, InitProcedure));
	loader.RegisterFunction(std::move(call));
	loader.RegisterFunction(TableFunction("plducksql_functions", {}, RunList, BindList, InitList));

	PlannerExtension planner;
	planner.pre_bind_function = RememberCall;
	PlannerExtension::Register(DBConfig::GetConfig(loader.GetDatabaseInstance()), std::move(planner));
}

} // namespace plducksql
