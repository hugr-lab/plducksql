#include "pl_executor.hpp"

#include "pl_variables.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

namespace plducksql {

PlExecutor::PlExecutor(ClientContext &context, const PlProgram &program, idx_t count)
    : context(context), program(program), count(count), types(program.slots), places(count, 0), rows(count),
      states(program.steps.size()), true_rows(count) {
	D_ASSERT(count > 0 && count <= STANDARD_VECTOR_SIZE);
	for (auto &type : types) {
		if (type.id() == LogicalTypeId::UNKNOWN) {
			// nothing reads it before its FOR has set the type
			type = LogicalType::BOOLEAN;
		}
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
	case PlStepType::OPEN:
		return Open(step);
	case PlStepType::FETCH:
		return Fetch(step);
	case PlStepType::CLOSE:
		return Close(step);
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
		state->executor = make_uniq<ExpressionExecutor>(context);
		vector<LogicalType> result_types;
		StatementProperties properties;
		for (idx_t i = 0; i < step.expressions.size(); i++) {
			reference<const unique_ptr<Expression>> expression = step.expressions[i];
			if (step.unbound[i]) {
				auto type = step.type == PlStepType::ASSIGN  ? types[step.slot]
				            : step.type == PlStepType::RAISE ? LogicalType::VARCHAR
				                                             : LogicalType::BOOLEAN;
				state->bound.push_back(
				    BindPlExpression(context, step.unbound[i]->Copy(), type, step.visible, types, properties));
				expression = state->bound.back();
			}
			state->executor->AddExpression(*expression.get());
			result_types.push_back(expression.get()->GetReturnType());
		}
		// what DuckDB does for a statement before it starts
		for (auto &entry : properties.modified_databases) {
			auto database = DatabaseManager::Get(context).GetDatabase(context, entry.first);
			if (!database || database->IsReadOnly()) {
				throw InvalidInputException("cannot write to the database %s", entry.first.GetIdentifierName());
			}
			MetaTransaction::Get(context).ModifyDatabase(*database, entry.second.modifications);
		}
		if (!result_types.empty()) {
			state->result.Initialize(context, result_types, count);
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

PlExecutor::StepState &PlExecutor::GetQueryState(const PlStep &step) {
	auto &state = states[current];
	if (!state) {
		state = make_uniq<StepState>();
		vector<PlQueryVariable> variables;
		for (auto &variable : step.visible) {
			variables.push_back({variable.name, types[variable.slot], variable.in_query});
		}
		state->statement = step.statement->Copy();
		auto is_expression = step.type == PlStepType::RUN && !step.sets_state;
		for (auto &name : MarkVariables(*state->statement, variables, is_expression)) {
			for (auto &variable : step.visible) {
				if (variable.name == name) {
					state->parameters.emplace_back(VariableParameter(name), variable.slot);
				}
			}
		}
		if (step.type == PlStepType::RUN) {
			// the values of the targets, then FOUND and ROW_COUNT
			vector<LogicalType> result_types;
			for (auto target : step.targets) {
				result_types.push_back(types[target]);
			}
			result_types.push_back(LogicalType::BOOLEAN);
			result_types.push_back(LogicalType::BIGINT);
			state->result.Initialize(context, result_types, count);
		}
	}
	return *state;
}

unique_ptr<QueryResultStream<>> PlExecutor::StartQuery(const PlStep &step, idx_t row) {
	auto &state = GetQueryState(step);
	identifier_map_t<BoundParameterData> parameters;
	for (auto &parameter : state.parameters) {
		parameters.emplace(parameter.first,
		                   BoundParameterData(frame.data[parameter.second].GetValue(row), types[parameter.second]));
	}
	if (!connection) {
		connection = make_uniq<PlConnection>(context);
	}
	return connection->Start(state.statement->Copy(), parameters);
}

void PlExecutor::RunQuery(const PlStep &step) {
	auto &result = GetQueryState(step).result;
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
	auto stream = StartQuery(step, row);
	auto &targets = step.targets;
	if (!targets.empty() && stream->ColumnCount() != targets.size()) {
		throw BinderException("the query gives %d columns for %d variables", stream->ColumnCount(), targets.size());
	}
	for (idx_t i = 0; i < targets.size(); i++) {
		result.data[i].SetValue(position, Value(types[targets[i]]));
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
				Vector value(types[targets[i]], 1);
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

bool PlCursor::Next() {
	if (chunk && ++position < chunk->size()) {
		return true;
	}
	position = 0;
	if (stream) {
		do {
			chunk = PlConnection::Fetch(*stream);
		} while (chunk && chunk->size() == 0);
		return chunk != nullptr;
	}
	if (!chunk) {
		chunk = make_uniq<DataChunk>();
		rows->InitializeScan(scan);
		rows->InitializeScanChunk(scan, *chunk);
	}
	return rows->Scan(scan, *chunk) && chunk->size() > 0;
}

//! The type of a variable that takes a whole row
static LogicalType RowType(const QueryResultStream<> &stream) {
	auto &names = stream.GetNames();
	auto &column_types = stream.GetTypes();
	if (names.size() == 1) {
		return column_types[0];
	}
	child_list_t<LogicalType> fields;
	identifier_set_t seen;
	for (idx_t i = 0; i < names.size(); i++) {
		if (!seen.insert(names[i]).second) {
			throw BinderException("the query of the FOR has two columns \"%s\": name them differently, or take them "
			                      "with FOR (a, b)",
			                      names[i].GetIdentifierName());
		}
		fields.emplace_back(names[i], column_types[i]);
	}
	return LogicalType::STRUCT(std::move(fields));
}

void PlExecutor::Open(const PlStep &step) {
	auto &loops = cursors[current];
	loops.resize(count);
	for (idx_t i = 0; i < row_count; i++) {
		auto row = rows.get_index(i);
		// left by an EXIT of an outer loop
		loops[row].reset();
		auto cursor = make_uniq<PlCursor>();
		auto stream = StartQuery(step, row);
		if (step.by_column) {
			if (stream->ColumnCount() != step.targets.size()) {
				throw BinderException("the query gives %d columns for %d variables", stream->ColumnCount(),
				                      step.targets.size());
			}
			for (idx_t column = 0; column < step.targets.size(); column++) {
				SetType(step.targets[column], stream->GetTypes()[column]);
			}
		} else {
			SetType(step.targets[0], RowType(*stream));
		}
		if (step.is_counter && stream->GetStatementProperties().modified_databases.empty()) {
			// the other queries go on with a new connection
			cursor->stream = std::move(stream);
			cursor->connection = std::move(connection);
		} else {
			// the body may write to what the query reads
			cursor->rows =
			    make_uniq<ColumnDataCollection>(BufferManager::GetBufferManager(context), stream->GetTypes());
			while (auto chunk = PlConnection::Fetch(*stream)) {
				cursor->rows->Append(*chunk);
			}
		}
		loops[row] = std::move(cursor);
	}
	Advance();
}

void PlExecutor::Fetch(const PlStep &step) {
	auto &state = states[current];
	if (!state) {
		state = make_uniq<StepState>();
		vector<LogicalType> result_types;
		for (auto target : step.targets) {
			result_types.push_back(types[target]);
		}
		state->result.Initialize(context, result_types, count);
	}
	auto &result = state->result;
	result.Reset();
	auto &loops = cursors[step.open];
	// the rows that go on, in place of all taken ones
	idx_t going_on = 0;
	for (idx_t i = 0; i < row_count; i++) {
		auto row = rows.get_index(i);
		auto &cursor = *loops[row];
		if (!cursor.Next()) {
			places[row] = step.target;
			continue;
		}
		cursor.turns++;
		auto &chunk = *cursor.chunk;
		if (chunk.ColumnCount() == step.targets.size()) {
			for (idx_t column = 0; column < chunk.ColumnCount(); column++) {
				result.data[column].SetValue(going_on, chunk.GetValue(column, cursor.position));
			}
		} else {
			vector<Value> fields;
			for (idx_t column = 0; column < chunk.ColumnCount(); column++) {
				fields.push_back(chunk.GetValue(column, cursor.position));
			}
			result.data[0].SetValue(going_on, Value::STRUCT(types[step.targets[0]], std::move(fields)));
		}
		rows.set_index(going_on++, row);
	}
	row_count = going_on;
	if (row_count == 0) {
		return;
	}
	result.SetChildCardinality(row_count);
	for (idx_t i = 0; i < step.targets.size(); i++) {
		Store(step.targets[i], result.data[i]);
	}
	Advance();
}

void PlExecutor::Close(const PlStep &step) {
	Vector found(LogicalType::BOOLEAN, count);
	Vector turns(LogicalType::BIGINT, count);
	auto &loops = cursors[step.open];
	for (idx_t i = 0; i < row_count; i++) {
		auto &cursor = loops[rows.get_index(i)];
		found.SetValue(i, Value::BOOLEAN(cursor->turns > 0));
		turns.SetValue(i, Value::BIGINT(NumericCast<int64_t>(cursor->turns)));
		cursor.reset();
	}
	FlatVector::SetSize(found, count_t(row_count));
	FlatVector::SetSize(turns, count_t(row_count));
	Store(program.found_slot, found);
	Store(program.row_count_slot, turns);
	Advance();
}

void PlExecutor::SetType(idx_t slot, const LogicalType &type) {
	if (types[slot] == type) {
		return;
	}
	for (auto &loop : cursors[current]) {
		if (loop) {
			throw NotImplementedException("the query of a FOR gives other types to other rows");
		}
	}
	types[slot] = type;
	DataChunk fresh;
	fresh.InitializeEmpty(types);
	for (idx_t i = 0; i < types.size(); i++) {
		if (i != slot) {
			fresh.data[i].Reference(frame.data[i]);
			continue;
		}
		Vector column(type, count);
		for (idx_t row = 0; row < count; row++) {
			FlatVector::SetNull(column, row, true);
		}
		FlatVector::SetSize(column, count_t(count));
		fresh.data[i].Reference(column);
	}
	fresh.SetChildCardinality(count);
	frame.Move(fresh);
	slice.Destroy();
	slice.InitializeEmpty(types);
	// what was bound to the type before
	for (idx_t i = 0; i < states.size(); i++) {
		if (i != current) {
			states[i].reset();
		}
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
