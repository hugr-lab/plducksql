#include "pl_table_variable.hpp"

#include "pl_variables.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/parser/common_table_expression_info.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/column_data_ref.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

namespace plducksql {

unique_ptr<SelectStatement> TakeInsertedQuery(InsertStatement &statement, const PlTable &table,
                                              vector<optional_idx> &columns) {
	auto &insert = *statement.node;
	if (!insert.select_statement || insert.on_conflict_info || !insert.returning_list.empty() ||
	    insert.column_order != InsertColumnOrder::INSERT_BY_POSITION) {
		throw BinderException("INSERT INTO the table variable \"%s\" takes a list of columns and a query or VALUES, "
		                      "and nothing else",
		                      table.name.GetIdentifierName());
	}
	if (!insert.columns.empty()) {
		columns.resize(table.columns.size());
	}
	for (idx_t i = 0; i < insert.columns.size(); i++) {
		auto &name = insert.columns[i];
		idx_t place = 0;
		while (place < table.columns.size() && table.columns[place] != name) {
			place++;
		}
		if (place == table.columns.size()) {
			throw BinderException("the table variable \"%s\" has no column \"%s\"", table.name.GetIdentifierName(),
			                      name.GetIdentifierName());
		}
		if (columns[place].IsValid()) {
			throw BinderException("the column \"%s\" is given twice", name.GetIdentifierName());
		}
		columns[place] = i;
	}
	auto query = std::move(insert.select_statement);
	if (insert.cte_map.map.empty()) {
		return query;
	}
	// WITH x AS (..) INSERT INTO t FROM x
	auto node = make_uniq<SelectNode>();
	node->cte_map = std::move(insert.cte_map);
	node->select_list.push_back(make_uniq<StarExpression>());
	node->from_table = make_uniq<SubqueryRef>(std::move(query));
	auto result = make_uniq<SelectStatement>();
	result->node = std::move(node);
	return result;
}

optional_ptr<vector<unique_ptr<ParsedExpression>>> GetSingleRow(InsertStatement &statement) {
	auto &insert = *statement.node;
	auto values = insert.GetValuesList();
	if (!values || values->values.size() != 1 || !insert.cte_map.map.empty()) {
		return nullptr;
	}
	auto &row = values->values[0];
	for (auto &value : row) {
		if (value->HasSubquery() || value->GetExpressionType() == ExpressionType::VALUE_DEFAULT) {
			return nullptr;
		}
	}
	return row;
}

//! Where a WITH of the statement stands
static optional_ptr<QueryNode> GetQueryNode(SQLStatement &statement) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
		return *statement.Cast<SelectStatement>().node;
	case StatementType::INSERT_STATEMENT:
		return *statement.Cast<InsertStatement>().node;
	case StatementType::UPDATE_STATEMENT:
		return *statement.Cast<UpdateStatement>().node;
	case StatementType::DELETE_STATEMENT:
		return *statement.Cast<DeleteStatement>().node;
	case StatementType::MERGE_INTO_STATEMENT:
		return *statement.Cast<MergeIntoStatement>().node;
	case StatementType::COPY_STATEMENT:
		return statement.Cast<CopyStatement>().info->select_statement.get();
	case StatementType::CREATE_STATEMENT: {
		auto &info = *statement.Cast<CreateStatement>().info;
		if (info.type == CatalogType::TABLE_ENTRY && info.Cast<CreateTableInfo>().query) {
			return *info.Cast<CreateTableInfo>().query->node;
		}
		return nullptr;
	}
	default:
		return nullptr;
	}
}

void AddPlTable(SQLStatement &statement, const PlTable &table, shared_ptr<ColumnDataCollection> rows,
                unique_ptr<ParsedExpression> call) {
	auto node = GetQueryNode(statement);
	if (!node) {
		throw InternalException("plducksql: a statement without a query reads a table variable");
	}
	auto &tables = node->cte_map.map;
	if (tables.find(table.name) != tables.end()) {
		return;
	}
	const Identifier number("0_plducksql_call");
	const Identifier source("0_plducksql_rows");
	auto select = make_uniq<SelectNode>();
	for (auto &column : table.columns) {
		select->select_list.push_back(make_uniq<ColumnRefExpression>(column, source));
	}
	vector<Identifier> names {number};
	names.insert(names.end(), table.columns.begin(), table.columns.end());
	select->from_table = make_uniq<ColumnDataRef>(std::move(rows), std::move(names));
	select->from_table->alias = source;
	// DuckDB takes rows like these for text that may go to an attached database: a local function keeps them here
	select->where_clause =
	    make_uniq<ComparisonExpression>(ExpressionType::COMPARE_EQUAL, make_uniq<ColumnRefExpression>(number, source),
	                                    MakeLocalExpression(std::move(call)));
	auto info = make_uniq<CommonTableExpressionInfo>();
	info->query_node = std::move(select);
	info->materialized = CTEMaterialize::CTE_MATERIALIZE_NEVER;

	// the first one: those of the statement may read it
	CommonTableExpressionMap result;
	result.map.insert(table.name, std::move(info));
	for (auto &entry : tables) {
		result.map.insert(entry.first, std::move(entry.second));
	}
	node->cte_map = std::move(result);
}

} // namespace plducksql
