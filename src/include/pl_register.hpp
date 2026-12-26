#pragma once

#include "duckdb/common/string.hpp"

namespace duckdb {
class ExtensionLoader;
} // namespace duckdb

namespace plducksql {

//! Adds the language to the database: all that this extension does when it is loaded. Another extension that builds
//! these sources into itself calls it from its own Load, see plducksql_sources.cmake. Throws when the database has it
//! already
void RegisterPlducksql(duckdb::ExtensionLoader &loader, const duckdb::string &version);

} // namespace plducksql
