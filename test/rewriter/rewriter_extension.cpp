// An extension of somebody else, in a binary of its own: it changes the plan of a body through pl_operators.hpp and
// DuckDB's OptimizerExtension. It has the sources of plducksql in it and never registers them
#include "pl_marks.hpp"
#include "pl_operators.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/binder.hpp"

#include <algorithm>

using namespace plducksql;

namespace {

//! What to do with a plan, several with a comma between them:
//! fold      FOR r IN query LOOP INSERT INTO t VALUES (..r..); END LOOP -> INSERT INTO t SELECT .. FROM query
//! together  neighbours that only read, and do not read what one before them sets, run at the same time
//! all       all neighbours that a step may run are given to RunTogether, which has to sort them out
//! double    an assignment runs as a leaf, then its variable gets twice the value
//! batch     the same for all rows of a function at once
//! rows      an assignment runs as a leaf, then its variable gets the number of rows that the step has
//! tell      fails with what the nodes of the outer block say of themselves
//! wrong     a step that uses a variable that is not there
constexpr const char *SETTING = "rewriter";

enum class StepKind : uint8_t { TOGETHER, TWICE, TWICE_BATCH, ROWS, WRONG };

class PhysicalStep : public PhysicalPlStep {
public:
	PhysicalStep(PhysicalPlan &plan, StepKind kind, Identifier variable)
	    : PhysicalPlStep(plan), step(kind), variable(std::move(variable)) {
	}

	const StepKind step;
	const Identifier variable;

	string GetName() const override {
		return "REWRITER_STEP";
	}
	bool CanBatch() const override {
		return step != StepKind::TWICE;
	}
	void Run(PlFrame &frame) const override {
		if (step == StepKind::WRONG) {
			frame.Get(Identifier("nobody"));
			return;
		}
		if (step == StepKind::TWICE) {
			frame.Run(0);
			auto value = frame.Get(variable);
			if (!value.IsNull() && frame.GetType(variable).IsNumeric()) {
				frame.Set(variable, Value::DOUBLE(value.GetValue<double>() * 2));
			}
			return;
		}
		if (step == StepKind::TWICE_BATCH) {
			frame.Run(0);
			auto values = frame.GetAll(variable);
			Vector doubled(LogicalType::BIGINT, frame.RowCount());
			for (idx_t i = 0; i < frame.RowCount(); i++) {
				auto value = values.GetValue(i);
				doubled.SetValue(i, value.IsNull() ? Value() : Value::BIGINT(value.GetValue<int64_t>() * 2));
			}
			FlatVector::SetSize(doubled, count_t(frame.RowCount()));
			frame.SetAll(variable, doubled);
			return;
		}
		if (step == StepKind::ROWS) {
			frame.Run(0);
			frame.Set(variable, Value::UBIGINT(frame.RowCount()));
			return;
		}
		vector<idx_t> leaves;
		for (idx_t i = 0; i < frame.LeafCount(); i++) {
			leaves.push_back(i);
		}
		frame.RunTogether(leaves);
	}
};

class LogicalStep : public LogicalPlStep {
public:
	LogicalStep(TableIndex index, StepKind kind, Identifier variable = Identifier())
	    : LogicalPlStep(index), step(kind), variable(std::move(variable)) {
	}

	const StepKind step;
	const Identifier variable;

	string GetName() const override {
		return "REWRITER_STEP";
	}

protected:
	PhysicalPlStep &MakeStep(ClientContext &, PhysicalPlanGenerator &planner) override {
		return planner.Make<PhysicalStep>(step, variable).Cast<PhysicalStep>();
	}
};

optional_ptr<PlPlanNode> GetNode(LogicalOperator &op) {
	auto pl = GetPl(op);
	if (!pl || pl->kind != PlNodeKind::STEP) {
		return nullptr;
	}
	return *pl->Cast<LogicalPlNode>().node;
}

bool IsLeaf(const PlPlanNode &node) {
	return (node.type == PlPlanType::ASSIGN || node.type == PlPlanType::RUN) && !node.declared_type;
}

bool Holds(const vector<PlUsedName> &names, const Identifier &name) {
	for (auto &other : names) {
		if (other.name == name) {
			return true;
		}
	}
	return false;
}

class Rewriter {
public:
	Rewriter(OptimizerExtensionInput &input, LogicalPlRoot &root, const string &what)
	    : context(input.context), binder(input.optimizer.binder), root(root), what(StringUtil::Split(what, ',')) {
	}

