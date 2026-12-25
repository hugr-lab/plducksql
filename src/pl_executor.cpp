#include "pl_executor.hpp"

#include "pl_variables.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

namespace plducksql {

PlExecutor::PlExecutor(ClientContext &context, const PlProgram &program, idx_t count)
    : context(context), program(program), count(count), types(program.slots), places(count, 0), rows(count),
      states(program.steps.size()), true_rows(count) {
	D_ASSERT(count > 0 && count <= STANDARD_VECTOR_SIZE);
	for (auto &type : types) {
		if (type.id() == LogicalTypeId::UNKNOWN) {
			// nothing reads that of a FOR before the type is set; a record without a row is NULL
			type = LogicalType::SQLNULL;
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
	Value setting;
	if (context.TryGetCurrentSetting(Identifier(PL_BATCH_SETTING), setting) && !setting.IsNull()) {
		batch_rows = UBigIntValue::Get(setting);
	}
}

void PlExecutor::Run() {
	while (TakeRows()) {
		auto &step = program.steps[current];
		// not an empty ErrorData: that costs as much as a short step
		optional<ErrorData> error;
		try {
			Execute(step);
		} catch (std::exception &ex) {
			error = ErrorAtPlace(ex, step.location, program.body);
		}
		if (error) {
			error->Throw();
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
				auto type = step.is_record                    ? LogicalType(LogicalTypeId::INVALID)
				            : step.type == PlStepType::ASSIGN ? types[step.slot]
				            : step.type == PlStepType::RAISE  ? LogicalType::VARCHAR
				                                              : LogicalType::BOOLEAN;
				state->bound.push_back(
				    BindPlExpression(context, step.unbound[i]->Copy(), type, step.visible, types, properties));
				expression = state->bound.back();
			}
			state->executor->AddExpression(*expression.get());
			result_types.push_back(expression.get()->GetReturnType());
		}
		if (program.is_function && !properties.modified_databases.empty()) {
			throw BinderException("a function only reads, it cannot call nextval or another function that writes");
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

static void CheckRecordType(const LogicalType &type) {
	if (type.id() != LogicalTypeId::STRUCT && type.id() != LogicalTypeId::SQLNULL) {
		throw BinderException("a record takes a row, not a value of type %s", type.ToString());
	}
}

void PlExecutor::Assign(const PlStep &step) {
	auto &state = GetState(step);
	state.result.Reset();
	state.executor->Execute(GetInput(), state.result);
	if (step.is_record) {
		auto type = state.result.data[0].GetType();
		CheckRecordType(type);
		auto is_new = types[step.slot] != type;
		SetType(step.slot, type);
		Store(step.slot, state.result.data[0]);
		if (is_new) {
			// it may read the record too
			states[current].reset();
		}
	} else {
		Store(step.slot, state.result.data[0]);
	}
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

//! SELECT <expression>, made by the compiler
static bool IsExpression(const PlStep &step) {
	return step.type == PlStepType::RUN && !step.sets_state;
}

PlExecutor::StepState &PlExecutor::GetQueryState(const PlStep &step) {
	auto &state = states[current];
	if (!state) {
		state = make_uniq<StepState>();
		for (auto &variable : step.visible) {
			state->variables.push_back({variable.name, types[variable.slot], variable.in_query, variable.label});
		}
		state->statement = step.statement->Copy();
		auto marked = MarkVariables(*state->statement, state->variables, IsExpression(step));
		state->writes = marked.writes;
		state->used = std::move(marked.used);
		if (step.type == PlStepType::RUN) {
			vector<LogicalType> result_types;
			for (auto target : step.targets) {
				result_types.push_back(types[target]);
			}
			if (!result_types.empty()) {
				state->result.Initialize(context, result_types, count);
			}
		}
	}
	return *state;
}

identifier_map_t<BoundParameterData> PlExecutor::GetParameters(const PlStep &step, idx_t row) {
	identifier_map_t<BoundParameterData> parameters;
	for (auto &used : GetQueryState(step).used) {
		auto slot = step.visible[used.index].slot;
		parameters.emplace(used.parameter, BoundParameterData(frame.data[slot].GetValue(row), types[slot]));
	}
	return parameters;
}

PlConnection &PlExecutor::GetConnection() {
	if (connections.empty()) {
		connections.push_back(make_uniq<PlConnection>(context));
	}
	return *connections.back();
}

unique_ptr<QueryResultStream<>> PlExecutor::StartQuery(const PlStep &step, idx_t row) {
	auto &state = GetQueryState(step);
	auto parameters = GetParameters(step, row);
	if (state.writes) {
		FinishStreams();
	}
	auto &connection = GetConnection();
	auto statement = InsertValues(step, row, parameters);
	if (statement) {
		parameters.clear();
	} else {
		statement = state.statement->Copy();
	}
	query_count++;
	auto stream = connection.Start(std::move(statement), parameters);
	if (program.is_function && !stream->GetStatementProperties().IsReadOnly()) {
		throw InvalidInputException("a function only reads, it cannot call nextval or another function that writes");
	}
	return stream;
}

unique_ptr<SQLStatement> PlExecutor::InsertValues(const PlStep &step, idx_t row,
                                                  identifier_map_t<BoundParameterData> &parameters) {
	auto &state = *states[current];
	switch (state.statement->type) {
	case StatementType::SELECT_STATEMENT:
	case StatementType::INSERT_STATEMENT:
	case StatementType::UPDATE_STATEMENT:
	case StatementType::DELETE_STATEMENT:
	case StatementType::MERGE_INTO_STATEMENT:
		break;
	case StatementType::CREATE_STATEMENT:
	case StatementType::ALTER_STATEMENT:
	case StatementType::DROP_STATEMENT:
	case StatementType::MULTI_STATEMENT:
		// a table may get a column with the name of a variable
		for (auto &other : states) {
			if (other) {
				other->is_checked = false;
			}
		}
		return nullptr;
	default:
		return nullptr;
	}
	if (state.used.empty() || DatabaseManager::Get(context).GetRemoteCatalogCount() == 0) {
		return nullptr;
	}
	vector<Value> values(step.visible.size());
	for (auto &used : state.used) {
		values[used.index] = frame.data[step.visible[used.index].slot].GetValue(row);
	}
	auto result = step.statement->Copy();
	try {
		MarkVariables(*result, state.variables, IsExpression(step), values);
	} catch (const NotImplementedException &) {
		return nullptr;
	}
	if (!state.is_checked) {
		// a value has no name that could be a column too: DuckDB binds the variables once, without running anything
		auto explain = make_uniq<ExplainStatement>(state.statement->Copy());
		explain->named_param_map = state.statement->named_param_map;
		auto stream = connections.back()->Start(std::move(explain), parameters);
		while (PlConnection::Fetch(*stream)) {
		}
		state.is_checked = true;
	}
	return result;
}

void PlExecutor::FinishStreams() {
	for (auto &entry : cursors) {
		auto open = entry.first;
		if (program.steps[open].is_counter) {
			continue;
		}
		auto close = program.steps[open + 1].target;
		for (idx_t row = 0; row < entry.second.size(); row++) {
			auto &cursor = entry.second[row];
			if (!cursor || !cursor->stream) {
				continue;
			}
			if (places[row] <= open || places[row] >= close) {
				// an EXIT of an outer loop left it
				CloseCursor(cursor);
				continue;
			}
			ReadAhead(*cursor, *cursor->stream);
			cursor->stream.reset();
			connections.push_back(std::move(cursor->connection));
		}
	}
}

void PlExecutor::ReadAhead(PlCursor &cursor, QueryResultStream<> &stream) {
	cursor.rows = make_uniq<ColumnDataCollection>(BufferManager::GetBufferManager(context), stream.GetTypes());
	while (auto chunk = PlConnection::Fetch(stream)) {
		cursor.rows->Append(*chunk);
	}
}

void PlExecutor::CloseCursor(unique_ptr<PlCursor> &cursor) {
	if (cursor && cursor->stream) {
		cursor->stream.reset();
		connections.push_back(std::move(cursor->connection));
	}
	cursor.reset();
}

bool PlExecutor::CanBatch(const PlStep &step) {
	auto &state = GetQueryState(step);
	if (batch_rows == 0 || row_count < MaxValue<idx_t>(batch_rows, 2) || state.writes ||
	    state.statement->type != StatementType::SELECT_STATEMENT) {
		return false;
	}
	if (!state.can_batch) {
		state.can_batch = false;
		ErrorData error;
		try {
			state.look = LookAtQuery(GetConnection().GetContext(), state.statement->Copy(),
			                         GetParameters(step, rows.get_index(0)));
		} catch (std::exception &ex) {
			error = ErrorData(ex);
		}
		if (error.HasError()) {
			if (Exception::InvalidatesDatabase(error.Type())) {
				error.Throw();
			}
			// the first row that runs the query shows the error
			return false;
		}
		state.can_batch = state.look.can_batch &&
		                  (step.is_record || step.targets.empty() || state.look.types.size() == step.targets.size());
	}
	return *state.can_batch;
}

bool PlExecutor::RunBatch(const PlStep &step, DataChunk &columns, vector<int64_t> &counts) {
	if (!CanBatch(step)) {
		return false;
	}
	auto &state = *states[current];
	ErrorData error;
	try {
		FillFromBatch(step, columns, counts);
	} catch (std::exception &ex) {
		error = ErrorData(ex);
	}
	if (error.HasError()) {
		if (error.Type() == ExceptionType::INTERRUPT || Exception::InvalidatesDatabase(error.Type()) ||
		    PlConnection::IsAborted(error)) {
			error.Throw();
		}
		// DuckDB cannot decorrelate the query, or it computed something for a row that no single query looks at
		PlConnection::ForgetError(context);
		state.can_batch = false;
		counts.clear();
		return false;
	}
	for (auto seen : counts) {
		if (seen > 1 && !step.targets.empty()) {
			state.can_batch = false;
			counts.clear();
			return false;
		}
	}
	return true;
}

void PlExecutor::FillFromBatch(const PlStep &step, DataChunk &columns, vector<int64_t> &counts) {
	auto &state = *states[current];
	auto query = step.statement->Copy();
	auto used = MarkVariables(*query, state.variables, IsExpression(step), nullptr, Identifier(PL_BATCH)).used;
	query->named_param_map.clear();
	vector<LogicalType> batch_types {LogicalType::BIGINT};
	vector<Identifier> names;
	for (auto &variable : used) {
		batch_types.push_back(types[step.visible[variable.index].slot]);
		names.push_back(variable.parameter);
	}
	DataChunk batch;
	batch.Initialize(context, batch_types, row_count);
	auto numbers = FlatVector::GetDataMutable<int64_t>(batch.data[0]);
	for (idx_t i = 0; i < row_count; i++) {
		numbers[i] = NumericCast<int64_t>(i);
	}
	for (idx_t i = 0; i < used.size(); i++) {
		VectorOperations::Copy(frame.data[step.visible[used[i].index].slot], batch.data[i + 1], rows, row_count, 0, 0);
	}
	batch.SetChildCardinality(row_count);
	auto collection = make_uniq<ColumnDataCollection>(context, batch_types);
	collection->Append(batch);

	vector<LogicalType> column_types;
	for (auto target : step.targets) {
		column_types.push_back(types[target]);
	}
	if (step.is_record) {
		column_types = state.look.types;
	}
	columns.Destroy();
	if (!column_types.empty()) {
		columns.Initialize(context, column_types, count);
	}
	for (auto &column : columns.data) {
		for (idx_t i = 0; i < row_count; i++) {
			column.SetValue(i, Value(column.GetType()));
		}
	}
	counts.assign(row_count, 0);
	identifier_map_t<BoundParameterData> no_parameters;
	query_count++;
	auto stream = GetConnection().Start(
	    MakeBatchQuery(unique_ptr_cast<SQLStatement, SelectStatement>(std::move(query)), std::move(collection), names),
	    no_parameters);
	while (auto chunk = PlConnection::Fetch(*stream)) {
		auto size = chunk->size();
		chunk->Flatten();
		auto row_numbers = FlatVector::GetData<int64_t>(chunk->data[0]);
		for (idx_t i = 0; i < size; i++) {
			// the second column is true for a row of the query, NULL when the join found none
			counts[NumericCast<idx_t>(row_numbers[i])] += FlatVector::IsNull(chunk->data[1], i) ? 0 : 1;
		}
		for (idx_t column = 0; column < columns.ColumnCount(); column++) {
			auto &target = columns.data[column];
			Vector value(target.GetType(), size);
			VectorOperations::Cast(context, chunk->data[column + 2], value, size);
			for (idx_t i = 0; i < size; i++) {
				VectorOperations::Copy(value, target, i + 1, i, NumericCast<idx_t>(row_numbers[i]));
			}
		}
	}
	columns.SetChildCardinality(row_count);
}

void PlExecutor::RunQuery(const PlStep &step) {
	if (step.is_record) {
		return RunQueryForRecord(step);
	}
	DataChunk columns;
	vector<int64_t> counts;
	if (RunBatch(step, columns, counts)) {
		for (idx_t i = 0; i < step.targets.size(); i++) {
			Store(step.targets[i], columns.data[i]);
		}
		if (step.sets_state) {
			StoreCounts(counts);
		}
		return Advance();
	}
	auto &result = GetQueryState(step).result;
	result.Reset();
	bool sets_state = step.sets_state;
	for (idx_t i = 0; i < row_count; i++) {
		auto rows_seen = RunQueryForRow(step, rows.get_index(i), result, i);
		// the statement is the same for all rows, and so is this
		sets_state = sets_state && rows_seen.IsValid();
		counts.push_back(sets_state ? NumericCast<int64_t>(rows_seen.GetIndex()) : 0);
	}
	result.SetChildCardinality(row_count);
	for (idx_t i = 0; i < step.targets.size(); i++) {
		Store(step.targets[i], result.data[i]);
	}
	if (sets_state) {
		StoreCounts(counts);
	}
	Advance();
}

void PlExecutor::StoreCounts(const vector<int64_t> &counts) {
	Vector found(LogicalType::BOOLEAN, count);
	Vector row_counts(LogicalType::BIGINT, count);
	for (idx_t i = 0; i < row_count; i++) {
		found.SetValue(i, Value::BOOLEAN(counts[i] > 0));
		row_counts.SetValue(i, Value::BIGINT(counts[i]));
	}
	FlatVector::SetSize(found, count_t(row_count));
	FlatVector::SetSize(row_counts, count_t(row_count));
	Store(program.found_slot, found);
	Store(program.row_count_slot, row_counts);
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
	if (!is_scanning) {
		is_scanning = true;
		chunk = make_uniq<DataChunk>();
		rows->InitializeScan(scan);
		rows->InitializeScanChunk(scan, *chunk);
	}
	return rows->Scan(scan, *chunk) && chunk->size() > 0;
}

//! The type of a variable that takes a whole row
static LogicalType RowType(const vector<Identifier> &names, const vector<LogicalType> &column_types) {
	child_list_t<LogicalType> fields;
	identifier_set_t seen;
	for (idx_t i = 0; i < names.size(); i++) {
		if (!seen.insert(names[i]).second) {
			throw BinderException("the query has two columns \"%s\": name them differently, or take each into a "
			                      "variable of its own with (a, b)",
			                      names[i].GetIdentifierName());
		}
		fields.emplace_back(names[i], column_types[i]);
	}
	return LogicalType::STRUCT(std::move(fields));
}

static Value RowValue(const LogicalType &type, const DataChunk &chunk, idx_t position) {
	vector<Value> fields;
	for (idx_t column = 0; column < chunk.ColumnCount(); column++) {
		fields.push_back(chunk.GetValue(column, position));
	}
	return Value::STRUCT(type, std::move(fields));
}

void PlExecutor::RunQueryForRecord(const PlStep &step) {
	vector<Value> values;
	vector<int64_t> counts;
	LogicalType type;
	DataChunk columns;
	if (RunBatch(step, columns, counts)) {
		// an expression gives the row itself
		type = step.sets_state ? RowType(states[current]->look.names, states[current]->look.types)
		                       : columns.data[0].GetType();
		CheckRecordType(type);
		for (idx_t i = 0; i < row_count; i++) {
			values.push_back(counts[i] == 0    ? Value(type)
			                 : step.sets_state ? RowValue(type, columns, i)
			                                   : columns.GetValue(0, i));
		}
	} else {
		for (idx_t i = 0; i < row_count; i++) {
			auto value = RunQueryForRecordOfRow(step, rows.get_index(i), counts);
			if (i > 0 && value.type() != type) {
				throw NotImplementedException("the query gives a record other columns for other rows");
			}
			type = value.type();
			values.push_back(std::move(value));
		}
	}
	SetType(step.targets[0], type);
	Vector result(type, count);
	for (idx_t i = 0; i < row_count; i++) {
		result.SetValue(i, values[i]);
	}
	FlatVector::SetSize(result, count_t(row_count));
	Store(step.targets[0], result);
	if (step.sets_state) {
		StoreCounts(counts);
	}
	Advance();
}

Value PlExecutor::RunQueryForRecordOfRow(const PlStep &step, idx_t row, vector<int64_t> &counts) {
	auto stream = StartQuery(step, row);
	auto type = step.sets_state ? RowType(stream->GetNames(), stream->GetTypes()) : stream->GetTypes()[0];
	CheckRecordType(type);
	Value value(type);
	idx_t rows_seen = 0;
	while (auto chunk = PlConnection::Fetch(*stream)) {
		if (chunk->size() == 0) {
			continue;
		}
		rows_seen += chunk->size();
		if (rows_seen > 1) {
			throw InvalidInputException("the query gives more than one row for the record: use LIMIT 1 or an "
			                            "aggregate");
		}
		value = step.sets_state ? RowValue(type, *chunk, 0) : chunk->GetValue(0, 0);
	}
	counts.push_back(NumericCast<int64_t>(rows_seen));
	return value;
}

bool PlExecutor::UsesOtherDatabases() const {
	for (auto &database : MetaTransaction::Get(context).OpenedTransactions()) {
		if (!database.get().GetCatalog().IsDuckCatalog()) {
			return true;
		}
	}
	return false;
}

void PlExecutor::Open(const PlStep &step) {
	auto &loops = cursors[current];
	loops.resize(count);
	for (idx_t i = 0; i < row_count; i++) {
		auto row = rows.get_index(i);
		// left by an EXIT of an outer loop
		CloseCursor(loops[row]);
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
			// a variable that is not declared as a record is the value of a single column
			auto is_value = !step.is_record && stream->ColumnCount() == 1;
			cursor->row_type = is_value ? stream->GetTypes()[0] : RowType(stream->GetNames(), stream->GetTypes());
			SetType(step.targets[0], cursor->row_type);
		}
		// a query for each of many rows would keep as many connections open
		auto can_stream = step.is_counter || (row_count == 1 && !UsesOtherDatabases());
		if (can_stream && !step.materialize && stream->GetStatementProperties().modified_databases.empty()) {
			cursor->stream = std::move(stream);
			cursor->connection = std::move(connections.back());
			connections.pop_back();
		} else {
			ReadAhead(*cursor, *stream);
		}
		loops[row] = std::move(cursor);
	}
	Advance();
}

void PlExecutor::Fetch(const PlStep &step) {
	if (step.is_record) {
		// the body may have given it another row
		SetType(step.targets[0], cursors[step.open][rows.get_index(0)]->row_type);
	}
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
		if (step.is_record || chunk.ColumnCount() != step.targets.size()) {
			result.data[0].SetValue(going_on, RowValue(cursor.row_type, chunk, cursor.position));
		} else {
			for (idx_t column = 0; column < chunk.ColumnCount(); column++) {
				result.data[column].SetValue(going_on, chunk.GetValue(column, cursor.position));
			}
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
		CloseCursor(cursor);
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
	auto opening = cursors.find(current);
	if (opening != cursors.end()) {
		for (auto &loop : opening->second) {
			if (loop) {
				throw NotImplementedException("the query of a FOR gives other types to other rows");
			}
		}
	}
	idx_t taken = 0;
	for (idx_t row = 0; row < count; row++) {
		if (taken < row_count && rows.get_index(taken) == row) {
			taken++;
		} else if (!FlatVector::IsNull(frame.data[slot], row)) {
			throw NotImplementedException("a record gets other columns while other rows still use it");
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
		} else if (states[i]) {
			states[i]->can_batch.reset();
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
