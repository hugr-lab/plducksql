#pragma once

#include "pl_connection.hpp"
#include "pl_program.hpp"
#include "pl_variables.hpp"

#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/execution/expression_executor.hpp"

namespace plducksql {

//! The rows of a FOR that are still to come
struct PlCursor {
	//! The rows that were read ahead, and where the loop is in them
	unique_ptr<ColumnDataCollection> rows;
	ColumnDataScanState scan;
	bool is_scanning = false;
	//! Or a query that runs along with the loop, on a connection of its own
	unique_ptr<PlConnection> connection;
	unique_ptr<QueryResultStream<>> stream;
	unique_ptr<DataChunk> chunk;
	idx_t position = 0;
	idx_t turns = 0;
	//! What a RECORD gets
	LogicalType row_type;

public:
	//! Moves to the next row of the chunk. False: there is none
	bool Next();
};

//! Runs a program for up to a vector of rows at once: each row has variables and a place of its own, and the rows that
//! are at the same step take it together. A block is one row
//! Lives inside one transaction
class PlExecutor {
public:
	PlExecutor(ClientContext &context, const PlProgram &program, idx_t count);

	//! The variables, a column for each slot. The parameters are set here before the run
	DataChunk frame;

public:
	void Run();

private:
	struct StepState {
		//! Those of the step that had to wait for a type
		vector<unique_ptr<Expression>> bound;
		unique_ptr<ExpressionExecutor> executor;
		//! RUN, OPEN: the statement with its variables marked
		unique_ptr<SQLStatement> statement;
		vector<PlQueryVariable> variables;
		vector<PlUsedVariable> used;
		bool writes = false;
		//! Whether DuckDB has found no conflict of names, for a statement that gets values in place of variables
		bool is_checked = false;
		DataChunk result;
	};

	//! Takes the rows that are furthest behind, so that those that went different ways meet again. False: all are done
	bool TakeRows();
	void Execute(const PlStep &step);
	StepState &GetState(const PlStep &step);
	//! The same for a step with a query
	StepState &GetQueryState(const PlStep &step);
	//! The variables of the taken rows
	DataChunk &GetInput();
	void Assign(const PlStep &step);
	//! Sets the variable of the taken rows
	void Store(idx_t slot, Vector &value);
	//! The taken rows go on to the next step
	void Advance();
	//! Runs the query of the step for each of the taken rows
	void RunQuery(const PlStep &step);
	//! Runs it for one row: the values of the targets go to the result. Returns ROW_COUNT, nothing for DDL
	optional_idx RunQueryForRow(const PlStep &step, idx_t row, DataChunk &result, idx_t position);
	//! The same for a query that gives a RECORD its row
	void RunQueryForRecord(const PlStep &step);
	//! Starts it on the first of the idle connections
	unique_ptr<QueryResultStream<>> StartQuery(const PlStep &step, idx_t row);
	//! The statement with the values in place of the variables, so that a rewriter can send all of it to an attached
	//! database. Empty when no such database is there or a value has no SQL text
	unique_ptr<SQLStatement> InsertValues(const PlStep &step, idx_t row,
	                                      identifier_map_t<BoundParameterData> &parameters);
	//! Reads the rest of the queries that run along with a loop: a write must not change what they still have to give
	void FinishStreams();
	//! Whether the transaction reaches a database that is not DuckDB's. It may allow one query at a time, as Postgres
	bool UsesOtherDatabases() const;
	void ReadAhead(PlCursor &cursor, QueryResultStream<> &stream);
	void CloseCursor(unique_ptr<PlCursor> &cursor);
	void Open(const PlStep &step);
	void Fetch(const PlStep &step);
	void Close(const PlStep &step);
	//! Gives a variable of a FOR or a record its type. The value is lost when the type is another one
	void SetType(idx_t slot, const LogicalType &type);
	void Jump(const PlStep &step);
	[[noreturn]] void Raise(const PlStep &step);

	ClientContext &context;
	const PlProgram &program;
	const idx_t count;
	//! The types of the slots, with those of the FOR loops that ran
	vector<LogicalType> types;
	//! The next step of each row
	vector<idx_t> places;
	//! The step being taken and its rows
	idx_t current = 0;
	SelectionVector rows;
	idx_t row_count = 0;
	//! What a step needs to run, made when it is first reached
	vector<unique_ptr<StepState>> states;
	//! For each OPEN those of the rows
	unordered_map<idx_t, vector<unique_ptr<PlCursor>>> cursors;
	DataChunk slice;
	SelectionVector true_rows;
	//! Made when a query finds none. More than one only beside a query that runs along with a loop
	vector<unique_ptr<PlConnection>> connections;
};

} // namespace plducksql
