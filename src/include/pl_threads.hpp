#pragma once

#include "pl_tree.hpp"

namespace duckdb {
class ClientContext;
class ExtensionLoader;
class OptimizerExtension;
} // namespace duckdb

namespace plducksql {

//! How many steps of one call may run at the same time, when a step of another extension asks for it
constexpr const char *PL_PARALLEL_SETTING = "plducksql_parallel_steps";
//! How many threads one query of a body may take, 0: as many as DuckDB gives it
constexpr const char *PL_THREADS_SETTING = "plducksql_threads";

//! Puts the limit that the caller has on all queries of the context, which belongs to a body
void LimitPlThreads(ClientContext &caller, ClientContext &context);

//! Whether the caller has one
bool HasPlThreadLimit(ClientContext &context);

//! Whether it is the optimizer that sets the limit. It has nothing to do with the nodes of a body
bool IsPlThreads(const OptimizerExtension &extension);

void RegisterPlThreads(ExtensionLoader &loader);

} // namespace plducksql
