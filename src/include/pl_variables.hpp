#pragma once

#include "pl_tree.hpp"

namespace duckdb {
class ExtensionLoader;
} // namespace duckdb

namespace plducksql {

struct PlQueryVariable {
	Identifier name;
	LogicalType type;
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
	//! The table variables that it reads, and those that it changes
	identifier_set_t tables;
	identifier_set_t changed_tables;
};

//! Turns the marked names in a query, see MarkPlNames, into parameters of the statement and returns those that are
//! used. Whether a column has the same name is seen when DuckDB binds the statement: that is an error then. With
//! values, one for each variable, the used ones are put in their place. With a table they become its columns, with the
//! name of the parameter. No conflict of names is found in either case
PlMarkedStatement MarkVariables(SQLStatement &statement, const vector<PlQueryVariable> &variables,
                                optional_ptr<const vector<Value>> values = nullptr,
                                const Identifier &table = Identifier());

//! What a statement calls by name. A name of a WITH is among the tables
struct PlStatementNames {
	//! Of variables, as GetVariableNames gives them
	vector<vector<Identifier>> variables;
	//! Of the database: those that it reads, and those that it changes
	vector<QualifiedName> tables;
	vector<QualifiedName> changed_tables;
	//! In FROM too
	vector<QualifiedName> functions;
};

//! The same look at what the statement does, which changes nothing
PlMarkedStatement LookAtStatement(SQLStatement &statement, optional_ptr<PlStatementNames> names = nullptr);

//! Finds the variable that names without their mark, as in label.name.field, mean. Returns how many of them are its
//! name: 2 with the label, 0 when the variable has no fields. Throws for a field of a record that has no row yet. A
//! field of a record goes before a label of the same name
idx_t FindVariable(const vector<Identifier> &names, const vector<PlQueryVariable> &variables, idx_t &index);

//! The same value, which keeps the query around it from being sent to an attached database
unique_ptr<ParsedExpression> MakeLocalExpression(unique_ptr<ParsedExpression> expression);

//! Lets DuckDB's binder find the marked variables
void RegisterPlVariables(ExtensionLoader &loader);

} // namespace plducksql
