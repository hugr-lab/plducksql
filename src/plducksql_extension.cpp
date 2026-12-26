#include "plducksql_extension.hpp"

#include "pl_register.hpp"

#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

void PlducksqlExtension::Load(ExtensionLoader &loader) {
	plducksql::RegisterPlducksql(loader, duckdb::PlducksqlExtension().Version());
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
	plducksql::RegisterPlducksql(loader, duckdb::PlducksqlExtension().Version());
}
}
