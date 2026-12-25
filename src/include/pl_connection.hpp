#pragma once

#include "pl_tree.hpp"

#include "duckdb/main/connection.hpp"
#include "duckdb/main/query_result_stream.hpp"

namespace duckdb {
class AttachedDatabase;
class BufferManager;
struct CatalogSearchEntry;
} // namespace duckdb

namespace plducksql {

//! Throws if DuckDB is not the one whose private fields were checked
void CheckDuckDBSource(const string &source_id);

//! The rows of a query that runs
class PlStream : public QueryResultStream<> {
public:
	PlStream(unique_ptr<QueryResult> result, string text)
	    : QueryResultStream<>(std::move(result)), text(std::move(text)) {
	}

	//! That of an EXECUTE: its errors show their place in it. Empty: in the body
	const string text;
};

//! Runs the queries of a block: a context of its own inside the transaction of the caller, with the caller's temporary
//! objects, search path and settings. It stops when the caller is cancelled or out of time.
//! The caller must not run anything meanwhile, and its transaction must not end before this object
class PlConnection {
public:
	explicit PlConnection(ClientContext &caller);
	//! With names of its own: this search path, and none of the caller's temporary objects
	PlConnection(ClientContext &caller, vector<CatalogSearchEntry> path);
	~PlConnection();

	//! The search path of a context, each entry with its database
	static vector<CatalogSearchEntry> GetPath(ClientContext &context);
	//! Whether a query failed only because another one in the same transaction had failed
	static bool IsAborted(const ErrorData &error);
	//! Lets the transaction go on after an error of a query. Only when nothing was written: nothing is undone
	static void ForgetError(ClientContext &context);

	ClientContext &GetContext() const {
		return *connection.context;
	}
	//! Plans the statement and starts it. The rows are read from the stream; an error is thrown
	unique_ptr<PlStream> Start(unique_ptr<SQLStatement> statement, identifier_map_t<BoundParameterData> &parameters,
	                           const string &text = string());
	//! The next rows, nullptr at the end
	static unique_ptr<DataChunk> Fetch(PlStream &stream);

private:
	PlConnection(ClientContext &caller, vector<CatalogSearchEntry> path, bool share_temporary_objects);

	ClientContext &caller;
	Connection connection;
	shared_ptr<AttachedDatabase> own_temporary_objects;
	unique_ptr<BufferManager> own_buffer_manager;
};

//! A transaction of its own beside that of the caller, with the caller's search path and settings but not its temporary
//! objects. Without a Commit it is undone in the end
class PlOwnTransaction {
public:
	//! With a database: the only one that it may write to
	PlOwnTransaction(ClientContext &caller, const Identifier &database);

	ClientContext &GetContext() const {
		return *connection.context;
	}
	//! It is over after that, with an error too
	void Commit();

private:
	Connection connection;
};

} // namespace plducksql
