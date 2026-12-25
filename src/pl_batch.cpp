#include "pl_batch.hpp"

#include "pl_function.hpp"
#include "pl_storage.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/tableref/column_data_ref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/planner.hpp"

namespace plducksql {

namespace {

//! Expression::IsVolatile, but a call of our own function counts for what its author or its body says
bool IsVolatile(const Expression &expression) {
	if (expression.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		bool result = false;
		bool has_volatile_child = false;
		ExpressionIterator::EnumerateChildren(expression, [&](const Expression &child) {
			result = result || IsVolatile(child);
			has_volatile_child = has_volatile_child || child.IsVolatile();
		});
		return result || (expression.IsVolatile() && !has_volatile_child);
	}
	auto &call = expression.Cast<BoundFunctionExpression>();
	auto &name = call.Function().GetName();
	// DuckDB puts error() into each scalar subquery, for a second row. After an error the rows run one by one anyway
	auto is_repeatable = IsRepeatableCall(name) || name == Identifier("error");
	if (call.Function().GetStability() == FunctionStability::VOLATILE && !is_repeatable) {
		return true;
	}
	if (call.Function().HasBindLambdaCallback() && call.BindInfo()) {
		auto lambda = call.BindInfo()->Cast<LambdaFunctionData>().GetLambdaExpression();
		if (lambda && IsVolatile(*lambda)) {
			return true;
		}
	}
	bool result = false;
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](const Expression &child) { result = result || IsVolatile(child); });
	return result;
}

bool HasOneAnswer(LogicalOperator &plan) {
	if (plan.type == LogicalOperatorType::LOGICAL_SAMPLE) {
		return false;
	}
	if (plan.type == LogicalOperatorType::LOGICAL_GET &&
	    plan.Cast<LogicalGet>().function.GetName() == Identifier(PL_ROWS_VOLATILE)) {
		return false;
	}
	bool result = true;
	LogicalOperatorVisitor::EnumerateExpressions(
	    plan, [&](unique_ptr<Expression> *expression) { result = result && !IsVolatile(**expression); });
	for (auto &child : plan.children) {
		result = result && HasOneAnswer(*child);
	}
	return result;
}

bool ReadsRemote(ClientContext &context, const StatementProperties &properties) {
	auto &manager = DatabaseManager::Get(context);
	if (manager.GetRemoteCatalogCount() == 0) {
		return false;
	}
	for (auto &entry : properties.read_databases) {
		auto database = manager.GetDatabase(context, entry.first);
		if (!database || database->GetCatalog().Supports(RemoteCapability::IS_REMOTE)) {
			return true;
		}
	}
	return false;
}

} // namespace

PlQueryLook LookAtQuery(ClientContext &context, unique_ptr<SQLStatement> query,
                        const identifier_map_t<BoundParameterData> &parameters) {
	Planner planner(context);
	planner.parameter_data = parameters;
	planner.CreatePlan(std::move(query));
	PlQueryLook result;
	result.can_batch = planner.plan && planner.properties.bound_all_parameters && planner.properties.IsReadOnly() &&
	                   !ReadsRemote(context, planner.properties) && HasOneAnswer(*planner.plan);
	result.names = std::move(planner.names);
	result.types = std::move(planner.types);
	return result;
}

unique_ptr<SQLStatement> MakeBatchQuery(unique_ptr<SelectStatement> query, unique_ptr<ColumnDataCollection> batch,
                                        const vector<Identifier> &variables) {
	// SELECT batch.row, q.* FROM batch LEFT JOIN LATERAL (SELECT true AS hit, * FROM (<query>)) q ON true
	const Identifier row("0_row");
	const Identifier rows_of_query("0_plducksql_query");
	auto inner = make_uniq<SelectNode>();
	inner->select_list.push_back(ConstantExpression::FromValue(Value::BOOLEAN(true)));
	inner->select_list.back()->SetAlias(Identifier("0_hit"));
	inner->select_list.push_back(make_uniq<StarExpression>());
	inner->from_table = make_uniq<SubqueryRef>(std::move(query));
	auto marked_query = make_uniq<SelectStatement>();
	marked_query->node = std::move(inner);

	vector<Identifier> names {row};
	names.insert(names.end(), variables.begin(), variables.end());
	auto table = make_uniq<ColumnDataRef>(std::move(batch), std::move(names));
	table->alias = Identifier(PL_BATCH);

	auto join = make_uniq<JoinRef>();
	join->type = JoinType::LEFT;
	join->left = std::move(table);
	join->right = make_uniq<SubqueryRef>(std::move(marked_query), rows_of_query);
	join->condition = ConstantExpression::FromValue(Value::BOOLEAN(true));

	auto outer = make_uniq<SelectNode>();
	outer->select_list.push_back(make_uniq<ColumnRefExpression>(row, Identifier(PL_BATCH)));
	outer->select_list.push_back(make_uniq<StarExpression>(rows_of_query));
	outer->from_table = std::move(join);
	auto result = make_uniq<SelectStatement>();
	result->node = std::move(outer);
	return std::move(result);
}

} // namespace plducksql
