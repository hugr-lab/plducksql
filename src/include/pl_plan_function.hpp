#pragma once

namespace duckdb {
class ExtensionLoader;
} // namespace duckdb

namespace plducksql {

//! plducksql_plan('<body>'): the plan of a block, nothing runs
void RegisterPlPlanFunction(duckdb::ExtensionLoader &loader);

} // namespace plducksql
