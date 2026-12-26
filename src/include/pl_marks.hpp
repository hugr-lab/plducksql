#pragma once

#include "pl_tree.hpp"

namespace plducksql {

//! Marks what means a variable in a body: the names of columns and those of tables. From then on nothing is looked up
//! by its name again: what is not marked is a column or a table, also when it comes into the tree after this and has
//! the name of a variable. Throws for a variable that a transaction does not see. Does nothing for a block that is
//! marked
void MarkPlNames(PlBlock &block, const string &body, const PlSignature &signature = PlSignature());

//! The name of a variable and that of a table variable as they stand in a marked tree
Identifier MarkVariableName(const Identifier &name);
Identifier MarkTableName(const Identifier &name);

//! The names of a column as they were written, when they mean a variable. Otherwise nothing
optional<vector<Identifier>> GetVariableNames(const vector<Identifier> &names);
//! The same for a table
optional<Identifier> GetTableVariable(const QualifiedName &name);

//! Whether DO UPDATE SET holds this name. DuckDB would put the table before it: a qualifier that is none keeps it away
bool IsInDoUpdate(const vector<Identifier> &names);

//! A text without the marks, for a message
string WithoutMarks(const string &text);

} // namespace plducksql
