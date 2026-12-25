#include "pl_executor.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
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
	for (idx_t row = 0; row < count; row++) {
		frame.data[program.found_slot].SetValue(row, Value::BOOLEAN(false));
		frame.data[program.row_count_slot].SetValue(row, Value::BIGINT(0));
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
	case PlStepType::RUN:
		return RunQuery(step);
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
	Store(step.slot, state.result.data[0]);
	Advance();
}

void PlExecutor::Store(idx_t slot, Vector &value) {
	auto &variable = frame.data[slot];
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
}

void PlExecutor::Advance() {
	for (idx_t i = 0; i < row_count; i++) {
		places[rows.get_index(i)] = current + 1;
	}
}

void PlExecutor::RunQuery(const PlStep &step) {
	if (!connection) {
		connection = make_uniq<PlConnection>(context);
	}
	auto &state = states[current];
	if (!state) {
		// the values of the targets, then FOUND and ROW_COUNT
		state = make_uniq<StepState>();
		vector<LogicalType> types;
		for (auto target : step.targets) {
			types.push_back(program.slots[target]);
		}
		types.push_back(LogicalType::BOOLEAN);
		types.push_back(LogicalType::BIGINT);
		state->result.Initialize(context, types, count);
	}
	auto &result = state->result;
	result.Reset();
	auto found = step.targets.size();
	bool sets_state = step.sets_state;
	for (idx_t i = 0; i < row_count; i++) {
		auto rows_seen = RunQueryForRow(step, rows.get_index(i), result, i);
		// the statement is the same for all rows, and so is this
		sets_state = sets_state && rows_seen.IsValid();
		if (sets_state) {
			result.data[found].SetValue(i, Value::BOOLEAN(rows_seen.GetIndex() > 0));
			result.data[found + 1].SetValue(i, Value::BIGINT(NumericCast<int64_t>(rows_seen.GetIndex())));
		}
	}
	result.SetChildCardinality(row_count);
	for (idx_t i = 0; i < step.targets.size(); i++) {
		Store(step.targets[i], result.data[i]);
	}
	if (sets_state) {
		Store(program.found_slot, result.data[found]);
		Store(program.row_count_slot, result.data[found + 1]);
	}
	Advance();
}

optional_idx PlExecutor::RunQueryForRow(const PlStep &step, idx_t row, DataChunk &result, idx_t position) {
	identifier_map_t<BoundParameterData> parameters;
	for (auto &parameter : step.parameters) {
		parameters.emplace(parameter.name,
		                   BoundParameterData(frame.data[parameter.slot].GetValue(row), program.slots[parameter.slot]));
	}
	auto stream = connection->Start(step.statement->Copy(), parameters);
	auto &targets = step.targets;
	if (!targets.empty() && stream->ColumnCount() != targets.size()) {
		throw BinderException("the query gives %d columns for %d variables", stream->ColumnCount(), targets.size());
	}
	for (idx_t i = 0; i < targets.size(); i++) {
		result.data[i].SetValue(position, Value(program.slots[targets[i]]));
	}
	idx_t rows_seen = 0;
	idx_t rows_changed = 0;
	while (auto chunk = PlConnection::Fetch(*stream)) {
		if (chunk->size() == 0) {
			continue;
		}
		if (!targets.empty() && rows_seen + chunk->size() > 1) {
			throw InvalidInputException("the query gives more than one row for the variables: use LIMIT 1 or an "
			                            "aggregate");
		}
		if (rows_seen == 0) {
			for (idx_t i = 0; i < targets.size(); i++) {
				Vector value(program.slots[targets[i]], 1);
				VectorOperations::Cast(context, chunk->data[i], value, 1);
				result.data[i].SetValue(position, value.GetValue(0));
			}
			if (stream->GetStatementProperties().return_type == StatementReturnType::CHANGED_ROWS) {
				rows_changed = NumericCast<idx_t>(BigIntValue::Get(chunk->data[0].GetValue(0)));
			}
		}
		rows_seen += chunk->size();
	}
	switch (stream->GetStatementProperties().return_type) {
	case StatementReturnType::QUERY_RESULT:
		return rows_seen;
	case StatementReturnType::CHANGED_ROWS:
		return rows_changed;
	default:
		return optional_idx();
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
