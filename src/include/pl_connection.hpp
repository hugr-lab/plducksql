#pragma once

#include "pl_tree.hpp"

#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result_stream.hpp"

namespace duckdb {
class AttachedDatabase;
} // namespace duckdb

namespace plducksql {

//! Throws if DuckDB is not the one whose private fields were checked
void CheckDuckDBSource(const string &source_id);

//! Runs the queries of a block: a context of its own inside the transaction of the caller, with the caller's temporary
//! objects, search path and settings. It stops when the caller is cancelled or out of time.
//! The caller must not run anything meanwhile, and its transaction must not end before this object
class PlConnection {
public:
	explicit PlConnection(ClientContext &caller);
	~PlConnection();

	//! Plans the statement and starts it. The rows are read from the stream; an error is thrown
	unique_ptr<QueryResultStream<>> Start(unique_ptr<SQLStatement> statement,
	                                      identifier_map_t<BoundParameterData> &parameters);
	//! The next rows, nullptr at the end
	static unique_ptr<DataChunk> Fetch(QueryResultStream<> &stream);

private:
	ClientContext &caller;
	Connection connection;
	shared_ptr<AttachedDatabase> own_temporary_objects;
};

} // namespace plducksql
