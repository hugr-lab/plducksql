#pragma once

#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/query_node.hpp"
#include "duckdb/parser/sql_statement.hpp"

namespace duckdb {
struct CopyInfo;
} // namespace duckdb

namespace plducksql {

using namespace duckdb; // NOLINT: the language is written in DuckDB's terms

//! Finds the queries and the expressions of a statement that may hold a variable
class PlQueryWalk {
public:
	virtual ~PlQueryWalk() = default;

	void Statement(SQLStatement &statement);

protected:
	virtual void Query(QueryNode &node) = 0;
	virtual void Expression(unique_ptr<ParsedExpression> &expression) = 0;
	//! COPY t, where no query reads the table
	virtual void CopiedTable(QualifiedName &name) = 0;

private:
	void Copy(CopyInfo &info);
};

} // namespace plducksql
