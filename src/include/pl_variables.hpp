#pragma once

#include "pl_tree.hpp"

namespace duckdb {
class ExtensionLoader;
} // namespace duckdb

namespace plducksql {

struct PlQueryVariable {
	Identifier name;
	LogicalType type;
	//! FOUND and ROW_COUNT are not visible inside a query
	bool in_query;
};

//! Turns the names of variables in a query into parameters of the statement and returns those that are used.
//! Whether a column has the same name is seen when DuckDB binds the statement: that is an error then.
//! With is_expression the statement is SELECT <expression>, where the names outside of the inner queries see all
//! variables
vector<Identifier> MarkVariables(SQLStatement &statement, const vector<PlQueryVariable> &variables, bool is_expression);

//! The parameter of a variable, a name no user has a reason to write
Identifier VariableParameter(const Identifier &name);

//! Lets DuckDB's binder find the marked variables
void RegisterPlVariables(ExtensionLoader &loader);

} // namespace plducksql
