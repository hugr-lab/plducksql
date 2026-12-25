#include "plducksql_extension.hpp"

#include "pl_function.hpp"
#include "pl_grammar.hpp"
#include "pl_plan_function.hpp"
#include "pl_variables.hpp"

#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace plducksql {

namespace {

void VersionFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.Reference(Value(PlducksqlExtension().Version()), count_t(args.size()));
}

void LoadInternal(ExtensionLoader &loader) {
	loader.RegisterFunction(ScalarFunction("plducksql_version", {}, LogicalType::VARCHAR, VersionFunction));
	RegisterPlPlanFunction(loader);
	RegisterPlVariables(loader);
	RegisterPlFunctions(loader);
	RegisterPlGrammar(loader);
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
