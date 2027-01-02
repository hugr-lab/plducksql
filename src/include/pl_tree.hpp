#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/query_location.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/sql_statement.hpp"

//! Everything of the language. Only the class of the extension is in duckdb, where its loader looks for it
namespace plducksql {

using namespace duckdb; // NOLINT: the language is written in DuckDB's terms

class PlNode;
struct PlHandler;
struct PlDynamicSql;
class PlPlatform;

//! Walks a tree in the order of its text. An override of VisitNode calls the base to go on to the children.
//! What a callback gets may be replaced: the compiler reads nothing but the tree
class PlVisitor {
public:
	virtual ~PlVisitor() = default;

	virtual void VisitNode(PlNode &node);
	//! Of a block, after its statements
	virtual void VisitHandler(PlHandler &handler);
	virtual void VisitStatement(unique_ptr<SQLStatement> &statement) {
	}
	//! The expression may hold queries of its own, as in (SELECT ..) + 1
	virtual void VisitExpression(unique_ptr<ParsedExpression> &expression) {
	}
	virtual void VisitType(LogicalType &type) {
	}
	//! The SQL of it is not known yet. Goes on to the expressions that make the text and the values
	virtual void VisitDynamicSql(PlDynamicSql &dynamic);
};

enum class PlNodeType : uint8_t { BLOCK, ASSIGN, SQL, IF, LOOP, EXIT, RAISE, CALL, RETURN_ROWS, TRANSACTION, EXECUTE };

//! A statement of a body. The leaves are DuckDB's own statements, expressions and types
class PlNode {
public:
	PlNode(PlNodeType type, QueryLocation location) : type(type), location(location) {
	}
	virtual ~PlNode() = default;

	PlNodeType type;
	//! The place in the text of the body
	QueryLocation location;

public:
	virtual unique_ptr<PlNode> Copy() const = 0;
	virtual void VisitChildren(PlVisitor &visitor) = 0;

	template <class TARGET>
	TARGET &Cast() {
		D_ASSERT(type == TARGET::TYPE);
		return reinterpret_cast<TARGET &>(*this);
	}
	template <class TARGET>
	const TARGET &Cast() const {
		D_ASSERT(type == TARGET::TYPE);
		return reinterpret_cast<const TARGET &>(*this);
	}
};

using pl_statements_t = vector<unique_ptr<PlNode>>;

struct PlVariable {
	//! The type of a RECORD: a row whose columns come with each assignment. A walk does not visit it
	static constexpr const LogicalTypeId RECORD = LogicalTypeId::UNKNOWN;

	bool IsRecord() const {
		return type.id() == RECORD;
	}
	//! t TABLE (..): the type is a STRUCT of the columns, there is no value
	bool is_table = false;
	//! SHARED: one table for the outermost call of a procedure and all its own calls below
	bool is_shared = false;
	//! IN MEMORY: a table that is never written to disk
	bool in_memory = false;
	//! t TRANSACTION [ON database]: neither a type nor a value
	bool is_transaction = false;
	//! The only one it may write to, may be empty
	Identifier database;

	Identifier name;
	QueryLocation location;
	LogicalType type;
	//! Not set: the variable starts as NULL
	unique_ptr<ParsedExpression> value;
};

//! WHEN division_by_zero OR SQLSTATE '22P02' THEN ..
struct PlHandler {
	QueryLocation location;
	//! SQLSTATE codes, or PL_OTHERS
	vector<string> conditions;
	pl_statements_t statements;
};

//! EXECUTE text [USING d, day => d, OUT n]: as a statement of its own, or in the place of a query
struct PlDynamicSql {
	//! $1, $2 and so on in the text
	struct Input {
		//! Its other name in the text, may be empty
		Identifier name;
		unique_ptr<ParsedExpression> value;
	};

