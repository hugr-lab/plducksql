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

//! The tree of a parsed DO, or nullptr for any other statement
optional_ptr<PlBlock> GetPlBlock(SQLStatement &statement);

//! Makes DO and CREATE FUNCTION statements of every connection, open or to come
void RegisterPlGrammar(ExtensionLoader &loader);

} // namespace plducksql
