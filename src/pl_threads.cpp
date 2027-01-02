#include "pl_threads.hpp"

#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"

namespace plducksql {

namespace {

//! In the context of a body that has a limit
struct ThreadLimit : public ClientContextState {
	explicit ThreadLimit(idx_t count) : count(count) {
	}
	const idx_t count;
};

struct LimitState : public GlobalOperatorState {
	explicit LimitState(idx_t count) : count(count) {
	}
	idx_t MaxThreads(idx_t source_max_threads) override {
		return MinValue(count, source_max_threads);
	}
	const idx_t count;
};

//! Passes the rows on. DuckDB has no limit for a query, but it asks each operator of a pipeline for one
class PhysicalThreads : public PhysicalOperator {
public:
	PhysicalThreads(PhysicalPlan &plan, vector<LogicalType> types, idx_t estimated_cardinality, idx_t count)
	    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality),
	      count(count) {
	}

	const idx_t count;

public:
	string GetName() const override {
		return "PL_THREADS";
	}
	bool ParallelOperator() const override {
		return true;
	}
	OrderPreservationType OperatorOrder() const override {
		return OrderPreservationType::INSERTION_ORDER;
	}
	unique_ptr<GlobalOperatorState> GetGlobalOperatorState(ClientContext &) const override {
		return make_uniq<LimitState>(count);
	}
	OperatorResultType Execute(ExecutionContext &, DataChunk &input, DataChunk &chunk, GlobalOperatorState &,
	                           OperatorState &) const override {
		chunk.Reference(input);
		return OperatorResultType::NEED_MORE_INPUT;
	}
};

class LogicalThreads : public LogicalExtensionOperator {
public:
	explicit LogicalThreads(idx_t count) : count(count) {
	}

	const idx_t count;

public:
	string GetName() const override {
		return "PL_THREADS";
	}
	string GetExtensionName() const override {
		return "plducksql_threads";
	}
	vector<ColumnBinding> GetColumnBindings() override {
		return children[0]->GetColumnBindings();
	}
	PhysicalOperator &CreatePlan(ClientContext &, PhysicalPlanGenerator &planner) override {
		auto &child = planner.CreatePlan(*children[0]);
		auto &result = planner.Make<PhysicalThreads>(child.types, child.estimated_cardinality, count);
		result.children.push_back(child);
		return result;
	}

protected:
	void ResolveTypes() override {
		types = children[0]->types;
	}
};

//! Above all that a pipeline starts from: each one gets its threads by what it reads
void AddLimits(unique_ptr<LogicalOperator> &op, idx_t count) {
	for (auto &child : op->children) {
		AddLimits(child, count);
	}
	switch (op->type) {
	case LogicalOperatorType::LOGICAL_GET:
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
	case LogicalOperatorType::LOGICAL_DISTINCT:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_WINDOW:
		break;
	default:
		return;
	}
	auto limit = make_uniq<LogicalThreads>(count);
	limit->SetEstimatedCardinality(op->estimated_cardinality);
	limit->children.push_back(std::move(op));
	limit->ResolveOperatorTypes();
	op = std::move(limit);
}

void OptimizeBody(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	auto limit = input.context.registered_state->Get<ThreadLimit>(PL_THREADS_SETTING);
	if (limit) {
		AddLimits(plan, limit->count);
	}
}

} // namespace

static idx_t GetLimit(ClientContext &context) {
	Value count;
	auto is_set = context.TryGetCurrentSetting(Identifier(PL_THREADS_SETTING), count) && !count.IsNull();
	return is_set ? UBigIntValue::Get(count) : 0;
}

bool HasPlThreadLimit(ClientContext &context) {
	return GetLimit(context) > 0;
}

void LimitPlThreads(ClientContext &caller, ClientContext &context) {
	auto count = GetLimit(caller);
	if (count > 0) {
		context.registered_state->Insert(PL_THREADS_SETTING, make_shared_ptr<ThreadLimit>(count));
	}
}

bool IsPlThreads(const OptimizerExtension &extension) {
	return extension.optimize_function == OptimizeBody;
}

void RegisterPlThreads(ExtensionLoader &loader) {
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	OptimizerExtension extension;
	extension.optimize_function = OptimizeBody;
	OptimizerExtension::Register(config, std::move(extension));
	config.AddExtensionOption(Identifier(PL_THREADS_SETTING),
	                          "How many threads one query of a plducksql body may take, 0: no limit",
	                          LogicalType::UBIGINT, Value::UBIGINT(0));
	config.AddExtensionOption(Identifier(PL_PARALLEL_SETTING),
	                          "How many steps of a plducksql body may run at the same time, where an optimizer marked "
	                          "them",
	                          LogicalType::UBIGINT, Value::UBIGINT(1));
}

} // namespace plducksql
