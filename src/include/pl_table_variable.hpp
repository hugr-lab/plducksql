#pragma once

#include "pl_tree.hpp"

#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/parser/query_node.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

namespace plducksql {

//! t TABLE (a type, ..) of a DECLARE
struct PlTable {
	Identifier name;
	vector<Identifier> columns;
	vector<LogicalType> types;
	bool is_shared = false;
	//! It came into AT through USING: only read
	bool is_input = false;
};

//! The query whose rows an INSERT INTO a table variable adds. The columns: for each column of the table that of the
//! query, or none; empty without a list of columns. Throws for what such an INSERT cannot do
unique_ptr<SelectStatement> TakeInsertedQuery(InsertStatement &statement, const PlTable &table,
                                              vector<optional_idx> &columns);

//! The values of VALUES (a, b) with a single row and without a query inside. Otherwise nothing
optional_ptr<vector<unique_ptr<ParsedExpression>>> GetSingleRow(InsertStatement &statement);

//! Lets the statement read the table by its bare name: WITH t AS (<the rows with this number of a call>). So a CTE of
//! the statement with that name hides it, as it hides a table of the database. The first column of the rows is the
//! number
void AddPlTable(SQLStatement &statement, const PlTable &table, shared_ptr<ColumnDataCollection> rows,
                unique_ptr<ParsedExpression> call);

} // namespace plducksql
