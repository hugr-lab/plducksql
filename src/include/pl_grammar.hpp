#pragma once

#include "pl_tree.hpp"

namespace duckdb {
class ExtensionLoader;
class ClientContext;
} // namespace duckdb

namespace plducksql {

//! The tree of a body, read as DO would read it on this connection
unique_ptr<PlBlock> ParsePlBlock(ClientContext &context, const string &body);

//! The tree of the body of a function. Whether the connection reads CREATE FUNCTION does not matter
unique_ptr<PlBlock> ParsePlFunctionBody(ClientContext &context, const string &body, const PlSignature &signature);

//! The tree of a parsed DO, also below an EXPLAIN, or nullptr for any other statement
optional_ptr<PlBlock> GetPlBlock(SQLStatement &statement);

//! A DO of a tree that was made without our grammar, as from T-SQL. It runs as a parsed one does and refuses what that
//! refuses. The text is what the places of the nodes are in: it is shown, never read, and may be empty
unique_ptr<SQLStatement> MakePlStatement(unique_ptr<PlBlock> block, const string &text = string());

//! Makes DO and CREATE FUNCTION statements of every connection, open or to come
void RegisterPlGrammar(ExtensionLoader &loader);

} // namespace plducksql
