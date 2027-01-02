#include "pl_storage.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_macro_catalog_entry.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"

namespace plducksql {

namespace {

constexpr const char *FORMAT_VERSION = "2";
//! The field of the mark for a missing argument
constexpr const char *MISSING = "plducksql_missing";
constexpr const char *TAG_HEADER = "plducksql_header";
constexpr const char *TAG_BODY = "plducksql_body";
constexpr const char *TAG_VOLATILITY = "plducksql_volatility";

Value ToList(const vector<string> &texts) {
	vector<Value> result;
	for (auto &text : texts) {
		result.emplace_back(text);
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(result));
}

vector<string> FromList(const Value &list) {
	vector<string> result;
	for (auto &text : ListValue::GetChildren(list)) {
		result.push_back(text.ToString());
	}
	return result;
}

LogicalType ParseType(ClientContext &context, const string &text) {
	auto type = TransformStringToLogicalType(text, context);
	Binder::CreateBinder(context)->BindLogicalType(type);
	return type;
}

LogicalType ParseParameterType(ClientContext &context, const string &text) {
	// a type of the author with this name would be in quotes
	for (auto &any : {LogicalType(LogicalType::ANY), LogicalType::LIST(LogicalType::ANY)}) {
		if (text == any.ToString()) {
			return any;
		}
	}
	return ParseType(context, text);
}

PlParameterMode ParseMode(const string &text) {
	return text == "in"         ? PlParameterMode::IN
	       : text == "out"      ? PlParameterMode::OUT
	       : text == "variadic" ? PlParameterMode::VARIADIC
	                            : PlParameterMode::INOUT;
}

const MacroFunction &GetMacro(const CatalogEntry &entry) {
	return *entry.Cast<MacroCatalogEntry>().macros[0];
}

//! Empty for a procedure and for what is not ours
string VolatilityOf(const Identifier &function) {
	if (function == Identifier(PL_CALL_IMMUTABLE) || function == Identifier(PL_ROWS_IMMUTABLE)) {
		return "IMMUTABLE";
	}
	if (function == Identifier(PL_CALL_STABLE) || function == Identifier(PL_ROWS_STABLE)) {
		return "STABLE";
	}
	if (function == Identifier(PL_CALL_VOLATILE) || function == Identifier(PL_ROWS_VOLATILE)) {
		return "VOLATILE";
	}
	return "";
}

//! The call of our function in the body of a macro
optional_ptr<const FunctionExpression> GetCall(const CatalogEntry &entry) {
	optional_ptr<const ParsedExpression> expression;
	if (entry.type == CatalogType::MACRO_ENTRY) {
		expression = GetMacro(entry).Cast<ScalarMacroFunction>().expression.get();
	} else if (entry.type == CatalogType::TABLE_MACRO_ENTRY) {
		auto &node = *GetMacro(entry).Cast<TableMacroFunction>().query_node;
		if (node.type != QueryNodeType::SELECT_NODE) {
			return nullptr;
		}
		auto &from = node.Cast<SelectNode>().from_table;
		if (!from || from->type != TableReferenceType::TABLE_FUNCTION) {
			return nullptr;
		}
		expression = from->Cast<TableFunctionRef>().function.get();
	}
	if (!expression || expression->GetExpressionClass() != ExpressionClass::FUNCTION) {
		return nullptr;
	}
	auto &call = expression->Cast<FunctionExpression>();
	auto &name = call.FunctionName();
	auto is_ours = !VolatilityOf(name).empty() || name == Identifier(PL_CALL_PROCEDURE);
	auto &arguments = call.GetArguments();
	if (!is_ours || arguments.size() < 2 ||
	    arguments[0].GetExpression().GetExpressionClass() != ExpressionClass::CONSTANT) {
		return nullptr;
	}
	return call;
}

//! A constant, or what EXPORT makes of one: {'version': '1', ..}
optional<Value> ReadConstant(const ParsedExpression &expression) {
	if (expression.GetExpressionClass() == ExpressionClass::CONSTANT) {
		return expression.Cast<ConstantExpression>().GetLiteral().ToValue();
	}
	if (expression.GetExpressionClass() == ExpressionClass::CAST) {
		// of an empty list to a list of texts
		return ReadConstant(expression.Cast<CastExpression>().Child());
	}
	if (expression.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return {};
	}
	auto &function = expression.Cast<FunctionExpression>();
	child_list_t<Value> fields;
	vector<Value> items;
	for (auto &argument : function.GetArguments()) {
		auto value = ReadConstant(argument.GetExpression());
		if (!value) {
			return {};
		}
		auto name = argument.HasName() ? argument.GetName() : argument.GetExpression().GetAlias();
		fields.emplace_back(name, *value);
		items.push_back(*value);
	}
	if (function.FunctionName() == Identifier("struct_pack")) {
		return Value::STRUCT(std::move(fields));
	}
	if (function.FunctionName() == Identifier("list_value")) {
		return Value::LIST(LogicalType::VARCHAR, std::move(items));
	}
	return {};
}

} // namespace

Value PlHeader::ToValue() const {
	child_list_t<Value> result;
	result.emplace_back(Identifier("version"), Value(FORMAT_VERSION));
	result.emplace_back(Identifier("kind"), Value(kind));
	result.emplace_back(Identifier("database"), Value(database));
	result.emplace_back(Identifier("schema"), Value(schema));
	result.emplace_back(Identifier("name"), Value(name));
	result.emplace_back(Identifier("parameters"), ToList(parameters));
	result.emplace_back(Identifier("types"), ToList(types));
	result.emplace_back(Identifier("modes"), ToList(modes));
	result.emplace_back(Identifier("returns"), Value(returns));
	result.emplace_back(Identifier("path"), Value(path));
	result.emplace_back(Identifier("properties"), ToList(GetProperties()));
	return Value::STRUCT(std::move(result));
}

PlHeader PlHeader::FromValue(const Value &value) {
	auto expected = PlHeader().ToValue().type();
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
	if (StringValue::Get(fields[0]) != FORMAT_VERSION) {
		throw BinderException("the function was made by another version of plducksql, create it again");
	}
	PlHeader result;
	result.kind = StringValue::Get(fields[1]);
	result.database = StringValue::Get(fields[2]);
	result.schema = StringValue::Get(fields[3]);
	result.name = StringValue::Get(fields[4]);
	result.parameters = FromList(fields[5]);
	result.types = FromList(fields[6]);
	result.modes = FromList(fields[7]);
	result.returns = StringValue::Get(fields[8]);
	result.path = StringValue::Get(fields[9]);
	for (auto &property : FromList(fields[10])) {
		if (property != PL_NO_PARALLEL) {
			throw BinderException("the function \"%s\" has a property that this plducksql does not know: %s",
			                      result.name, property);
		}
		result.no_parallel = true;
	}
	if (result.types.size() != result.parameters.size() || result.modes.size() != result.parameters.size()) {
		throw BinderException("the header of the function \"%s\" is damaged, create it again", result.name);
	}
	return result;
}

PlSignature PlHeader::GetSignature(ClientContext &context) const {
	PlSignature result;
	result.name = Identifier(name);
	for (idx_t i = 0; i < parameters.size(); i++) {
		result.parameters.push_back(
		    {Identifier(parameters[i]), ParseParameterType(context, types[i]), ParseMode(modes[i])});
		if (result.parameters.back().mode == PlParameterMode::OUT && result.parameters.back().IsAny()) {
			throw BinderException("the header of the function \"%s\" is damaged, create it again", name);
		}
	}
	result.is_procedure = kind == PROCEDURE;
	result.no_parallel = no_parallel;
	if (kind == FUNCTION) {
		result.returns = ParseType(context, returns);
	} else if (!returns.empty()) {
		result.returns_rows = ParseType(context, returns);
		if (result.returns_rows->id() != LogicalTypeId::STRUCT) {
			throw BinderException("the header of the function \"%s\" is damaged, create it again", name);
		}
	}
	if (kind == TABLE_FUNCTION && !result.returns_rows) {
		throw BinderException("the header of the function \"%s\" is damaged, create it again", name);
	}
	return result;
}

vector<string> PlHeader::GetProperties() const {
	return no_parallel ? vector<string> {PL_NO_PARALLEL} : vector<string>();
}

string PlHeader::ReturnsToString() const {
	return kind == FUNCTION || returns.empty() ? returns : "TABLE" + returns.substr(string("STRUCT").size());
}

bool IsPlObject(const CatalogEntry &entry, const char *kind) {
	auto call = GetCall(entry);
	if (!call) {
		return false;
	}
	auto is_procedure = call->FunctionName() == Identifier(PL_CALL_PROCEDURE);
	auto found = is_procedure                             ? PlHeader::PROCEDURE
	             : entry.type == CatalogType::MACRO_ENTRY ? PlHeader::FUNCTION
	                                                      : PlHeader::TABLE_FUNCTION;
	return string(kind) == found;
}

optional<PlStoredObject> ReadPlObject(const CatalogEntry &entry) {
	PlStoredObject result;
	Value header;
	if (auto call = GetCall(entry)) {
		auto &arguments = call->GetArguments();
		result.body = arguments[0].GetExpression().Cast<ConstantExpression>().GetLiteral().ToValue().ToString();
		auto constant = ReadConstant(arguments[1].GetExpression());
		if (!constant) {
			return {};
		}
		header = *constant;
		result.volatility = VolatilityOf(call->FunctionName());
	} else if (entry.type == CatalogType::MACRO_ENTRY && entry.tags.contains(TAG_HEADER)) {
		result.body = entry.tags.at(TAG_BODY);
		result.volatility = entry.tags.at(TAG_VOLATILITY);
		header = Value(entry.tags.at(TAG_HEADER)).DefaultCastAs(PlHeader().ToValue().type());
	} else {
		return {};
	}
	result.header = PlHeader::FromValue(header);
	auto &defaults = GetMacro(entry).default_parameters;
	for (idx_t i = 0; i < result.header.parameters.size(); i++) {
		result.defaults.emplace_back();
		auto entry_default = defaults.find(Identifier(result.header.parameters[i]));
		if (entry_default == defaults.end()) {
			continue;
		}
		auto constant = ReadConstant(*entry_default->second);
		if (!constant || !IsMissingArgument(constant->type())) {
			result.defaults.back() = entry_default->second->Copy();
		}
	}
	return result;
}

vector<CatalogSearchEntry> GetAuthorPath(ClientContext &context, const PlHeader &header, const string &body) {
	auto path = CatalogSearchEntry::ParseList(header.path);
	Identifier made_in(header.database);
	auto type = header.kind == PlHeader::FUNCTION ? CatalogType::MACRO_ENTRY : CatalogType::TABLE_MACRO_ENTRY;
	auto is_here = [&](const Identifier &database) {
		EntryLookupInfo lookup(type, QualifiedName(database, Identifier(header.schema), Identifier(header.name)));
		auto entry = Catalog::GetEntry(context, lookup, OnEntryNotFound::RETURN_NULL);
		auto call = entry ? GetCall(*entry) : nullptr;
		return call && call->GetArguments()[0].GetExpression().Equals(*ConstantExpression::String(body));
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

bool IsMissingArgument(const LogicalType &type) {
	return type.id() == LogicalTypeId::STRUCT && StructType::GetChildCount(type) == 1 &&
	       StructType::GetChildName(type, 0) == Identifier(MISSING);
}

static Identifier ValueName(const Identifier &parameter, idx_t place) {
	return Identifier(parameter.GetIdentifierName() + "[" + to_string(place + 1) + "]");
}

void AddPlParameters(MacroFunction &macro, const vector<PlParameter> &parameters,
                     const vector<unique_ptr<ParsedExpression>> &defaults) {
	auto missing = [](const Identifier &name) {
		auto result = ConstantExpression::FromValue(Value::STRUCT({{Identifier(MISSING), Value::BOOLEAN(true)}}));
		result->SetAlias(name);
		return result;
	};
	bool has_default = false;
	for (idx_t i = 0; i < parameters.size(); i++) {
		auto &name = parameters[i].name;
		if (parameters[i].mode == PlParameterMode::VARIADIC) {
			for (idx_t place = 0; place < PL_MAX_VALUES; place++) {
				auto value_name = ValueName(name, place);
				macro.parameters.push_back(make_uniq<ColumnRefExpression>(value_name));
				macro.types.push_back(LogicalType::UNKNOWN);
				macro.default_parameters[value_name] = missing(value_name);
			}
			continue;
		}
		macro.parameters.push_back(make_uniq<ColumnRefExpression>(name));
		macro.types.push_back(LogicalType::UNKNOWN);
		unique_ptr<ParsedExpression> value;
		if (defaults[i]) {
			value = defaults[i]->Copy();
		} else if (parameters[i].mode == PlParameterMode::OUT) {
			value = ConstantExpression::Null();
		} else if (has_default) {
			value = missing(name);
		}
		if (value) {
			has_default = true;
			value->SetAlias(name);
			macro.default_parameters[name] = std::move(value);
		}
	}
}

vector<unique_ptr<ParsedExpression>> GetPlArguments(const vector<PlParameter> &parameters) {
	vector<unique_ptr<ParsedExpression>> result;
	for (auto &parameter : parameters) {
		if (parameter.mode != PlParameterMode::VARIADIC) {
			result.push_back(make_uniq<ColumnRefExpression>(parameter.name));
			continue;
		}
		vector<unique_ptr<ParsedExpression>> values;
		for (idx_t place = 0; place < PL_MAX_VALUES; place++) {
			values.push_back(make_uniq<ColumnRefExpression>(ValueName(parameter.name, place)));
		}
		result.push_back(MakePlValues(std::move(values)));
	}
	return result;
}

unique_ptr<ParsedExpression> MakePlValues(vector<unique_ptr<ParsedExpression>> values) {
	return make_uniq<FunctionExpression>(
	    QualifiedName(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA), Identifier(PL_VALUES)),
	    std::move(values));
}

//! list_value(..) of those that the call gives
static unique_ptr<Expression> BindValues(FunctionBindExpressionInput &input) {
	vector<unique_ptr<Expression>> values;
	for (auto &value : input.children) {
		if (!IsMissingArgument(value->GetReturnType())) {
			values.push_back(std::move(value));
		}
	}
	return FunctionBinder(input.context)
	    .BindScalarFunction(Identifier(DEFAULT_SCHEMA), Identifier("list_value"), std::move(values));
}

static void RunValues(DataChunk &, ExpressionState &, Vector &) {
	throw InternalException("plducksql: list_value should stand here");
}

void RegisterPlValues(ExtensionLoader &loader) {
	ScalarFunction values(PL_VALUES, {}, LogicalType::ANY, RunValues, nullptr, nullptr, nullptr, LogicalType::ANY,
	                      FunctionStability::CONSISTENT, FunctionNullHandling::SPECIAL_HANDLING);
	values.SetBindExpressionCallback(BindValues);
	loader.RegisterFunction(std::move(values));
}

void TagInlined(CreateMacroInfo &info, const PlHeader &header, const string &body, const string &volatility) {
	info.tags[TAG_HEADER] = header.ToValue().ToString();
	info.tags[TAG_BODY] = body;
	info.tags[TAG_VOLATILITY] = volatility;
}

} // namespace plducksql
