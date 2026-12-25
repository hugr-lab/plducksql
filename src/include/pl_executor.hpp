#pragma once

#include "pl_batch.hpp"
#include "pl_connection.hpp"
#include "pl_procedure.hpp"
#include "pl_program.hpp"
#include "pl_variables.hpp"

#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/execution/expression_executor.hpp"

namespace plducksql {

//! From how many rows on a query runs once for all of them, 0: never. The answers are the same. Below the default a
//! query for each row is faster
constexpr const char *PL_BATCH_SETTING = "plducksql_batch_rows";
constexpr const idx_t PL_BATCH_ROWS = 8;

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

//! What RETURN NEXT and RETURN QUERY gave: the number of the call, then the columns
class PlRows {
public:
	PlRows(ClientContext &context, const vector<LogicalType> &columns);

	//! The values are cast to the columns. The numbers are BIGINT, as many as there are rows
	void Append(ClientContext &context, Vector &numbers, vector<Vector> &values, idx_t count);
	void Append(PlRows &other);
	//! The next rows without the numbers, copied: they do not need this object. No rows at the end
	void Scan(DataChunk &result);
	//! Drops the rows
	void Clear();
	idx_t Count() const {
		return rows->Count();
	}
	//! For each of the calls the list of its rows
	void GetLists(Vector &result, idx_t call_count) const;

private:
	unique_ptr<ColumnDataCollection> rows;
	ColumnDataScanState scan;
	bool is_scanning = false;
};

//! Runs a program for up to a vector of rows at once: each row has variables and a place of its own, and the rows that
//! are at the same step take it together. A block is one row
//! Lives inside one transaction
class PlExecutor {
public:
	PlExecutor(ClientContext &context, const PlProgram &program, idx_t count);
	//! A call of a procedure: one row
	PlExecutor(const PlProcedure &procedure, PlCallStack &stack);

	//! The variables, a column for each slot. The parameters are set here before the run
	DataChunk frame;
	//! How many queries were run
	idx_t query_count = 0;

public:
	//! With the procedures that it calls. A Fetch after it only reads the rows
	void Run();
	//! One call of a function with rows: goes on until it has some for the result. None: it has ended
	void Fetch(DataChunk &result);
	//! After the run: the rows of each call
	void GetLists(Vector &result) const;
	//! .. and those of a single one
	unique_ptr<PlRows> TakeRows();

private:
	PlExecutor(unique_ptr<PlHome> own_home, const PlProgram &program, idx_t count);
	PlExecutor(PlHome &home, const PlProgram &program, idx_t count, optional_ptr<PlCallStack> stack);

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
		//! RUN: whether the query may serve all taken rows at once. Not set: nobody has looked
		optional<bool> can_batch;
		//! .. and what it gives then
		PlQueryLook look;
		//! RETURN_QUERY: a query whose rows leave while it runs, and how many have
		unique_ptr<PlConnection> connection;
		unique_ptr<QueryResultStream<>> stream;
		int64_t rows_given = 0;
		//! CALL: what bound belongs to
		shared_ptr<PlProcedure> procedure;
		//! .. the parameters that get the values of bound
		vector<idx_t> inputs;
		//! .. the parameters that set a variable at the end, and its slot
		vector<pair<idx_t, idx_t>> outputs;
		DataChunk result;
	};

	//! Goes on until the end, or until a procedure is called: true. Fetch lets it stop when there are rows
	bool RunSteps();
	//! Takes the rows that are furthest behind, so that those that went different ways meet again. False: all are done
	bool TakeStep();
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
	//! Runs it once for all of them. The columns get the values of the only row that each has, or NULL. False: it has
	//! to run row by row, which gives the same answer or the right error
	bool RunBatch(const PlStep &step, DataChunk &columns, vector<int64_t> &counts);
	unique_ptr<QueryResultStream<>> StartBatch(const PlStep &step);
	void FillFromBatch(const PlStep &step, DataChunk &columns, vector<int64_t> &counts);
	//! The same for a query that gives rows of the result
	void ReturnFromBatch(const PlStep &step, vector<int64_t> &counts);
	void ReturnRow(const PlStep &step);
	void ReturnQuery(const PlStep &step);
	//! A chunk of the query. False: that was all
	bool ReturnChunk(const PlStep &step);
	void CheckColumns(idx_t column_count, const char *source) const;
	void AppendRows(DataChunk &chunk, idx_t row);
	bool CanBatch(const PlStep &step);
	//! The variables of a row that the query of the step uses
	identifier_map_t<BoundParameterData> GetParameters(const PlStep &step, idx_t row);
	PlConnection &GetConnection();
	//! Runs it for one row: the values of the targets go to the result. Returns ROW_COUNT, nothing for DDL
	optional_idx RunQueryForRow(const PlStep &step, idx_t row, DataChunk &result, idx_t position);
	//! The same for a query that gives a RECORD its row
	void RunQueryForRecord(const PlStep &step);
	//! The row as a value. Its number of rows is added to the counts
	Value RunQueryForRecordOfRow(const PlStep &step, idx_t row, vector<int64_t> &counts);
	//! Sets FOUND and ROW_COUNT of the taken rows
	void StoreCounts(const vector<int64_t> &counts);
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
	void FetchTurn(const PlStep &step);
	void Close(const PlStep &step);
	//! Gives a variable of a FOR or a record its type. The value is lost when the type is another one
	void SetType(idx_t slot, const LogicalType &type);
	void Jump(const PlStep &step);
	[[noreturn]] void Raise(const PlStep &step);
	//! Puts the procedure on the stack
	void Call(const PlStep &step);
	StepState &GetCallState(const PlStep &step);
	//! Finds the parameter of each argument
	void BindArguments(const PlStep &step, StepState &state);
	//! The slot of the variable that stands in the place of an OUT or INOUT parameter
	idx_t FindOutput(const PlStep &step, const ParsedExpression &argument, const Identifier &parameter) const;
	//! Before it runs: whether its rows have a place
	void CheckCalledRows(const PlStep &step, const PlProcedure &procedure) const;
	//! The procedure has ended
	void EndCall(PlExecutor &callee);
	//! What DuckDB does for a statement before it starts
	void StartWrites(const StatementProperties &properties);
	//! Of this body only
	void FinishOwnStreams();
	void ForgetChecks();

	unique_ptr<PlHome> own_home;
	PlHome &home;
	ClientContext &context;
	const PlProgram &program;
	const idx_t count;
	idx_t batch_rows = PL_BATCH_ROWS;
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
	//! Not set without RETURNS TABLE
	unique_ptr<PlRows> returned;
	//! Whether to stop when there are rows for a vector
	bool is_stopping = false;
	bool has_ended = false;
	DataChunk slice;
	SelectionVector true_rows;
	//! Made when a procedure is called first
	unique_ptr<PlCallStack> own_stack;
	optional_ptr<PlCallStack> stack;
};

} // namespace plducksql
