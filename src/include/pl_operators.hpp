#pragma once

#include "pl_plan.hpp"
#include "pl_program.hpp"

#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"

namespace duckdb {
class Binder;
class ExtensionLoader;
} // namespace duckdb

namespace plducksql {

//! Of a connection. Without it no optimizer sees the steps of a body
constexpr const char *PL_OPTIMIZER_SETTING = "plducksql_optimizer";

//! What GetExtensionName gives for the nodes below. The number is the version of this header: it grows with each change
//! of it. A rewriter that was built with another one does not find its nodes and so leaves the plan alone
constexpr const char *PL_EXTENSION_NAME = "plducksql/1";

enum class PlNodeKind : uint8_t {
	//! The DO
	ROOT,
	//! A step of the body
	STEP,
	//! A step that another extension has put in
	FOREIGN
};

//! A node of a body in DuckDB's logical plan. No row and no column comes out of it: it has one only because DuckDB
//! expects it
class LogicalPl : public LogicalExtensionOperator {
public:
	LogicalPl(PlNodeKind kind, TableIndex index) : kind(kind), index(index) {
	}

	const PlNodeKind kind;
	//! The name that nothing else in the plan has
	TableIndex index;
	//! Somebody will look at the plan: the physical node needs its text, which costs too much to make for each run
	bool is_shown = false;

public:
	string GetExtensionName() const override;
	vector<ColumnBinding> GetColumnBindings() override;

protected:
	void ResolveTypes() override;
};

//! One step. Its children are operators, in the order of PlPlanNode::children, and the node itself has none
class LogicalPlNode : public LogicalPl {
public:
	LogicalPlNode(TableIndex index, unique_ptr<PlPlanNode> node)
	    : LogicalPl(PlNodeKind::STEP, index), node(std::move(node)) {
	}

	unique_ptr<PlPlanNode> node;

public:
	string GetName() const override;
	InsertionOrderPreservingMap<string> ParamsToString() const override;
	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) override;
};

//! The DO. Its only child is the outer block
class LogicalPlRoot : public LogicalPl {
public:
	LogicalPlRoot(TableIndex index, string body) : LogicalPl(PlNodeKind::ROOT, index), body(std::move(body)) {
	}

	//! The text that the places of the nodes are in
	string body;

public:
	string GetName() const override;
	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) override;
};

//! The operator as a node of a body, nothing if it is none
optional_ptr<LogicalPl> GetPl(LogicalOperator &op);
optional_ptr<const LogicalPl> GetPl(const LogicalOperator &op);
//! The DO of a plan, also below an EXPLAIN. Nothing for any other statement: where an optimizer begins
optional_ptr<LogicalPlRoot> FindPlRoot(LogicalOperator &plan);

//===--------------------------------------------------------------------===//
// What a node says of itself
//===--------------------------------------------------------------------===//
struct PlUsedName {
	Identifier name;
	//! UNKNOWN for a RECORD and for the variable of a FOR: the query gives it
	LogicalType type;
};

//! Of a node with all that is below it. Any step may also fail
struct PlNodeEffects {
	//! False: it may do more than is said here, and has to stay in its place. So it is for EXECUTE, CALL, a named
	//! transaction, DDL, a volatile function, and a function whose body nobody looks into
	bool is_known = true;
	//! It may go on elsewhere than at the next step: EXIT, CONTINUE, RETURN, RAISE
	bool may_leave = false;
	//! The variables and table variables from outside of the node. Each query sets FOUND and ROW_COUNT
	vector<PlUsedName> reads;
	vector<PlUsedName> sets;
	//! As they are written, so main.t and t may be the same: compare the last part. A view stands with its tables, and
	//! a name of a WITH is here too
	vector<QualifiedName> tables;
	vector<QualifiedName> changed_tables;
};

//! Goes by the names in the node, looked up in the catalog. Throws when the node is not below the root
PlNodeEffects GetPlEffects(ClientContext &context, const LogicalPlRoot &root, const LogicalOperator &node);

//===--------------------------------------------------------------------===//
// A step of another extension
//===--------------------------------------------------------------------===//
//! The block around a step of another extension while it runs, on the thread that runs the block. An error of a leaf is
//! thrown and has to be let through: a handler of the block may be there for it
class PlFrame {
public:
	virtual ~PlFrame() = default;

	//! That of the block: the step may look at it, and runs queries only through its leaves
	virtual ClientContext &GetContext() = 0;
	//! Of the variables that are visible at the step, FOUND and ROW_COUNT too
	virtual LogicalType GetType(const Identifier &variable) = 0;
	virtual Value Get(const Identifier &variable) = 0;
	//! Casts the value to the type of the variable
	virtual void Set(const Identifier &variable, const Value &value) = 0;

	//! The leaves are the children of the step: assignments and queries
	virtual idx_t LeafCount() const = 0;
	//! Runs one as if it stood in the place of the step
	virtual void Run(idx_t leaf) = 0;
	//! Runs them with the same outcome as one after the other: what each sets, FOUND and ROW_COUNT, and the error of
	//! the first that fails. Queries that are sure to only read, and to read nothing that one before them sets, run at
	//! the same time, as many as plducksql_parallel_steps allows
	virtual void RunTogether(const vector<idx_t> &leaves) = 0;
};

//! Base of the physical operators of a body
class PhysicalPl : public PhysicalOperator {
public:
	PhysicalPl(PhysicalPlan &plan, PlNodeKind kind);

	const PlNodeKind kind;
};

//! The physical operator of a step of another extension
class PhysicalPlStep : public PhysicalPl {
public:
	explicit PhysicalPlStep(PhysicalPlan &plan) : PhysicalPl(plan, PlNodeKind::FOREIGN) {
	}

	//! That of the logical operator
	QueryLocation location;

	//! Control has reached the step. It goes on with the next one after this
	virtual void Run(PlFrame &frame) const = 0;
};

//! .. and the logical one. Its children are leaves for the frame
class LogicalPlStep : public LogicalPl {
public:
	explicit LogicalPlStep(TableIndex index) : LogicalPl(PlNodeKind::FOREIGN, index) {
	}

	//! The place in the text of the body that an error of the step itself shows, as PlPlanNode has one
	QueryLocation location;

public:
	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) final;

protected:
	//! planner.Make<..>(..), without the children
	virtual PhysicalPlStep &MakeStep(ClientContext &context, PhysicalPlanGenerator &planner) = 0;
};

//! What DuckDB's binder gets for a DO. The nodes take the place of this table function after the binding
ParserExtensionPlanResult PlanPlBlock(ClientContext &context, unique_ptr<PlBlock> block, const string &body);

void RegisterPlOperators(ExtensionLoader &loader);

} // namespace plducksql
