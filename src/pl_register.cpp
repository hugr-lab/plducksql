#include "pl_register.hpp"

#include "pl_executor.hpp"
#include "pl_fold.hpp"
#include "pl_function.hpp"
#include "pl_grammar.hpp"
#include "pl_inline.hpp"
#include "pl_operators.hpp"
#include "pl_plan_function.hpp"
#include "pl_procedure.hpp"
#include "pl_table_function.hpp"
#include "pl_threads.hpp"
#include "pl_variables.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace plducksql {

namespace {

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

} // namespace

void RegisterPlducksql(ExtensionLoader &loader, const string &version) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	if (config.HasExtensionOption(Identifier(PL_BATCH_SETTING))) {
		throw InvalidInputException("this database has plducksql already: another extension brought it");
	}
	auto shown = make_shared_ptr<string>(version);
	loader.RegisterFunction(ScalarFunction("plducksql_version", {}, LogicalType::VARCHAR,
	                                       [shown](DataChunk &args, ExpressionState &, Vector &result) {
		                                       result.Reference(Value(*shown), count_t(args.size()));
	                                       }));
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
	RegisterPlInline(loader);
	RegisterPlOperators(loader);
	RegisterPlThreads(loader);
	RegisterPlFold(loader);
	RegisterPlGrammar(loader);
	config.AddExtensionOption(Identifier(PL_BATCH_SETTING),
	                          "From how many calls of a plducksql function on its queries run once for all, 0: never",
	                          LogicalType::UBIGINT, Value::UBIGINT(PL_BATCH_ROWS));
}

} // namespace plducksql