	void Run() {
		if (Does("tell")) {
			throw InvalidInputException(Tell());
		}
		Visit(*root.children[0]);
	}

private:
	bool Does(const string &name) const {
		return std::find(what.begin(), what.end(), name) != what.end();
	}

	void Visit(LogicalOperator &op) {
		for (auto &child : op.children) {
			if (Does("fold")) {
				Fold(child);
			}
			Visit(*child);
		}
		auto node = GetNode(op);
		if (!node || (node->type != PlPlanType::BLOCK && node->type != PlPlanType::LOOP)) {
			return;
		}
		if (Does("together") || Does("all")) {
			Group(op);
		} else if (Does("double") || Does("batch") || Does("rows") || Does("wrong")) {
			Wrap(op);
		}
	}

	void Group(LogicalOperator &block) {
		vector<PlUsedName> sets;
		// GetPlEffects looks for the nodes in the plan: it is changed after this loop
		vector<bool> places;
		unordered_set<idx_t> starts;
		auto is_loop_query = GetNode(block)->type == PlPlanType::LOOP && !GetNode(block)->targets.empty();
		for (idx_t i = 0; i < block.children.size(); i++) {
			auto node = GetNode(*block.children[i]);
			auto fits = node && IsLeaf(*node) && !(is_loop_query && i == 0);
			vector<PlUsedName> new_sets;
			if (fits && !Does("all")) {
				auto effects = GetPlEffects(context, root, *block.children[i]);
				fits = effects.is_known && !effects.may_leave && effects.changed_tables.empty() &&
				       (!node->children.empty() || !block.children[i]->children.empty());
				for (auto &read : effects.reads) {
					if (Holds(sets, read.name)) {
						sets.clear();
						starts.insert(i);
					}
				}
				new_sets = std::move(effects.sets);
			}
			places.push_back(fits);
			for (auto &set : new_sets) {
				sets.push_back(set);
			}
			if (!fits) {
				sets.clear();
			}
		}
		vector<unique_ptr<LogicalOperator>> result;
		optional_ptr<LogicalOperator> group;
		for (idx_t i = 0; i < block.children.size(); i++) {
			if (!places[i] || starts.count(i) > 0) {
				group = nullptr;
			}
			if (!places[i]) {
				result.push_back(std::move(block.children[i]));
				continue;
			}
			if (!group) {
				result.push_back(make_uniq<LogicalStep>(binder.GenerateTableIndex(), StepKind::TOGETHER));
				result.back()->ResolveOperatorTypes();
				group = *result.back();
			}
			group->children.push_back(std::move(block.children[i]));
		}
		block.children = std::move(result);
	}

	void Wrap(LogicalOperator &block) {
		for (auto &child : block.children) {
			auto node = GetNode(*child);
			if (!node || node->type != PlPlanType::ASSIGN || node->declared_type) {
				continue;
			}
			auto kind = Does("double")  ? StepKind::TWICE
			            : Does("batch") ? StepKind::TWICE_BATCH
			            : Does("rows")  ? StepKind::ROWS
			                            : StepKind::WRONG;
			auto step = make_uniq<LogicalStep>(binder.GenerateTableIndex(), kind, node->targets[0]);
			step->location = node->location;
			step->children.push_back(std::move(child));
			step->ResolveOperatorTypes();
			child = std::move(step);
		}
	}

