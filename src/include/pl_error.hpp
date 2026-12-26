#pragma once

#include "pl_tree.hpp"

#include "duckdb/common/error_data.hpp"

namespace plducksql {

//! WHEN OTHERS
constexpr const char *PL_OTHERS = "others";

//! The SQLSTATE that a name of PostgreSQL or a code means. Empty: neither
string FindSqlState(const string &name);
//! Of an error: the one that RAISE gave it, or what its type and its text tell
string GetSqlState(const ErrorData &error);
//! A code that ends in 000 stands for its class
bool MatchesSqlState(const string &condition, const string &state);

//! What RAISE throws
ErrorData MakePlError(const string &message, const string &state);
//! Something that a body cannot do for a batch of rows and could do for one. No handler may take it for an error of
//! the body
ErrorData MakePlLimit(const string &message);

//! Puts the line of the body into the message, and with it the procedure, the line and the message alone. The error is
//! thrown after the catch, not in it: MSVC keeps the stack of what was thrown until the catch ends, and calls in calls
//! would use it up
ErrorData ErrorAtPlace(const std::exception &ex, QueryLocation location, const string &body, const Identifier &name);
ErrorData ErrorAtPlace(ErrorData error, QueryLocation location, const string &body, const Identifier &name);
//! SQLERRM: without the line
string GetPlMessage(const ErrorData &error);
//! The same without what DuckDB or ErrorAtPlace adds about the place
string WithoutPlace(const string &message);

//! Whether a handler may see it: no cancellation, no broken database
bool CanBeCaught(const ErrorData &error);
//! A statement that has failed halfway: what it changed may still be there
ErrorData MarkFailedWrite(const ErrorData &error);
bool IsFailedWrite(const ErrorData &error);
//! The same error outside of the transaction that it broke
ErrorData ForgetFailedWrite(const ErrorData &error);
//! Tells, once, why no handler ran
ErrorData AddWriteHint(const ErrorData &error);

} // namespace plducksql
