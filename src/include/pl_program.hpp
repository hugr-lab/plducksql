#pragma once

#include "pl_plan.hpp"
#include "pl_table_variable.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/planner/expression.hpp"

namespace duckdb {
class ClientContext;
class PhysicalPlan;
} // namespace duckdb

namespace plducksql {

enum class PlStepType : uint8_t {
	ASSIGN,
	RUN,
	JUMP,
	JUMP_WHEN,
	JUMP_UNLESS,
	RAISE,
	//! RAISE; the error of the handler again
	RAISE_AGAIN,
	//! FOR: run the query, take a row or jump to the end, end the loop
	OPEN,
	FETCH,
	CLOSE,
	CALL,
	//! RETURN NEXT and RETURN QUERY. With a table variable: INSERT INTO t and t := query
	ADD_ROW,
	ADD_ROWS,
	//! The DECLARE of a table variable: no rows
	CLEAR_TABLE,
	//! Named transactions. The last one stands at the end of the block that declares it: none may be open there
	BEGIN_TRANSACTION,
	AT_TRANSACTION,
	COMMIT_TRANSACTION,
	ROLLBACK_TRANSACTION,
	WHOLE_TRANSACTION,
	END_TRANSACTION,
	//! The statements of a text, as a CALL of what it holds
	EXECUTE,
	//! A step of another extension. Its leaves come after it, and are run by nobody else
	FOREIGN
};

class PhysicalPlStep;

//! A variable at some place of a block
struct PlVisibleVariable {
	Identifier name;
	idx_t slot;
	//! Of its block or loop, may be empty
	Identifier label;
	bool is_record = false;
	//! It came into AT through USING: only read
	bool is_input = false;
};

struct PlProgram;

//! A variable that crosses the border of a transaction. Both are slots, or both table variables
struct PlCrossing {
	bool is_table;
	idx_t outside;
	idx_t inside;
};

//! Where the parts of an EXECUTE are when its step is reached
struct PlDynamicStep {
	idx_t text_slot;
	//! A row of the values of USING
	optional_idx values_slot;
	//! For each value its other name, may be empty
	vector<Identifier> names;
	//! OUT: the names and the variables
	vector<pair<Identifier, idx_t>> outputs;
	//! Checks the text, may be not set
	shared_ptr<PlPlatform> platform;
};

//! What the executor does at one place of a block
struct PlStep {
	PlStep(PlStepType type, QueryLocation location) : type(type), location(location) {
	}

