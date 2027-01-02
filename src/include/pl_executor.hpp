#pragma once

#include "pl_batch.hpp"
#include "pl_connection.hpp"
#include "pl_procedure.hpp"
#include "pl_program.hpp"
#include "pl_variables.hpp"

#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/temporary_memory_manager.hpp"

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
	unique_ptr<PlStream> stream;
	unique_ptr<DataChunk> chunk;
	idx_t position = 0;
	//! Whether the row was fetched and not taken yet: the step failed for another one
	bool is_waiting = false;
	idx_t turns = 0;
	//! What a RECORD gets
	LogicalType row_type;

public:
	//! Moves to the next row of the chunk. False: there is none
	bool Next();
};

//! What RETURN NEXT and RETURN QUERY gave, or a table variable: the number of the call, then the columns
class PlRows {
public:
	//! In memory: no file is written. It reserves its memory as a join or a sort does, within the operator_memory_limit
	//! of the connection, and gets an error when it is not given enough
	PlRows(ClientContext &context, const vector<LogicalType> &columns, bool in_memory = false);

	//! The values are cast to the columns. The numbers are BIGINT, as many as there are rows
	void Append(ClientContext &context, Vector &numbers, vector<Vector> &values, idx_t count);
	void Append(PlRows &other);
	//! The same when the memory of the other one may be gone earlier
	void AppendCopy(const PlRows &other);
	//! The next rows without the numbers, copied: they do not need this object. No rows at the end
	void Scan(DataChunk &result);
	//! In memory: an error when it may not have this much. Nothing for others
	void Reserve(idx_t size);
	//! Drops the rows. Who reads them at this moment keeps them
	void Clear();
	//! .. those of some calls
	void Remove(const SelectionVector &calls, idx_t count);
	const shared_ptr<ColumnDataCollection> &GetCollection() const {
		return rows;
	}
	idx_t Count() const {
		return rows->Count();
	}
	//! For each of the calls the list of its rows
	void GetLists(Vector &result, idx_t call_count) const;

private:
	shared_ptr<ColumnDataCollection> MakeRows(vector<LogicalType> types) const;

	ClientContext &context;
	BufferManager &buffer_manager;
	//! Only in memory. Others that reserve see it, and go to disk earlier
	unique_ptr<TemporaryMemoryState> memory;
	shared_ptr<ColumnDataCollection> rows;
	ColumnDataScanState scan;
	bool is_scanning = false;
};

//! A named transaction from its BEGIN on
struct PlOpenTransaction {
	PlOpenTransaction(ClientContext &caller, const Identifier &database)
	    : transaction(caller, database), home(transaction.GetContext()) {
	}

	PlOwnTransaction transaction;
	//! What its statements run on. Gone before the transaction ends
	PlHome home;
	//! The USING of BEGIN: in the order of the names a value or a table
	vector<Value> values;
	vector<shared_ptr<PlRows>> tables;
	//! An error left AT: only ROLLBACK is left
	bool is_broken = false;
};

//! What the INTO of a transaction gives, in its order a value or a table. The rows are in the memory of the caller
struct PlResults {
	vector<Value> values;
	vector<unique_ptr<PlRows>> tables;
};

//! Takes a part of memory_limit for memory that DuckDB does not count itself
class PlReservation {
public:
	explicit PlReservation(BufferManager &manager) : manager(manager) {
	}
	~PlReservation() {
		manager.FreeReservedMemory(size);
	}
	PlReservation(const PlReservation &) = delete;
	PlReservation &operator=(const PlReservation &) = delete;

	//! Throws when there is not that much, the size is the old one then
	void Resize(idx_t new_size) {
		if (new_size > size) {
			manager.ReserveMemory(new_size - size);
		} else {
			manager.FreeReservedMemory(size - new_size);
		}
		size = new_size;
	}
	idx_t GetSize() const {
		return size;
	}

private:
	BufferManager &manager;
	idx_t size = 0;
};

