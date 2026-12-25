#include "pl_executor.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/main/client_context.hpp"

namespace plducksql {

PlExecutor::PlExecutor(ClientContext &context, const PlProgram &program, idx_t count)
    : context(context), program(program), count(count), places(count, 0), rows(count), states(program.steps.size()),
      true_rows(count) {
	D_ASSERT(count > 0 && count <= STANDARD_VECTOR_SIZE);
	auto types = program.slots;
	if (types.empty()) {
		// a chunk has at least one column
		types.push_back(LogicalType::BOOLEAN);
	}
	frame.Initialize(context, types, count);
	for (auto &column : frame.data) {
		for (idx_t row = 0; row < count; row++) {
			FlatVector::SetNull(column, row, true);
		}
	}
	frame.SetChildCardinality(count);
	slice.InitializeEmpty(types);
}

void PlExecutor::Run() {
	while (TakeRows()) {
		auto &step = program.steps[current];
		try {
			Execute(step);
		} catch (std::exception &ex) {
			ThrowAtPlace(ex, step.location, program.body);
		}
	}
}

bool PlExecutor::TakeRows() {
	current = program.steps.size();
	row_count = 0;
	for (idx_t row = 0; row < count; row++) {
		if (places[row] < current) {
			current = places[row];
			row_count = 0;
		}
		if (places[row] == current) {
			rows.set_index(row_count++, row);
		}
	}
	return current < program.steps.size();
}

void PlExecutor::Execute(const PlStep &step) {
	switch (step.type) {
	case PlStepType::ASSIGN:
		return Assign(step);
	case PlStepType::JUMP:
	case PlStepType::JUMP_WHEN:
	case PlStepType::JUMP_UNLESS:
		return Jump(step);
	case PlStepType::RAISE:
		Raise(step);
	}
	throw InternalException("plducksql: unknown step");
}

PlExecutor::StepState &PlExecutor::GetState(const PlStep &step) {
	auto &state = states[current];
	if (!state) {
		state = make_uniq<StepState>();
		state->executor = make_uniq<ExpressionExecutor>(context, step.expressions);
		vector<LogicalType> types;
		for (auto &expression : step.expressions) {
			types.push_back(expression->GetReturnType());
		}
		if (!types.empty()) {
			state->result.Initialize(context, types, count);
		}
	}
	return *state;
}

DataChunk &PlExecutor::GetInput() {
	if (row_count == count) {
		return frame;
	}
	slice.Slice(frame, rows, row_count);
	return slice;
}

void PlExecutor::Assign(const PlStep &step) {
	auto &state = GetState(step);
	state.result.Reset();
	state.executor->Execute(GetInput(), state.result);

	auto &value = state.result.data[0];
	auto &variable = frame.data[step.slot];
	auto &type = variable.GetType();
	if (!TypeIsConstantSize(type.InternalType())) {
		// what a string or a list held before is freed only with its vector: a loop must not pile it up
		Vector fresh(type, count);
		if (row_count < count) {
			VectorOperations::Copy(variable, fresh, count, 0, 0);
		}
		variable.Reference(fresh);
	}
	if (row_count == count) {
		VectorOperations::Copy(value, variable, count, 0, 0);
	} else {
		for (idx_t i = 0; i < row_count; i++) {
			VectorOperations::Copy(value, variable, i + 1, i, rows.get_index(i));
		}
	}
	FlatVector::SetSize(variable, count_t(count));
	for (idx_t i = 0; i < row_count; i++) {
		places[rows.get_index(i)] = current + 1;
	}
}

void PlExecutor::Jump(const PlStep &step) {
	if (step.target <= current) {
		// a turn of a loop, maybe of one that runs no query
		context.BlockingInterruptCheck();
	}
	if (step.type == PlStepType::JUMP) {
		for (idx_t i = 0; i < row_count; i++) {
			places[rows.get_index(i)] = step.target;
		}
		return;
	}
	// NULL is not true
	auto true_count = GetState(step).executor->SelectExpression(GetInput(), true_rows, nullptr, row_count);
	auto when_true = step.type == PlStepType::JUMP_WHEN ? step.target : current + 1;
	auto otherwise = step.type == PlStepType::JUMP_WHEN ? current + 1 : step.target;
	for (idx_t i = 0; i < row_count; i++) {
		places[rows.get_index(i)] = otherwise;
	}
	for (idx_t i = 0; i < true_count; i++) {
		places[rows.get_index(true_rows.get_index(i))] = when_true;
	}
}

void PlExecutor::Raise(const PlStep &step) {
	auto message = step.format[0];
	if (!step.expressions.empty()) {
		auto &state = GetState(step);
		state.result.Reset();
		state.executor->Execute(GetInput(), state.result);
		for (idx_t i = 0; i < step.expressions.size(); i++) {
			// one row is enough to fail
			auto value = state.result.GetValue(i, 0);
			message += value.IsNull() ? "<NULL>" : StringValue::Get(value);
			message += step.format[i + 1];
		}
	}
	throw InvalidInputException(message);
}

} // namespace plducksql
