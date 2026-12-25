#include "pl_plan_function.hpp"

#include "pl_grammar.hpp"
#include "pl_plan.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace plducksql {

namespace {

struct PlanRow {
	int32_t depth;
	string node;
	string text;
};

struct PlanBindData : public TableFunctionData {
	vector<PlanRow> rows;
};

struct PlanState : public GlobalTableFunctionState {
	idx_t offset = 0;
};

void AddRows(const PlPlanNode &node, int32_t depth, vector<PlanRow> &rows) {
	rows.push_back({depth, node.TypeName(), node.ToString()});
	for (auto &child : node.children) {
		AddRows(*child, depth + 1, rows);
	}
}

unique_ptr<FunctionData> PlanBind(ClientContext &context, TableFunctionBindInput &input,
                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	if (input.inputs[0].IsNull()) {
		throw BinderException("plducksql_plan: the body cannot be NULL");
	}
	names = {Identifier("depth"), Identifier("node"), Identifier("text")};
	return_types = {LogicalType::INTEGER, LogicalType::VARCHAR, LogicalType::VARCHAR};
	auto block = ParsePlBlock(context, StringValue::Get(input.inputs[0]));
	auto plan = BuildPlPlan(std::move(block));
	auto result = make_uniq<PlanBindData>();
	AddRows(*plan, 0, result->rows);
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> PlanInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<PlanState>();
}

void PlanFunction(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &rows = input.bind_data->Cast<PlanBindData>().rows;
	auto &state = input.global_state->Cast<PlanState>();
	for (idx_t count = 0; count < STANDARD_VECTOR_SIZE && state.offset < rows.size(); count++) {
		auto &row = rows[state.offset++];
		output.data[0].Append(Value::INTEGER(row.depth));
		output.data[1].Append(Value(row.node));
		output.data[2].Append(Value(row.text));
	}
}

} // namespace

void RegisterPlPlanFunction(ExtensionLoader &loader) {
	loader.RegisterFunction(TableFunction("plducksql_plan", {LogicalType::VARCHAR}, PlanFunction, PlanBind, PlanInit));
}

} // namespace plducksql
