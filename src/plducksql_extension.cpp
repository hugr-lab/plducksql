#include "plducksql_extension.hpp"

#include "pl_grammar.hpp"
#include "pl_plan_function.hpp"

#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

namespace {

void PlducksqlVersionFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	result.Reference(Value(PlducksqlExtension().Version()), count_t(args.size()));
}

void LoadInternal(ExtensionLoader &loader) {
	loader.RegisterFunction(ScalarFunction("plducksql_version", {}, LogicalType::VARCHAR, PlducksqlVersionFunction));
	RegisterPlPlanFunction(loader);
	RegisterPlGrammar(loader);
}

} // namespace

void PlducksqlExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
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
	duckdb::LoadInternal(loader);
}
}
