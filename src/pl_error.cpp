#include "pl_error.hpp"

#include "pl_marks.hpp"

#include "pl_connection.hpp"

#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/string_util.hpp"

#include <algorithm>

namespace plducksql {

namespace {

//! What goes with an error, through SQL too
constexpr const char *STATE = "plducksql_sqlstate";
constexpr const char *MESSAGE = "plducksql_message";
constexpr const char *PROCEDURE = "plducksql_procedure";
//! Of the body where the error came up. Also says that the message shows it
constexpr const char *LINE = "plducksql_line";
constexpr const char *LIMIT = "plducksql_limit";
constexpr const char *FAILED_WRITE = "plducksql_failed_write";

constexpr const char *FAILED_COMMIT = "failed to commit: ";

struct Condition {
	const char *name;
	const char *state;
};

//! Names and codes of PostgreSQL
constexpr Condition CONDITIONS[] = {
    {"feature_not_supported", "0A000"},
    {"cardinality_violation", "21000"},
    {"data_exception", "22000"},
    {"numeric_value_out_of_range", "22003"},
    {"division_by_zero", "22012"},
    {"invalid_parameter_value", "22023"},
    {"null_value_not_allowed", "22004"},
    {"invalid_text_representation", "22P02"},
    {"integrity_constraint_violation", "23000"},
    {"not_null_violation", "23502"},
    {"foreign_key_violation", "23503"},
    {"unique_violation", "23505"},
    {"check_violation", "23514"},
    {"invalid_transaction_state", "25000"},
    {"active_sql_transaction", "25001"},
    {"no_active_sql_transaction", "25P01"},
    {"in_failed_sql_transaction", "25P02"},
    {"invalid_transaction_termination", "2D000"},
    {"transaction_rollback", "40000"},
    {"serialization_failure", "40001"},
    {"deadlock_detected", "40P01"},
    {"syntax_error_or_access_rule_violation", "42000"},
    {"insufficient_privilege", "42501"},
    {"syntax_error", "42601"},
    {"undefined_column", "42703"},
    {"undefined_object", "42704"},
    {"duplicate_object", "42710"},
    {"undefined_function", "42883"},
    {"undefined_table", "42P01"},
    {"duplicate_table", "42P07"},
    {"insufficient_resources", "53000"},
    {"out_of_memory", "53200"},
    {"system_error", "58000"},
    {"io_error", "58030"},
    {"plpgsql_error", "P0000"},
    {"raise_exception", "P0001"},
    {"no_data_found", "P0002"},
    {"too_many_rows", "P0003"},
    {"internal_error", "XX000"},
};

bool IsState(const string &text) {
	return text.size() == 5 && text != "00000" && std::all_of(text.begin(), text.end(), [](char letter) {
		       return StringUtil::CharacterIsDigit(letter) || (letter >= 'A' && letter <= 'Z');
	       });
}

//! Names of tables and values are in the text too, so the start decides where it can
const char *ReadConstraint(const string &message) {
	return StringUtil::StartsWith(message, "not null constraint")    ? "23502"
	       : StringUtil::StartsWith(message, "check constraint")     ? "23514"
	       : StringUtil::StartsWith(message, "violates foreign key") ? "23503"
	       : StringUtil::Contains(message, "duplicate key")          ? "23505"
	                                                                 : "23000";
}

//! DuckDB has only broad types: the rest is in the text. Look at the tests of this again when DuckDB is updated
//! (docs/UPDATING.md)
string ReadSqlState(ExceptionType type, const string &message) {
	auto has = [&](const char *words) {
		return StringUtil::Contains(message, words);
	};
	switch (type) {
	case ExceptionType::CONSTRAINT:
		return ReadConstraint(message);
	case ExceptionType::CONVERSION:
		return has("out of range") ? "22003" : "22P02";
	case ExceptionType::OUT_OF_RANGE:
	case ExceptionType::DECIMAL:
		return "22003";
	case ExceptionType::DIVIDE_BY_ZERO:
		return "22012";
	case ExceptionType::INVALID_INPUT:
		if (has("division by zero")) {
			return "22012";
		}
		if (has("more than one row returned by a subquery")) {
			return "21000";
		}
		return has("the query gives more than one row for the") ? "P0003" : "22023";
	case ExceptionType::CATALOG:
		if (has("already exists")) {
			return StringUtil::StartsWith(message, "table") ? "42P07" : "42710";
		}
		if (StringUtil::StartsWith(message, "table with name")) {
			return "42P01";
		}
		return has("function with name") ? "42883" : "42704";
	case ExceptionType::BINDER:
		return has("referenced column") || has("does not have a column") ? "42703" : "42000";
	case ExceptionType::PARSER:
	case ExceptionType::SYNTAX:
		return "42601";
	case ExceptionType::PERMISSION:
		return "42501";
	case ExceptionType::TRANSACTION:
		// DuckDB looks at the keys once more when it commits
		if (StringUtil::StartsWith(message, FAILED_COMMIT)) {
			auto cause = message.substr(strlen(FAILED_COMMIT));
			if (cause.find("constraint") != string::npos && !StringUtil::Contains(cause, "conflict")) {
				return ReadConstraint(cause);
			}
		}
		return has("conflict") ? "40001" : "25000";
	case ExceptionType::IO:
	case ExceptionType::HTTP:
	case ExceptionType::NETWORK:
		return "58030";
	case ExceptionType::OUT_OF_MEMORY:
		return "53200";
	case ExceptionType::NOT_IMPLEMENTED:
		return "0A000";
	default:
		return "XX000";
	}
}

ErrorData WithInfo(const ErrorData &error, const unordered_map<string, string> &info, const string &message) {
	return ErrorData(Exception(info, error.Type(), message));
}

} // namespace

string FindSqlState(const string &name) {
	for (auto &condition : CONDITIONS) {
		if (StringUtil::CIEquals(condition.name, name)) {
			return condition.state;
		}
	}
	return IsState(name) ? name : string();
}

string GetSqlState(const ErrorData &error) {
	auto entry = error.ExtraInfo().find(STATE);
	return entry != error.ExtraInfo().end() ? entry->second
	                                        : ReadSqlState(error.Type(), StringUtil::Lower(GetPlMessage(error)));
}

bool MatchesSqlState(const string &condition, const string &state) {
	if (condition == PL_OTHERS || condition == state) {
		return true;
	}
	return StringUtil::EndsWith(condition, "000") && condition.substr(0, 2) == state.substr(0, 2);
}

ErrorData MakePlError(const string &message, const string &state) {
	return ErrorData(Exception({{STATE, state}}, ExceptionType::INVALID_INPUT, message));
}

ErrorData MakePlLimit(const string &message) {
	return ErrorData(Exception({{LIMIT, "true"}}, ExceptionType::NOT_IMPLEMENTED, message));
}

ErrorData ErrorAtPlace(const std::exception &ex, QueryLocation location, const string &body, const Identifier &name) {
	return ErrorAtPlace(ErrorData(ex), location, body, name);
}

ErrorData ErrorAtPlace(ErrorData error, QueryLocation location, const string &body, const Identifier &name) {
	switch (error.Type()) {
	case ExceptionType::INTERRUPT:
	case ExceptionType::INTERNAL:
	case ExceptionType::FATAL:
		// not a mistake of the block
		return error;
	default:
		break;
	}
	if (error.ExtraInfo().count(LINE) > 0) {
		// in a function that this body calls
		return error;
	}
	auto message = WithoutMarks(WithoutPlace(error.RawMessage()));
	if (error.ExtraInfo().find("position") == error.ExtraInfo().end()) {
		error.AddQueryLocation(location);
	}
	auto position = error.ExtraInfo().find("position");
	auto offset = position == error.ExtraInfo().end() ? 0 : MinValue<idx_t>(std::stoull(position->second), body.size());
	auto line = 1 + std::count(body.begin(), body.begin() + NumericCast<int64_t>(offset), '\n');
	error.AddErrorLocation(body);
	auto info = error.ExtraInfo();
	info[LINE] = to_string(line);
	info[MESSAGE] = message;
	if (!name.empty()) {
		info[PROCEDURE] = name.GetIdentifierName();
	}
	return WithInfo(error, info, WithoutMarks(error.RawMessage()));
}

string GetPlMessage(const ErrorData &error) {
	auto entry = error.ExtraInfo().find(MESSAGE);
	return entry != error.ExtraInfo().end() ? entry->second : WithoutPlace(error.RawMessage());
}

string WithoutPlace(const string &message) {
	return message.substr(0, message.find("\n\nLINE "));
}

bool CanBeCaught(const ErrorData &error) {
	switch (error.Type()) {
	case ExceptionType::INTERRUPT:
	case ExceptionType::INTERNAL:
	case ExceptionType::FATAL:
		return false;
	default:
		// aborted: the error of a call on another thread, which will show it
		return !PlConnection::IsAborted(error) && error.ExtraInfo().count(LIMIT) == 0;
	}
}

ErrorData MarkFailedWrite(const ErrorData &error) {
	auto info = error.ExtraInfo();
	info[FAILED_WRITE] = "true";
	return WithInfo(error, info, error.RawMessage());
}

bool IsFailedWrite(const ErrorData &error) {
	return error.ExtraInfo().count(FAILED_WRITE) > 0;
}

ErrorData ForgetFailedWrite(const ErrorData &error) {
	if (!IsFailedWrite(error)) {
		return error;
	}
	auto info = error.ExtraInfo();
	info.erase(FAILED_WRITE);
	return WithInfo(error, info, error.RawMessage());
}

ErrorData AddWriteHint(const ErrorData &error) {
	auto info = error.ExtraInfo();
	if (info[FAILED_WRITE] == "told") {
		return error;
	}
	info[FAILED_WRITE] = "told";
	return WithInfo(
	    error, info,
	    error.RawMessage() +
	        "\n\nThe EXCEPTION around it did not run: a write that fails halfway may leave "
	        "rows behind, so the whole transaction is undone. The error of a write in a transaction of its own "
	        "can be caught: DECLARE t TRANSACTION");
}

} // namespace plducksql