	void Fold(unique_ptr<LogicalOperator> &op) {
		auto loop = GetNode(*op);
		if (!loop || loop->type != PlPlanType::LOOP || loop->targets.size() != 1 || loop->by_column ||
		    op->children.size() != 2) {
			return;
		}
		auto query = GetNode(*op->children[0]);
		auto insert = GetNode(*op->children[1]);
		if (!query || !insert || query->type != PlPlanType::RUN || insert->type != PlPlanType::RUN ||
		    insert->statement->type != StatementType::INSERT_STATEMENT) {
			return;
		}
		auto read = GetPlEffects(context, root, *op->children[0]);
		auto written = GetPlEffects(context, root, *op->children[1]);
		if (!read.is_known || !written.is_known || !written.tables.empty() || written.changed_tables.size() != 1) {
			return;
		}
		for (auto &table : read.tables) {
			if (table.Name() == written.changed_tables[0].Name()) {
				return;
			}
		}
		auto &values = insert->statement->Cast<InsertStatement>().node->select_statement;
		if (!values || values->node->type != QueryNodeType::SELECT_NODE) {
			return;
		}
		auto &select = values->node->Cast<SelectNode>();
		if (!select.from_table || select.from_table->type != TableReferenceType::EXPRESSION_LIST ||
		    select.from_table->Cast<ExpressionListRef>().values.size() != 1) {
			return;
		}
		// the variable of the loop is the only column of the query
		auto row = std::move(select.from_table->Cast<ExpressionListRef>().values[0]);
		const auto variable = MarkVariableName(loop->targets[0]);
		for (auto &value : row) {
			ParsedExpressionIterator::VisitExpressionMutable<ColumnRefExpression>(
			    *value, [&](ColumnRefExpression &column) {
				    if (column.ColumnNames().size() == 1 && column.ColumnNames()[0] == variable) {
					    column.ColumnNamesMutable() = {Identifier("rewriter_row"), Identifier("v")};
				    }
			    });
		}
		auto from = make_uniq<SubqueryRef>(unique_ptr_cast<SQLStatement, SelectStatement>(std::move(query->statement)),
		                                   Identifier("rewriter_row"));
		from->column_name_alias = {Identifier("v")};
		select.select_list = std::move(row);
		select.from_table = std::move(from);
		op = std::move(op->children[1]);
	}

	static string NamesOf(const vector<PlUsedName> &names) {
		return StringUtil::Join(names, names.size(), " ", [](const PlUsedName &used) {
			return used.name.GetIdentifierName() + ":" + used.type.ToString();
		});
	}
	static string NamesOf(const vector<QualifiedName> &names) {
		return StringUtil::Join(names, names.size(), " ", [](const QualifiedName &name) { return name.ToString(); });
	}

	string Tell() {
		string result;
		for (auto &child : root.children[0]->children) {
			auto effects = GetPlEffects(context, root, *child);
			result += "\n" + child->GetName() + " reads[" + NamesOf(effects.reads) + "] sets[" + NamesOf(effects.sets) +
			          "] tables[" + NamesOf(effects.tables) + "] changes[" + NamesOf(effects.changed_tables) + "]" +
			          (effects.may_leave ? " leaves" : "") + (effects.is_known ? "" : " unknown");
		}
		return result;
	}

	ClientContext &context;
	Binder &binder;
	LogicalPlRoot &root;
	const vector<string> what;
};

void Rewrite(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	auto root = FindPlRoot(*plan);
	Value what;
	if (root && input.context.TryGetCurrentSetting(Identifier(SETTING), what) && !what.IsNull()) {
		Rewriter(input, *root, StringValue::Get(what)).Run();
	}
}

} // namespace

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(plducksql_test_rewriter, loader) {
	auto &config = duckdb::DBConfig::GetConfig(loader.GetDatabaseInstance());
	duckdb::OptimizerExtension extension;
	extension.pre_optimize_function = Rewrite;
	duckdb::OptimizerExtension::Register(config, std::move(extension));
	config.AddExtensionOption(duckdb::Identifier(SETTING), "What the rewriter of the tests does",
	                          duckdb::LogicalType::VARCHAR, duckdb::Value(""));
}
}
