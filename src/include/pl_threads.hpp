#pragma once

#include "pl_tree.hpp"

namespace duckdb {
class ClientContext;
class ExtensionLoader;
} // namespace duckdb

namespace plducksql {

//! How many steps of one call may run at the same time, when a step of another extension asks for it
constexpr const char *PL_PARALLEL_SETTING = "plducksql_parallel_steps";
//! How many threads one query of a body may take, 0: as many as DuckDB gives it
constexpr const char *PL_THREADS_SETTING = "plducksql_threads";

//! Puts the limit that the caller has on all queries of the context, which belongs to a body
void LimitPlThreads(ClientContext &caller, ClientContext &context);

void RegisterPlThreads(ExtensionLoader &loader);

} // namespace plducksql
