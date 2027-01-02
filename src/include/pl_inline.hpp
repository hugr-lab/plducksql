#pragma once

#include "pl_procedure.hpp"

#include "duckdb/common/table_index.hpp"
#include "duckdb/planner/logical_operator.hpp"

namespace plducksql {

//! Of a connection. Without it each function with rows is a step of its own
constexpr const char *PL_INLINE_SETTING = "plducksql_inline";

//! A call FROM f(1) whose body is one RETURN QUERY, maybe behind assignments: the query becomes a part of the
//! caller's plan, as that of a view does, with the names of the author. The columns have this table index. Nothing when
//! the body is another one, or when that would change what the call gives
unique_ptr<LogicalOperator> PlanPlBody(Binder &binder, const PlTableCall &call, TableIndex table_index);

//! Of a setting that is on by default
bool IsPlSettingOn(ClientContext &context, const char *name);

//! Whether it gives the same for equal arguments at any time
bool IsConsistent(const Expression &expression);

//! The value of a variable of such a body, by the name of its parameter, while its query is bound
optional_ptr<const Value> FindInlinedVariable(ClientContext &context, const Identifier &parameter);

void RegisterPlInline(ExtensionLoader &loader);

} // namespace plducksql
