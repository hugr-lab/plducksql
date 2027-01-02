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

//! What GetExtensionName gives for the nodes below
constexpr const char *PL_EXTENSION_NAME = "plducksql";

//! A node of a body in DuckDB's logical plan. No row and no column comes out of it: it has one only because DuckDB
//! expects it
class LogicalPl : public LogicalExtensionOperator {
public:
	explicit LogicalPl(TableIndex index) : index(index) {
	}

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
	LogicalPlNode(TableIndex index, unique_ptr<PlPlanNode> node) : LogicalPl(index), node(std::move(node)) {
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
	LogicalPlRoot(TableIndex index, string body) : LogicalPl(index), body(std::move(body)) {
	}

	//! The text that the places of the nodes are in
	string body;

public:
	string GetName() const override;
	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) override;
};

//! What DuckDB's binder gets for a DO. The nodes take the place of this table function after the binding
ParserExtensionPlanResult PlanPlBlock(ClientContext &context, unique_ptr<PlBlock> block, const string &body);

void RegisterPlOperators(ExtensionLoader &loader);

} // namespace plducksql
