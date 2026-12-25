#pragma once

namespace duckdb {
class ExtensionLoader;
} // namespace duckdb

namespace plducksql {

//! What the macro of a function with rows calls
void RegisterPlTableFunctions(duckdb::ExtensionLoader &loader);

} // namespace plducksql