//! Runs a program for up to a vector of rows at once: each row has variables and a place of its own, and the rows that
//! are at the same step take it together. A block is one row
//! Lives inside one transaction
class PlExecutor {
public:
	PlExecutor(ClientContext &context, const PlProgram &program, idx_t count);
	//! A call of a procedure: one row
	PlExecutor(const PlProcedure &procedure, PlCallStack &stack);
	//! The text of an EXECUTE, with the names of the body around it
	PlExecutor(PlHome &home, shared_ptr<PlProgram> program, PlCallStack &stack);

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
	friend class StepFrame;

	PlExecutor(unique_ptr<PlHome> own_home, const PlProgram &program, idx_t count);
	PlExecutor(PlHome &home, const PlProgram &program, idx_t count, optional_ptr<PlCallStack> stack);

	//! How far the statement of a step came
	enum class Progress : uint8_t { NONE, SUBMITTED, RUNNING };

	struct StepState {
		//! Those of the step that had to wait for a type
		vector<unique_ptr<Expression>> bound;
		unique_ptr<ExpressionExecutor> executor;
		//! An EXECUTE in the place of a query: its text, its query with the names marked and the values of USING
		string text;
		unique_ptr<SQLStatement> query;
		vector<Value> values;
		//! RUN, OPEN: the statement with its variables marked
		unique_ptr<SQLStatement> statement;
		vector<PlQueryVariable> variables;
		vector<PlUsedVariable> used;
		bool writes = false;
		//! Whether it changes rows or the catalog: COPY .. TO writes, but not into the transaction
		bool changes_data = false;
		Progress progress = Progress::NONE;
		//! Whether DuckDB has found no conflict of names, for a statement that gets values in place of variables
		bool is_checked = false;
		//! RUN: whether the query may serve all taken rows at once. Not set: nobody has looked
		optional<bool> can_batch;
		//! .. and what it gives then
		PlQueryLook look;
		//! ADD_ROWS: a query whose rows leave while it runs, and how many have
		unique_ptr<PlConnection> connection;
		unique_ptr<PlStream> stream;
		int64_t rows_given = 0;
		//! A leaf that runs beside others: its query, with the connection above, until the step takes it
		unique_ptr<PlStream> started;
		//! .. whether it may. Not set: nobody has looked
		optional<bool> only_reads;
		//! CALL: what bound belongs to
		shared_ptr<PlProcedure> procedure;
		//! .. and the same with the types of the arguments, if it has a parameter of type ANY
		shared_ptr<PlProcedure> callee;
		//! .. the parameters that get the values of bound
		vector<idx_t> inputs;
		//! CALL, EXECUTE: the parameters that set a variable at the end, and its slot
		vector<pair<idx_t, idx_t>> outputs;
		DataChunk result;
	};

