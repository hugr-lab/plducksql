#include "pl_query_walk.hpp"

#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"

namespace plducksql {

void PlQueryWalk::Statement(SQLStatement &part) {
	switch (part.type) {
	case StatementType::SELECT_STATEMENT:
		return Query(*part.Cast<SelectStatement>().node);
	case StatementType::INSERT_STATEMENT:
		return Query(*part.Cast<InsertStatement>().node);
	case StatementType::UPDATE_STATEMENT:
		return Query(*part.Cast<UpdateStatement>().node);
	case StatementType::DELETE_STATEMENT:
		return Query(*part.Cast<DeleteStatement>().node);
	case StatementType::MERGE_INTO_STATEMENT:
		return Query(*part.Cast<MergeIntoStatement>().node);
	case StatementType::COPY_STATEMENT:
		return Copy(*part.Cast<CopyStatement>().info);
	case StatementType::CREATE_STATEMENT: {
		// CREATE TABLE .. AS. What a view or a macro keeps would outlive the variable
		auto &info = *part.Cast<CreateStatement>().info;
		if (info.type == CatalogType::TABLE_ENTRY && info.Cast<CreateTableInfo>().query) {
			Query(*info.Cast<CreateTableInfo>().query->node);
		}
		return;
	}
	default:
		return;
	}
}

void PlQueryWalk::Copy(CopyInfo &info) {
	if (info.select_statement) {
		Query(*info.select_statement);
	} else {
		// COPY t TO reads it, but there is no query to read it with
		CopiedTable(info.GetQualifiedNameMutable());
	}
	if (info.file_path_expression) {
		Expression(info.file_path_expression);
	}
	for (auto &option : info.parsed_options) {
		if (option.second) {
			Expression(option.second);
		}
	}
}

} // namespace plducksql
