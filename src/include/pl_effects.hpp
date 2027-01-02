#pragma once

#include "pl_tree.hpp"

namespace duckdb {
class ClientContext;
} // namespace duckdb

namespace plducksql {

//! Whether it is a query that is sure to write nothing and has no volatile function: it may run beside others, and once
//! more after an error. Goes by the names of what it calls, without binding it
bool OnlyReads(ClientContext &context, SQLStatement &statement);

//! A function in FROM may do anything, postgres_execute and checkpoint are ones. These only read
bool IsReadingTableFunction(const Identifier &name);

} // namespace plducksql
