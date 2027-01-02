#pragma once

#include "pl_tree.hpp"

#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"

namespace plducksql {

//! The table that holds the variables of all rows in a query for a batch. No user writes a name like this
constexpr const char *PL_BATCH = "0_plducksql_batch";

//! What the plan of a query says before it runs
struct PlQueryLook {
	//! Whether one query may serve many rows. Not with a volatile function or a sample, which each row has for itself,
	//! and not over a remote database, which gets the whole query with the values of a row
	bool can_batch = false;
	//! Of the result
	vector<Identifier> names;
	vector<LogicalType> types;
};

//! Binds the query with the variables of one row. Throws what DuckDB says of it, a conflict of names too
PlQueryLook LookAtQuery(ClientContext &context, unique_ptr<SQLStatement> query,
                        const identifier_map_t<BoundParameterData> &parameters);

//! Whether one of the databases that are read takes whole queries as text
bool ReadsRemote(ClientContext &context, const StatementProperties &properties);

//! The query for all rows at once. The columns of the batch are the number of the row and the variables, whose names in
//! the query are columns of PL_BATCH. The result: the number of the row, NULL if the query gave it nothing, its columns
unique_ptr<SQLStatement> MakeBatchQuery(unique_ptr<SelectStatement> query, unique_ptr<ColumnDataCollection> batch,
                                        const vector<Identifier> &variables);

} // namespace plducksql
