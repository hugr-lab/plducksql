#pragma once

#include "pl_plan.hpp"

#include "duckdb/planner/expression.hpp"

namespace duckdb {
class ClientContext;
} // namespace duckdb

namespace plducksql {

enum class PlStepType : uint8_t { ASSIGN, RUN, JUMP, JUMP_WHEN, JUMP_UNLESS, RAISE };

struct PlQueryParameter {
	Identifier name;
	idx_t slot;
};

//! What the executor does at one place of a block
struct PlStep {
	PlStep(PlStepType type, QueryLocation location) : type(type), location(location) {
	}

	PlStepType type;
	//! The place in the text of the body, for an error
	QueryLocation location;
	//! ASSIGN: the value, of the type of the variable; JUMP_*: the condition; RAISE: the values, as text
	vector<unique_ptr<Expression>> expressions;
	//! ASSIGN: the variable
	idx_t slot = 0;
	//! JUMP*: the next step
	idx_t target = 0;
	//! RAISE: the text around the values
	vector<string> format;
	//! RUN: the statement and the variables it reads
	unique_ptr<SQLStatement> statement;
	vector<PlQueryParameter> parameters;
	//! RUN: the variables that take the only row. Without them the rows are dropped
	vector<idx_t> targets;
	//! RUN: whether it sets FOUND and ROW_COUNT, as a statement does and a query inside an expression does not
	bool sets_state = false;
};

//! The plan of a block laid out flat: nested nodes became jumps, names became slots of the frame.
//! It is not changed by a run
struct PlProgram {
	//! To show the line of an error
	string body;
	vector<LogicalType> slots;
	vector<PlStep> steps;
	idx_t found_slot = 0;
	idx_t row_count_slot = 0;
	//! What the expressions write to, as nextval does
	StatementProperties properties;
};

struct PlParameter {
	Identifier name;
	LogicalType type;
};

//! Binds the names and the types of a plan. The parameters take the first slots of the frame
unique_ptr<PlProgram> CompilePlPlan(ClientContext &context, unique_ptr<PlPlanNode> plan, const string &body,
                                    const vector<PlParameter> &parameters = {});

//! Throws the exception being handled, with the line of the body. To be called in a catch
[[noreturn]] void ThrowAtPlace(std::exception &ex, QueryLocation location, const string &body);

} // namespace plducksql
