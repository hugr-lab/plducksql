#pragma once

#include "pl_tree.hpp"

namespace plducksql {

//! Decides what the statements of a user may do: duckdb-acl is one. Each callback may refuse by an error, and may
//! replace or change what it gets, as with a condition for the rows of a user. Nothing has a default: what is added
//! here has to be decided before a platform builds again.
//!
//! What it gets is marked: what is not a variable by now never becomes one, see GetVariableNames and GetTableVariable
//! of pl_marks.hpp. The object lives as long as the statement and is called again while that runs, for the text of each
//! EXECUTE, always by one thread at a time
class PlPlatform {
public:
	virtual ~PlPlatform() = default;

	//! Before its parts, which come on their own. Here a platform decides on CALL, the only place where the name of a
	//! procedure stands, and on the database of a TRANSACTION, a variable of a BLOCK. It refuses types it does not know
	virtual void CheckNode(PlNode &node) = 0;
	virtual void CheckStatement(unique_ptr<SQLStatement> &statement) = 0;
	//! May hold queries, as in (SELECT ..) + 1. Those of USING and the text of an EXECUTE are among them
	virtual void CheckExpression(unique_ptr<ParsedExpression> &expression) = 0;
	//! Of a variable, as it was written: DuckDB binds it later. For a table variable it is a STRUCT of the columns
	virtual void CheckType(LogicalType &type) = 0;
	//! The finished text of an EXECUTE, before it is read. Its parts follow, as those of a body do
	virtual void CheckText(const string &text) = 0;
};

//! Marks the names and shows every part to the platform, in the order of the text. For a body that the platform has
//! read itself, before CompilePlBlock
void CheckPlBlock(PlBlock &block, const string &body, const shared_ptr<PlPlatform> &platform,
                  const PlSignature &signature = PlSignature());

//! The same for a parsed DO, which can be run then. False: it is no DO, and nothing was checked
bool CheckPlStatement(SQLStatement &statement, const shared_ptr<PlPlatform> &platform);

} // namespace plducksql
