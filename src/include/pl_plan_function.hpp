#pragma once

namespace duckdb {

class ExtensionLoader;

//! plducksql_plan('<body>'): the plan of a block, nothing runs
void RegisterPlPlanFunction(ExtensionLoader &loader);

} // namespace duckdb