	//! Runs this body and all that it calls
	void RunCalls();
	//! Goes on until the end, or until a procedure is called: true. Fetch lets it stop when there are rows. The error
	//! is set when no handler of this body took it
	bool RunSteps(optional<ErrorData> &error);
	//! Runs the step for the taken rows
	void TryStep(const PlStep &step, optional<ErrorData> &error);
	//! After an error of the step for several rows: once more for each, and those that fail go to their handlers
	void RunOneByOne(const PlStep &step, optional<ErrorData> &error);
	//! Whether an EXCEPTION is around the current step
	bool IsGuarded() const;
	//! .. here or in a call further out
	bool IsGuardedAnywhere() const;
	//! Sends the taken rows to the handler for the error. False: there is none, or a write failed halfway
	bool Handle(ErrorData &error);
	//! After an error: whether the statement may have changed something
	bool HasChangedData(const PlStep &step, const ErrorData &error);
	//! Takes the rows that are furthest behind, so that those that went different ways meet again. False: all are done
	bool TakeStep();
	void Execute(const PlStep &step);
	StepState &GetState(const PlStep &step);
	//! The same for a step with a query
	StepState &GetQueryState(const PlStep &step);
	void SetStatement(StepState &state, vector<PlQueryVariable> variables, const SQLStatement &source) const;
	//! The value of a variable that the statement uses
	Value GetVariable(const PlStep &step, const StepState &state, idx_t index, idx_t row) const;
	//! Reads the text of the step, and what it sees: a parameter for each name of a value, then those of OUT
	PlSignature ReadText(const PlStep &step, string &text, vector<Value> &values) const;
	//! The tree of the text, checked if somebody checks it
	unique_ptr<PlBlock> ReadBlock(const PlStep &step, const string &text, const PlSignature &signature) const;
	//! Makes the text the statement of the step
	void SetText(const PlStep &step, StepState &state) const;
	//! The variables of the taken rows
	DataChunk &GetInput();
	void Assign(const PlStep &step);
	//! Sets the variable of the taken rows
	void Store(idx_t slot, Vector &value);
	//! Copies the values of the taken rows to their places
	void CopyTaken(Vector &value, Vector &variable) const;
	//! Counts what the variable holds from now on towards memory_limit. Throws when that is too much
	void CountMemory(idx_t slot, const Vector &variable);
	//! The taken rows go on to the next step
	void Advance();
	//! Runs the query of the step for each of the taken rows
	void RunQuery(const PlStep &step);
	//! Runs it once for all of them. The columns get the values of the only row that each has, or NULL. False: it has
	//! to run row by row, which gives the same answer or the right error
	bool RunBatch(const PlStep &step, DataChunk &columns, vector<int64_t> &counts,
	              optional_ptr<PlRows> found = nullptr);
	unique_ptr<PlStream> StartBatch(const PlStep &step);
	void FillFromBatch(const PlStep &step, DataChunk &columns, vector<int64_t> &counts);
	//! The same for a query that gives rows of the result
	void CollectFromBatch(const PlStep &step, PlRows &found, vector<int64_t> &counts);
	void AddRow(const PlStep &step);
	void AddQueryRows(const PlStep &step);
	//! A chunk of the query. False: that was all
	bool ReturnChunk(const PlStep &step);
	//! The types that the rows of the step get
	const vector<LogicalType> &GetRowTypes(const PlStep &step) const;
	//! How many columns its query has to give
	idx_t GetColumnCount(const PlStep &step) const;
	void CheckColumns(const PlStep &step, idx_t column_count, const char *source) const;
	//! Puts the values into the columns of the table variable
	void Collect(const PlStep &step, PlRows &found, Vector &numbers, vector<Vector> &values, idx_t value_count);
	void CollectRows(const PlStep &step, PlRows &found, DataChunk &chunk, idx_t row);
	//! Gives the rows to the result or to the table variable
	void AddFound(const PlStep &step, PlRows &found);
	//! Adds the table variables that the statement reads. The call is the number that their rows have
	void AddTables(const PlStep &step, SQLStatement &statement, const ParsedExpression &call);
	void AddTables(const PlStep &step, SQLStatement &statement, idx_t row);
	void CheckTableNames(const PlStep &step);
	//! That of a call further out of the same procedure, or a new one
	shared_ptr<PlRows> GetSharedTable(idx_t index);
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
	//! Gives a step of another extension a frame
	void RunForeign(const PlStep &step);
	//! All steps of the leaf
	void RunLeaf(const PlStep &step, idx_t leaf);
	void RunLeaves(const PlStep &step, const vector<idx_t> &leaves);
	//! .. that one at a time. What was started before an error is given up, and its leaves run one by one
	void RunLeavesTogether(const PlStep &step, const vector<idx_t> &leaves, idx_t limit);
	//! Whether its query may run beside those of the leaves, which come before it
	bool CanStart(const PlStep &step, idx_t leaf, const vector<idx_t> &running);
	void StartLeaf(const PlStep &step, idx_t leaf);
	//! Gives the connection of a leaf back
	void EndLeaf(const PlStep &step, idx_t leaf);
	//! Sets FOUND and ROW_COUNT of the taken rows
	void StoreCounts(const vector<int64_t> &counts);
	//! Starts it on the first of the idle connections
	unique_ptr<PlStream> StartQuery(const PlStep &step, idx_t row);
	//! The statement with the values in place of the variables, so that a rewriter can send all of it to an attached
	//! database. Empty when no such database is there or a value has no SQL text
	unique_ptr<SQLStatement> InsertValues(const PlStep &step, idx_t row,
	                                      identifier_map_t<BoundParameterData> &parameters);
	//! Reads the rest of the queries that run along with a loop: a write must not change what they still have to give
	void FinishStreams(optional_ptr<PlRows> table = nullptr);
	//! Whether the transaction reaches a database that is not DuckDB's. It may allow one query at a time, as Postgres
	bool UsesOtherDatabases() const;
	void ReadAhead(PlCursor &cursor, PlStream &stream);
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
	//! The same with the statements of a text
	void CallText(const PlStep &step);
	//! Before either
	void PrepareCall();
	StepState &GetCallState(const PlStep &step);
	//! Finds the parameter of each argument
	void BindArguments(const PlStep &step, StepState &state);
	//! The slot of the variable that stands in the place of an OUT or INOUT parameter
	idx_t FindOutput(const PlStep &step, const ParsedExpression &argument, const Identifier &parameter) const;
	//! Before it runs: whether its rows have a place
	void CheckCalledRows(const PlStep &step, const PlProcedure &procedure) const;
	//! The procedure has ended
	void EndCall(PlExecutor &callee, optional<ErrorData> &error);
	void BeginTransaction(const PlStep &step);
	void CheckClosed(const PlStep &step) const;
	void RunAt(const PlStep &step);
	void RunWhole(const PlStep &step);
	//! Fresh, with the USING of the step
	unique_ptr<PlOpenTransaction> OpenTransaction(const PlStep &step) const;
	//! Runs the statements of the step in the transaction and returns its INTO
	PlResults RunInside(PlOpenTransaction &open, const PlStep &step);
	//! Sets the INTO: this does not fail
	void TakeResults(const PlStep &step, PlResults &results);
	//! Waits for a random time that grows with the number of tries
	void Pause(idx_t tries) const;
	void CommitTransaction(const PlStep &step);
	//! At the end of a block, and when a jump to this step leaves it: undoes what is still open, which is an error
	void EndTransactions(idx_t next);
	//! Undoes those whose block does not have this step. Returns the first one, if there is any
	optional_idx UndoTransactions(idx_t next);
	//! Gives it to the variable, a record gets the type too
	void SetValue(idx_t slot, const Value &value);
	//! What DuckDB does for a statement before it starts
	void StartWrites(const StatementProperties &properties);
	//! Of this body only. With a table variable: those that read it
	void FinishOwnStreams(optional_ptr<PlRows> table = nullptr);
	void ForgetChecks();

	unique_ptr<PlHome> own_home;
	PlHome &home;
	ClientContext &context;
	//! Of a text
	shared_ptr<PlProgram> own_program;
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
	//! The table variables, each with the rows of all calls
	vector<shared_ptr<PlRows>> tables;
	//! For each PlTry the error that each row has in its handler
	unordered_map<idx_t, vector<ErrorData>> handled;
	//! Not set for one that is not open
	vector<unique_ptr<PlOpenTransaction>> transactions;
	//! Whether the rows of a step run one by one after an error
	bool is_split = false;
	//! Not set without RETURNS TABLE
	unique_ptr<PlRows> returned;
	//! Whether to stop when there are rows for a vector
	bool is_stopping = false;
	bool has_ended = false;
	DataChunk slice;
	SelectionVector true_rows;
	//! What the variables take, all and each. Empty until the first step: the parameters are set from outside
	PlReservation reserved;
	vector<idx_t> sizes;
	//! Made when a procedure is called first
	unique_ptr<PlCallStack> own_stack;
	optional_ptr<PlCallStack> stack;
};

} // namespace plducksql
