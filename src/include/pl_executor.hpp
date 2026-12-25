#pragma once

#include "pl_program.hpp"

#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/execution/expression_executor.hpp"

namespace plducksql {

//! Runs a program for up to a vector of rows at once: each row has variables and a place of its own, and the rows that
//! are at the same step take it together. A block is one row
class PlExecutor {
public:
	PlExecutor(ClientContext &context, const PlProgram &program, idx_t count);

	//! The variables, a column for each slot. The parameters are set here before the run
	DataChunk frame;

public:
	void Run();

private:
	struct StepState {
		unique_ptr<ExpressionExecutor> executor;
		DataChunk result;
	};

	//! Takes the rows that are furthest behind, so that those that went different ways meet again. False: all are done
	bool TakeRows();
	void Execute(const PlStep &step);
	StepState &GetState(const PlStep &step);
	//! The variables of the taken rows
	DataChunk &GetInput();
	void Assign(const PlStep &step);
	void Jump(const PlStep &step);
	[[noreturn]] void Raise(const PlStep &step);

	ClientContext &context;
	const PlProgram &program;
	const idx_t count;
	//! The next step of each row
	vector<idx_t> places;
	//! The step being taken and its rows
	idx_t current = 0;
	SelectionVector rows;
	idx_t row_count = 0;
	//! What a step needs to run, made when it is first reached
	vector<unique_ptr<StepState>> states;
	DataChunk slice;
	SelectionVector true_rows;
};

} // namespace plducksql
