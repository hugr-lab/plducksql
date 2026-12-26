#include "plducksql_extension.hpp"

#include "pl_executor.hpp"
#include "pl_function.hpp"
#include "pl_grammar.hpp"
#include "pl_plan_function.hpp"
#include "pl_procedure.hpp"
#include "pl_table_function.hpp"
#include "pl_variables.hpp"

#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace plducksql {

namespace {

void VersionFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.Reference(Value(PlducksqlExtension().Version()), count_t(args.size()));
}

//! Always with quotes: which words need them depends on the grammars in use
void QuoteIdent(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, [&](string_t name) {
		return StringVector::AddString(result, SQLQuotedIdentifier::ToString(name.GetString()));
	});
}

void QuoteLiteral(DataChunk &args, ExpressionState &, Vector &result) {
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, [&](string_t value) {
		return StringVector::AddString(result, SQLString::ToString(value.GetString()));
	});
}

void LoadInternal(ExtensionLoader &loader) {
	loader.RegisterFunction(ScalarFunction("plducksql_version", {}, LogicalType::VARCHAR, VersionFunction));
	// for the text of an EXECUTE
	loader.RegisterFunction(ScalarFunction("quote_ident", {LogicalType::VARCHAR}, LogicalType::VARCHAR, QuoteIdent));
	ScalarFunction quote_literal("quote_literal", {LogicalType::ANY}, LogicalType::VARCHAR, QuoteLiteral);
	quote_literal.SetResolveTypesCallback([](ResolveScalarFunctionTypesInput &input) {
		// of any type: DuckDB casts it
		input.GetBoundFunction().GetArguments()[0] = LogicalType::VARCHAR;
	});
	loader.RegisterFunction(std::move(quote_literal));
	RegisterPlPlanFunction(loader);
	RegisterPlVariables(loader);
	RegisterPlFunctions(loader);
	RegisterPlProcedures(loader);
	RegisterPlTableFunctions(loader);
	RegisterPlGrammar(loader);
	DBConfig::GetConfig(loader.GetDatabaseInstance())
	    .AddExtensionOption(Identifier(PL_BATCH_SETTING),
	                        "From how many calls of a plducksql function on its queries run once for all, 0: never",
	                        LogicalType::UBIGINT, Value::UBIGINT(PL_BATCH_ROWS));
}

} // namespace

} // namespace plducksql

namespace duckdb {

void PlducksqlExtension::Load(ExtensionLoader &loader) {
	plducksql::LoadInternal(loader);
}

std::string PlducksqlExtension::Name() {
	return "plducksql";
}

std::string PlducksqlExtension::Version() const {
#ifdef EXT_VERSION_PLDUCKSQL
	return EXT_VERSION_PLDUCKSQL;
#else
	return "experimental";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(plducksql, loader) {
	plducksql::LoadInternal(loader);
}
}
