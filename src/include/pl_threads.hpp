#pragma once

#include "pl_tree.hpp"

#include "duckdb/common/mutex.hpp"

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

struct PlTurns;

//! One call at a time of the functions with NO_PARALLEL that a query of the user calls, also through other functions.
//! The calls that such a one makes take turns among themselves: if they waited for it, it would never end
class PlAlone {
public:
	//! Waits for the turn
	PlAlone(ClientContext &caller, bool no_parallel);

	//! In the context of the body, before it runs
	void Enter(ClientContext &context) const;

private:
	shared_ptr<PlTurns> turns;
	unique_lock<mutex> turn;
};

//! Lets what runs in the context take turns with what runs in that of the caller
void SharePlTurns(ClientContext &caller, ClientContext &context);

//! Whether it is the optimizer that sets the limit. It has nothing to do with the nodes of a body
bool IsPlThreads(const OptimizerExtension &extension);

void RegisterPlThreads(ExtensionLoader &loader);

} // namespace plducksql