	QueryLocation location;
	unique_ptr<ParsedExpression> text;
	vector<Input> inputs;
	//! OUT: the variables that take those of the same name in the text
	vector<Identifier> outputs;
	//! Checks the text when it is known. Set by CheckPlBlock, without one nobody does
	shared_ptr<PlPlatform> platform;

public:
	unique_ptr<PlDynamicSql> Copy() const;
	string ToString() const;
};

//! [<<label>>] [DECLARE ..] BEGIN .. [EXCEPTION ..] END
class PlBlock : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::BLOCK;

	explicit PlBlock(QueryLocation location) : PlNode(TYPE, location) {
	}

	//! Empty without a label
	Identifier label;
	vector<PlVariable> variables;
	pl_statements_t statements;
	//! For the errors of the statements, the first that fits runs
	vector<PlHandler> handlers;
	//! Of a whole body: MarkPlNames has been here
	bool is_marked = false;

public:
	unique_ptr<PlNode> Copy() const override;
	unique_ptr<PlBlock> CopyBlock() const;
	void VisitChildren(PlVisitor &visitor) override;
};

//! x := expression, x := query, (a, b) := query. A table variable takes all rows of a query
class PlAssign : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::ASSIGN;

	explicit PlAssign(QueryLocation location) : PlNode(TYPE, location) {
	}

	vector<Identifier> targets;
	//! One of the three is set
	unique_ptr<ParsedExpression> expression;
	unique_ptr<SQLStatement> query;
	unique_ptr<PlDynamicSql> dynamic;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

//! A query, DML or DDL. INSERT INTO a table variable is one of them
class PlSql : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::SQL;

	explicit PlSql(QueryLocation location) : PlNode(TYPE, location) {
	}

	unique_ptr<SQLStatement> statement;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

struct PlBranch {
	//! Not set for ELSE
	unique_ptr<ParsedExpression> condition;
	pl_statements_t statements;
};

//! IF .. ELSIF .. ELSE .. END IF
class PlIf : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::IF;

	explicit PlIf(QueryLocation location) : PlNode(TYPE, location) {
	}

	vector<PlBranch> branches;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

//! LOOP, WHILE (a condition) and FOR (a query)
class PlLoop : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::LOOP;

	explicit PlLoop(QueryLocation location) : PlNode(TYPE, location) {
	}

	//! Empty without a label
	Identifier label;
	unique_ptr<ParsedExpression> condition;
	unique_ptr<SQLStatement> query;
	//! In the place of the query
	unique_ptr<PlDynamicSql> dynamic;
	//! The variables of a FOR: its own, or a RECORD that is declared around it
	vector<Identifier> targets;
	//! FOR (a, b): a variable per column. FOR x: the value of a single column, or a record
	bool by_column = false;
	//! FOR x IN MATERIALIZE: all rows are read before the first turn
	bool materialize = false;
	pl_statements_t statements;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

enum class PlExitKind : uint8_t { EXIT, CONTINUE, RETURN };

//! EXIT, CONTINUE, RETURN
class PlExit : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::EXIT;

	PlExit(QueryLocation location, PlExitKind kind) : PlNode(TYPE, location), kind(kind) {
	}

	PlExitKind kind;
	//! Empty: the innermost loop
	Identifier label;
	//! WHEN, may be not set
	unique_ptr<ParsedExpression> condition;
	//! RETURN in a function: the result; in a procedure: its return code, may be not set
	unique_ptr<ParsedExpression> value;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

//! RAISE EXCEPTION 'format %', value, .. [USING ERRCODE = code], and RAISE in a handler
class PlRaise : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::RAISE;

	explicit PlRaise(QueryLocation location) : PlNode(TYPE, location) {
	}

	string format;
	vector<unique_ptr<ParsedExpression>> values;
	//! A SQLSTATE or the name of one, may be not set
	unique_ptr<ParsedExpression> code;
	//! The error of the handler again, nothing else is set
	bool is_again = false;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