	PlStepType type;
	//! The place in the text of the body, for an error
	QueryLocation location;
	//! ASSIGN: the value, of the type of the variable; JUMP_*: the condition; RAISE: the values, as text;
	//! ADD_ROW: those of the columns
	vector<unique_ptr<Expression>> expressions;
	//! The same before binding, when it reads or sets a variable of a FOR or a record: the query gives its type
	vector<unique_ptr<ParsedExpression>> unbound;
	//! What unbound and the statement can see
	vector<PlVisibleVariable> visible;
	//! ASSIGN: the variable; CALL: that of the return code
	idx_t slot = 0;
	//! JUMP*: the next step; FETCH: that after the last row; FOREIGN: that after its leaves
	idx_t target = 0;
	//! RAISE: the text around the values. With a code it is the last expression
	vector<string> format;
	bool has_code = false;
	//! RAISE_AGAIN: the PlTry it is in
	idx_t guard = 0;
	//! RUN, OPEN, ADD_ROWS
	unique_ptr<SQLStatement> statement;
	//! .. or this in its place. EXECUTE
	optional<PlDynamicStep> dynamic;
	//! RUN: the variables that take the only row. Without them the rows are dropped. OPEN, FETCH: those of the loop
	vector<idx_t> targets;
	//! OPEN: a variable for each column, or one for the whole row
	bool by_column = false;
	//! ASSIGN, RUN, OPEN, FETCH: the variable is a RECORD, it gets the type of the row
	bool is_record = false;
	//! OPEN: it reads nothing but numbers, so no write of the body can disturb it
	bool is_counter = false;
	//! OPEN: MATERIALIZE
	bool materialize = false;
	//! FETCH, CLOSE: the place of the OPEN
	idx_t open = 0;
	//! RUN: whether it sets FOUND and ROW_COUNT, as a statement does and a query inside an expression does not
	bool sets_state = false;
	//! ADD_ROW, ADD_ROWS, CLEAR_TABLE: the table variable. Without it the rows are the result
	optional_idx table;
	//! ADD_ROWS: in place of the rows that are there
	bool replaces = false;
	//! ADD_ROWS: for each column of the table that of the query, or none. Empty: one by one
	vector<optional_idx> columns;
	//! The table variables that the statement reads
	vector<idx_t> tables;
	//! Table variables that the statement names: a table of the database with the same bare name is an error
	vector<idx_t> named_tables;
	//! CALL. What the arguments are is known when the procedure is found
	QualifiedName procedure;
	bool takes_code = false;
	bool returns_rows = false;
	vector<FunctionArgument> arguments;
	//! *_TRANSACTION: which one
	idx_t transaction = 0;
	//! WHOLE_TRANSACTION: how often it is run again
	idx_t retries = 0;
	//! *_TRANSACTION: USING. Outside of an AT, what BEGIN took stands in the order of its USING
	vector<PlCrossing> kept;
	vector<PlCrossing> inputs;
	//! AT_TRANSACTION, WHOLE_TRANSACTION: INTO
	vector<PlCrossing> outputs;
	//! .. its statements, with variables of their own
	shared_ptr<PlProgram> inner;
	//! FOREIGN
	optional_ptr<const PhysicalPlStep> foreign;
	//! .. the first step of each leaf
	vector<idx_t> leaves;
};

//! t TRANSACTION of a DECLARE
struct PlTransactionVariable {
	Identifier name;
	//! The only one it writes to, may be empty
	Identifier database;
	//! The steps of its block from there on. The last one is END_TRANSACTION
	idx_t first;
	idx_t last;
};

struct PlCatch {
	//! SQLSTATE codes, or PL_OTHERS
	vector<string> conditions;
	idx_t target;
};

//! A block with an EXCEPTION
struct PlTry {
	//! The steps that it guards, without the last one
	idx_t first;
	idx_t last;
	vector<PlCatch> handlers;
	//! SQLSTATE and SQLERRM
	idx_t state_slot;
	idx_t message_slot;
};

//! The plan of a block laid out flat: nested nodes became jumps, names became slots of the frame.
//! It is not changed by a run
struct PlProgram {
	//! To show the line of an error
	string body;
	//! Of a procedure: which one it is, for its SHARED tables
	string identity;
	//! UNKNOWN for a variable of a FOR and for a record
	vector<LogicalType> slots;
	vector<PlStep> steps;
	idx_t found_slot = 0;
	idx_t row_count_slot = 0;
	//! A function only reads
	bool is_function = false;
	//! Each call runs alone: it has an EXECUTE, or a step of another extension that takes one row
	bool is_row_by_row = false;
	//! NO_PARALLEL: no step runs at the same time as another one
	bool no_parallel = false;
	//! Where the value of a function or the return code of a procedure is at the end
	idx_t result_slot = 0;
	//! RETURNS TABLE: the types of the columns
	vector<LogicalType> columns;
	//! The table variables
	vector<PlTable> tables;
	//! An inner one comes after the one around it
	vector<PlTry> tries;
	vector<PlTransactionVariable> transactions;
	//! Of the function or procedure, empty for a block
	Identifier name;
	//! What the expressions write to, as nextval does
	StatementProperties properties;
	//! Holds the steps of other extensions. That of a DO is held by DuckDB
	shared_ptr<PhysicalPlan> nodes;
};

//! Marks the names, if nobody did, makes the plan and binds the types. The parameters take the first slots of the
//! frame. No optimizer sees it: to check a body. What runs comes from CompilePlBody
unique_ptr<PlProgram> CompilePlBlock(ClientContext &context, unique_ptr<PlBlock> block, const string &body,
                                     const PlSignature &signature = PlSignature());

//! The second half of it: binds the types and takes the statements out of the plan
unique_ptr<PlProgram> CompilePlPlan(ClientContext &context, PlPlanNode &plan, const string &body,
                                    const PlSignature &signature = PlSignature());

//! Throws for a parameter of type ANY whose argument was a bare NULL: any value put into it would be lost
void CheckHasType(const Identifier &variable, const LogicalType &type);

//! Binds an expression over the variables. The types are those of the slots, the properties say what it writes to
unique_ptr<Expression> BindPlExpression(ClientContext &context, unique_ptr<ParsedExpression> expression,
                                        const LogicalType &type, const vector<PlVisibleVariable> &visible,
                                        const vector<LogicalType> &slots, StatementProperties &properties);

} // namespace plducksql
