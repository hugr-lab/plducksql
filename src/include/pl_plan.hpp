#pragma once

#include "pl_tree.hpp"

namespace plducksql {

enum class PlPlanType : uint8_t {
	BLOCK,
	ASSIGN,
	RUN,
	IF,
	LOOP,
	EXIT,
	RAISE,
	CALL,
	ROWS,
	TABLE,
	TRY,
	//! The DECLARE of one
	TRANSACTION,
	BEGIN,
	AT,
	COMMIT,
	ROLLBACK,
	WHOLE_TRANSACTION,
	//! A RUN whose text is made at run time
	EXECUTE,
	//! A step of another extension. Its children are the leaves that it runs
	FOREIGN
};

class PhysicalPlStep;

//! A step of the procedure plan: control flow is ours, a RUN holds a query for DuckDB to plan
struct PlPlanNode {
	PlPlanNode(PlPlanType type, QueryLocation location) : type(type), location(location) {
	}

	PlPlanType type;
	//! The place in the text of the body
	QueryLocation location;
	//! BLOCK, LOOP: their own label; EXIT: where to
	Identifier label;
	PlExitKind exit_kind = PlExitKind::EXIT;
	//! ASSIGN, LOOP over a query: the variables; CALL: that of the return code, or none; AT,
	//! WHOLE_TRANSACTION: INTO
	vector<Identifier> targets;
	bool by_column = false;
	bool materialize = false;
	//! TRANSACTION, BEGIN, AT, COMMIT, ROLLBACK, WHOLE_TRANSACTION
	Identifier transaction;
	//! TRANSACTION: ON, may be empty
	Identifier database;
	//! BEGIN, AT, WHOLE_TRANSACTION: USING
	vector<Identifier> inputs;
	idx_t retries = 0;
	//! TABLE
	bool is_shared = false;
	bool in_memory = false;
	//! ASSIGN of a declaration: the type of the variable, see PlVariable::RECORD. TABLE: a STRUCT of the columns
	optional<LogicalType> declared_type;
	//! BLOCK in an IF: the last branch, without a condition
	bool is_else = false;
	//! BLOCK in a TRY after the first: for which errors it is. SQLSTATE codes or PL_OTHERS
	vector<string> conditions;
	//! RAISE: the error of the handler once more
	bool is_again = false;
	//! ASSIGN: the value, without it the child RUN or EXECUTE gives it; BLOCK in an IF, LOOP, EXIT: the condition;
	//! RAISE: the code
	unique_ptr<ParsedExpression> expression;
	//! RAISE; the only value of a RETURN; ROWS: a row, without it the child RUN gives them
	string format;
	vector<unique_ptr<ParsedExpression>> values;
	//! RUN
	unique_ptr<SQLStatement> statement;
	//! EXECUTE
	unique_ptr<PlDynamicSql> dynamic;
	//! CALL
	QualifiedName procedure;
	vector<FunctionArgument> arguments;
	bool returns_rows = false;
	//! FOREIGN: in the physical plan, which lives longer
	optional_ptr<const PhysicalPlStep> foreign;
	//! TRY: a BLOCK of the statements, then one for each handler. IF: a BLOCK for each branch. LOOP over a query: its
	//! RUN or EXECUTE, then the body
	vector<unique_ptr<PlPlanNode>> children;

public:
	string TypeName() const;
	//! TABLE: the names and types
	const child_list_t<LogicalType> &GetColumns() const;
	//! What the node does, without its children
	string ToString() const;
};

//! Takes the leaves out of the tree
unique_ptr<PlPlanNode> BuildPlPlan(unique_ptr<PlBlock> block);

} // namespace plducksql