//! RETURN NEXT a, b and RETURN QUERY query: rows of the result. The body goes on after it
class PlReturnRows : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::RETURN_ROWS;

	explicit PlReturnRows(QueryLocation location) : PlNode(TYPE, location) {
	}

	//! One row, a value for each column
	vector<unique_ptr<ParsedExpression>> values;
	//! Or one of these
	unique_ptr<SQLStatement> query;
	unique_ptr<PlDynamicSql> dynamic;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

//! CALL p(a, n => x), code := CALL p(..), RETURN QUERY CALL p(..): a procedure of the language, looked up when it is
//! reached
class PlCall : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::CALL;

	explicit PlCall(QueryLocation location) : PlNode(TYPE, location) {
	}

	QualifiedName name;
	//! The variable that takes the return code, may be empty
	Identifier target;
	//! Its rows become rows of the result
	bool returns_rows = false;
	//! In the place of an OUT or INOUT parameter stands the name of a variable
	vector<FunctionArgument> arguments;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

//! EXECUTE as a statement: its text may hold several
class PlExecute : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::EXECUTE;

	explicit PlExecute(QueryLocation location) : PlNode(TYPE, location) {
	}

	unique_ptr<PlDynamicSql> dynamic;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

enum class PlTransactionKind : uint8_t {
	BEGIN,
	AT,
	COMMIT,
	ROLLBACK,
	//! TRANSACTION t .. END TRANSACTION: all of it. Its EXCEPTION is that of a block around it
	WHOLE
};

//! BEGIN t, AT t .., COMMIT t and ROLLBACK t. The statements of AT run in the transaction t and not in that of the
//! caller
class PlTransaction : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::TRANSACTION;

	PlTransaction(QueryLocation location, PlTransactionKind kind) : PlNode(TYPE, location), kind(kind) {
	}

	PlTransactionKind kind;
	//! The variable
	Identifier name;
	//! BEGIN, AT, WHOLE: USING, the variables that are visible inside
	vector<Identifier> inputs;
	//! AT, WHOLE: INTO, the variables that are set when it has succeeded
	vector<Identifier> outputs;
	//! WHOLE: how often it is run again after a conflict
	idx_t retries = 0;
	pl_statements_t statements;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

//! The text of a RAISE around its values: % stands for a value, %% for a percent sign
vector<string> SplitRaiseFormat(const string &format);

//! VARIADIC: the last one, a list of all further arguments
enum class PlParameterMode : uint8_t { IN, OUT, INOUT, VARIADIC };

struct PlParameter {
	Identifier name;
	LogicalType type;
	PlParameterMode mode = PlParameterMode::IN;

public:
	bool GivesResult() const {
		return mode == PlParameterMode::OUT || mode == PlParameterMode::INOUT;
	}
	//! ANY or ANY[]: the call gives the type
	bool IsAny() const;
	//! What an argument is cast to. INVALID: it stays as it is
	LogicalType GetTargetType() const;
	//! With the type that this argument gives it
	void SetArgumentType(const LogicalType &argument);
};

//! What surrounds the body of a function or procedure
struct PlSignature {
	//! A label for the parameters
	Identifier name;
	vector<PlParameter> parameters;
	//! Of a function with one value
	optional<LogicalType> returns;
	//! RETURNS TABLE of a function or a procedure: a STRUCT of the columns
	optional<LogicalType> returns_rows;
	bool is_procedure = false;
	//! The text of an EXECUTE: nothing leaves it but its OUT parameters, and the others are not set
	bool is_text = false;
	//! .. in a function
	bool only_reads = false;
	//! Nothing in the body runs at the same time as something else in it
	bool no_parallel = false;

public:
	bool HasAny() const;
};

//! What can be said of a body before it runs: names of variables, labels, EXIT outside a loop
void CheckPlTree(PlBlock &block, const PlSignature &signature = PlSignature());

} // namespace plducksql
