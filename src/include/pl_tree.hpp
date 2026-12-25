#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/query_location.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/sql_statement.hpp"

//! Everything of the language. Only the class of the extension is in duckdb, where its loader looks for it
namespace plducksql {

using namespace duckdb; // NOLINT: the language is written in DuckDB's terms

class PlNode;

//! Walks a tree in the order of its text. An override of VisitNode calls the base to go on to the children.
//! What a callback gets may be replaced: the compiler reads nothing but the tree
class PlVisitor {
public:
	virtual ~PlVisitor() = default;

	virtual void VisitNode(PlNode &node);
	virtual void VisitStatement(unique_ptr<SQLStatement> &statement) {
	}
	//! The expression may hold queries of its own, as in (SELECT ..) + 1
	virtual void VisitExpression(unique_ptr<ParsedExpression> &expression) {
	}
	virtual void VisitType(LogicalType &type) {
	}
};

enum class PlNodeType : uint8_t { BLOCK, ASSIGN, SQL, IF, LOOP, EXIT, RAISE };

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

	Identifier name;
	QueryLocation location;
	LogicalType type;
	//! Not set: the variable starts as NULL
	unique_ptr<ParsedExpression> value;
};

//! [<<label>>] [DECLARE ..] BEGIN .. END
class PlBlock : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::BLOCK;

	explicit PlBlock(QueryLocation location) : PlNode(TYPE, location) {
	}

	//! Empty without a label
	Identifier label;
	vector<PlVariable> variables;
	pl_statements_t statements;

public:
	unique_ptr<PlNode> Copy() const override;
	unique_ptr<PlBlock> CopyBlock() const;
	void VisitChildren(PlVisitor &visitor) override;
};

//! x := expression, x := query, (a, b) := query
class PlAssign : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::ASSIGN;

	explicit PlAssign(QueryLocation location) : PlNode(TYPE, location) {
	}

	vector<Identifier> targets;
	//! One of the two is set
	unique_ptr<ParsedExpression> expression;
	unique_ptr<SQLStatement> query;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

//! A query, DML or DDL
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
	//! RETURN in a function: the result
	unique_ptr<ParsedExpression> value;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

//! RAISE EXCEPTION 'format %', value, ..
class PlRaise : public PlNode {
public:
	static constexpr const PlNodeType TYPE = PlNodeType::RAISE;

	explicit PlRaise(QueryLocation location) : PlNode(TYPE, location) {
	}

	string format;
	vector<unique_ptr<ParsedExpression>> values;

public:
	unique_ptr<PlNode> Copy() const override;
	void VisitChildren(PlVisitor &visitor) override;
};

//! The text of a RAISE around its values: % stands for a value, %% for a percent sign
vector<string> SplitRaiseFormat(const string &format);

struct PlParameter {
	Identifier name;
	LogicalType type;
};

//! What surrounds the body of a function
struct PlSignature {
	//! Of the function: a label for its parameters
	Identifier name;
	vector<PlParameter> parameters;
	//! Not set: a block, it gives no value
	optional<LogicalType> returns;
};

//! What can be said of a body before it runs: names of variables, labels, EXIT outside a loop
void CheckPlTree(PlBlock &block, const PlSignature &signature = PlSignature());

} // namespace plducksql
