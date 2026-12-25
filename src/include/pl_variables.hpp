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
	//! Of its block or loop, may be empty: label.name is always the variable
	Identifier label;
};

struct PlUsedVariable {
	//! The parameter of the statement
	Identifier parameter;
	//! The place in the list of variables
	idx_t index;
};

struct PlMarkedStatement {
	vector<PlUsedVariable> used;
	//! Whether it changes something, as WITH x AS (INSERT ..) SELECT does too. What its functions do is not known
	bool writes = false;
	//! .. in its WITH, as also COPY (WITH ..) TO may
	bool has_inner_write = false;
	//! The names of tables without a schema that it reads, those that it changes, and those of its WITH
	identifier_set_t tables;
	identifier_set_t changed_tables;
	identifier_set_t ctes;
};

//! Turns the names of variables in a query into parameters of the statement and returns those that are used.
//! Whether a column has the same name is seen when DuckDB binds the statement: that is an error then.
//! With is_expression the statement is SELECT <expression>, where the names outside of the inner queries see all
//! variables.
//! With values, one for each variable, the used ones are put in their place. With a table they become its columns, with
//! the name of the parameter. No conflict of names is found in either case
PlMarkedStatement MarkVariables(SQLStatement &statement, const vector<PlQueryVariable> &variables, bool is_expression,
                                optional_ptr<const vector<Value>> values = nullptr,
                                const Identifier &table = Identifier());

//! Finds the variable that the names of a column, as in label.name.field, mean. Returns how many of them are its name:
//! 2 with the label, 0 when they are no variable. Throws for a field of a record that has no row yet. A field of a
//! record goes before a label of the same name
idx_t FindVariable(const vector<Identifier> &names, const vector<PlQueryVariable> &variables, bool in_query,
                   idx_t &index);

//! The same value, which keeps the query around it from being sent to an attached database
unique_ptr<ParsedExpression> MakeLocalExpression(unique_ptr<ParsedExpression> expression);

//! Lets DuckDB's binder find the marked variables
void RegisterPlVariables(ExtensionLoader &loader);

} // namespace plducksql
