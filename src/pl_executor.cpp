#include "pl_executor.hpp"

#include "pl_effects.hpp"
#include "pl_error.hpp"
#include "pl_function.hpp"
#include "pl_grammar.hpp"
#include "pl_marks.hpp"
#include "pl_operators.hpp"
#include "pl_platform.hpp"
#include "pl_threads.hpp"
#include "pl_variables.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/random_engine.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

namespace plducksql {

static vector<LogicalType> WithNumber(const vector<LogicalType> &columns) {
	vector<LogicalType> result {LogicalType::BIGINT};
	result.insert(result.end(), columns.begin(), columns.end());
	return result;
}

PlRows::PlRows(ClientContext &context, const vector<LogicalType> &columns, bool in_memory)
    : context(context), buffer_manager(BufferManager::GetBufferManager(context)),
      memory(in_memory ? TemporaryMemoryManager::Get(context).Register(context) : nullptr),
      rows(MakeRows(WithNumber(columns))) {
	if (memory) {
		memory->SetZero();
	}
}

void PlRows::Reserve(idx_t size) {
	if (!memory || size <= memory->GetRemainingSize()) {
		return;
	}
	auto before = memory->GetRemainingSize();
	memory->SetRemainingSizeAndUpdateReservation(context, size);
	// without a directory for files the manager gives all that is asked for, and always a minimum
	auto given = MinValue(memory->GetReservation(), buffer_manager.GetOperatorMemoryLimit());
	if (given < size) {
		// it has asked for nothing then: the next time is checked again
		memory->SetRemainingSize(before);
		memory->UpdateReservation(context);
		throw OutOfMemoryException("a table variable IN MEMORY needs %s, and may have %s. See memory_limit and "
		                           "operator_memory_limit, or leave out IN MEMORY",
		                           StringUtil::BytesToHumanReadableString(size),
		                           StringUtil::BytesToHumanReadableString(given));
	}
}

shared_ptr<ColumnDataCollection> PlRows::MakeRows(vector<LogicalType> types) const {
	if (memory) {
		return make_shared_ptr<ColumnDataCollection>(buffer_manager.GetBufferAllocator(), std::move(types));
	}
	return make_shared_ptr<ColumnDataCollection>(buffer_manager, std::move(types));
}

void PlRows::Append(ClientContext &context, Vector &numbers, vector<Vector> &values, idx_t count) {
	DataChunk chunk;
	chunk.InitializeEmpty(rows->Types());
	chunk.data[0].Reference(numbers);
	for (idx_t i = 0; i < values.size(); i++) {
		auto &type = chunk.data[i + 1].GetType();
		if (values[i].GetType() == type) {
			chunk.data[i + 1].Reference(values[i]);
			continue;
		}
		Vector value(type, count);
		VectorOperations::Cast(context, values[i], value, count);
		chunk.data[i + 1].Reference(value);
	}
	chunk.SetChildCardinality(count);
	rows->Append(chunk);
	Reserve(rows->AllocationSize());
}

void PlRows::Append(PlRows &other) {
	if (!memory && !other.memory && other.Count() > idx_t(10) * STANDARD_VECTOR_SIZE) {
		return rows->Combine(*other.rows);
	}
	// before the first row: after an error the table is as it was
	Reserve(rows->AllocationSize() + other.rows->SizeInBytes());
	// a loop would leave as many small pieces of memory as it has turns
	for (auto &chunk : other.rows->Chunks()) {
		rows->Append(chunk);
	}
}

void PlRows::AppendCopy(const PlRows &other) {
	Reserve(rows->AllocationSize() + other.rows->SizeInBytes());
	for (auto &chunk : other.rows->Chunks()) {
		rows->Append(chunk);
	}
}

void PlRows::Scan(DataChunk &result) {
	if (!is_scanning) {
		vector<column_t> columns;
		for (idx_t i = 1; i < rows->ColumnCount(); i++) {
			columns.push_back(i);
		}
		rows->InitializeScan(scan, std::move(columns), ColumnDataScanProperties::DISALLOW_ZERO_COPY);
		is_scanning = true;
	}
	rows->Scan(scan, result);
}

void PlRows::Clear() {
	is_scanning = false;
	scan = ColumnDataScanState();
	// one made from the old rows would share their memory and keep it
	rows = MakeRows(rows->Types());
	if (memory) {
		memory->SetZero();
	}
}

void PlRows::Remove(const SelectionVector &calls, idx_t count) {
	if (rows->Count() == 0) {
		return;
	}
	auto old = rows;
	Clear();
	unordered_set<int64_t> removed;
	for (idx_t i = 0; i < count; i++) {
		removed.insert(NumericCast<int64_t>(calls.get_index(i)));
	}
	SelectionVector kept(STANDARD_VECTOR_SIZE);
	for (auto &chunk : old->Chunks()) {
		auto numbers = FlatVector::GetData<int64_t>(chunk.data[0]);
		idx_t kept_count = 0;
		for (idx_t i = 0; i < chunk.size(); i++) {
			if (removed.count(numbers[i]) == 0) {
				kept.set_index(kept_count++, i);
			}
		}
		if (kept_count > 0) {
			chunk.Slice(kept, kept_count);
			rows->Append(chunk);
		}
	}
}

void PlRows::GetLists(Vector &result, idx_t call_count) const {
	vector<list_entry_t> lists(call_count);
	for (auto &chunk : rows->Chunks({0})) {
		auto numbers = FlatVector::GetData<int64_t>(chunk.data[0]);
		for (idx_t i = 0; i < chunk.size(); i++) {
			lists[NumericCast<idx_t>(numbers[i])].length++;
		}
	}
	idx_t size = 0;
	auto entries = FlatVector::GetDataMutable<list_entry_t>(result);
	for (idx_t i = 0; i < call_count; i++) {
		lists[i].offset = size;
		entries[i] = lists[i];
		size += lists[i].length;
	}
	ListVector::Reserve(result, size);
	auto &fields = StructVector::GetEntries(ListVector::GetChildMutable(result));
	for (auto &chunk : rows->Chunks()) {
		auto numbers = FlatVector::GetData<int64_t>(chunk.data[0]);
		for (idx_t start = 0; start < chunk.size();) {
			// the rows of a call often stand together
			auto end = start + 1;
			while (end < chunk.size() && numbers[end] == numbers[start]) {
				end++;
			}
			auto &offset = lists[NumericCast<idx_t>(numbers[start])].offset;
			for (idx_t column = 0; column < fields.size(); column++) {
				VectorOperations::Copy(chunk.data[column + 1], fields[column], end, start, offset);
			}
			offset += end - start;
			start = end;
		}
	}
	ListVector::SetListSize(result, size);
	FlatVector::SetSize(result, count_t(call_count));
}

PlExecutor::PlExecutor(ClientContext &context, const PlProgram &program, idx_t count)
    : PlExecutor(make_uniq<PlHome>(context), program, count) {
}

PlExecutor::PlExecutor(unique_ptr<PlHome> own_home_p, const PlProgram &program, idx_t count)
    : PlExecutor(*own_home_p, program, count, nullptr) {
	own_home = std::move(own_home_p);
}

PlExecutor::PlExecutor(const PlProcedure &procedure, PlCallStack &stack)
    : PlExecutor(procedure.home, *procedure.program, 1, stack) {
}

PlExecutor::PlExecutor(PlHome &home, shared_ptr<PlProgram> program_p, PlCallStack &stack)
    : PlExecutor(home, *program_p, 1, stack) {
	own_program = std::move(program_p);
}

PlExecutor::PlExecutor(PlHome &home, const PlProgram &program, idx_t count, optional_ptr<PlCallStack> stack)
    : home(home), context(home.context), program(program), count(count), types(program.slots), places(count, 0),
      rows(count), states(program.steps.size()), transactions(program.transactions.size()), true_rows(count),
      reserved(BufferManager::GetBufferManager(home.context)), stack(stack) {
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
	if (!program.columns.empty()) {
		returned = make_uniq<PlRows>(context, program.columns);
	}
	for (idx_t i = 0; i < program.tables.size(); i++) {
		auto &table = program.tables[i];
		tables.push_back(table.is_shared ? GetSharedTable(i)
		                                 : make_shared_ptr<PlRows>(context, table.types, table.in_memory));
	}
}

shared_ptr<PlRows> PlExecutor::GetSharedTable(idx_t index) {
	if (stack) {
		if (stack->root.program.identity == program.identity) {
			return stack->root.tables[index];
		}
		for (auto &call : stack->calls) {
			if (call->program.identity == program.identity) {
				return call->tables[index];
			}
		}
	}
	auto &table = program.tables[index];
	return make_shared_ptr<PlRows>(context, table.types, table.in_memory);
}

void PlExecutor::Run() {
	// what the expressions write, as nextval() does. DuckDB takes a COMMIT of a write that it was not told about for a
	// broken database, and closes it
	StartWrites(program.properties);
	RunCalls();
}

void PlExecutor::RunCalls() {
	reference<PlExecutor> top(*this);
	optional<ErrorData> error;
	while (true) {
		if (top.get().RunSteps(error)) {
			top = *stack->calls.back();
			continue;
		}
		// it has ended or failed. An error goes down the calls until a handler takes it
		do {
			if (RefersToSameObject(top.get(), *this)) {
				if (error) {
					error->Throw();
				}
				return;
			}
			auto callee = std::move(stack->calls.back());
			stack->calls.pop_back();
			top = stack->calls.empty() ? *this : *stack->calls.back();
			if (!error) {
				top.get().EndCall(*callee, error);
			}
			if (error && top.get().Handle(*error)) {
				error.reset();
			}
		} while (error);
	}
}

void PlExecutor::CountMemory(idx_t slot, const Vector &variable) {
	if (sizes.empty()) {
		// a parameter: the first step counts it with the others
		return;
	}
	auto size = variable.GetAllocationSize();
	if (size != sizes[slot]) {
		reserved.Resize(reserved.GetSize() - sizes[slot] + size);
		sizes[slot] = size;
	}
}

bool PlExecutor::RunSteps(optional<ErrorData> &error) {
	if (sizes.empty()) {
		sizes.resize(types.size(), 0);
		try {
			for (idx_t slot = 0; slot < sizes.size(); slot++) {
				CountMemory(slot, frame.data[slot]);
			}
		} catch (std::exception &ex) {
			error = ErrorData(ex);
			return false;
		}
	}
	while (TakeStep()) {
		auto &step = program.steps[current];
		TryStep(step, error);
		if (error && row_count > 1 && IsGuarded() && CanBeCaught(*error)) {
			RunOneByOne(step, error);
		}
		if (error) {
			if (!Handle(*error)) {
				return false;
			}
			error.reset();
			continue;
		}
		if (step.type == PlStepType::CALL || step.type == PlStepType::EXECUTE) {
			return true;
		}
		if (is_stopping && returned->Count() >= STANDARD_VECTOR_SIZE) {
			return false;
		}
	}
	has_ended = true;
	return false;
}

void PlExecutor::TryStep(const PlStep &step, optional<ErrorData> &error) {
	try {
		Execute(step);
	} catch (std::exception &ex) {
		error = ErrorAtPlace(ex, program.steps[current].location, program.body, program.name);
	}
	// the current step is a leaf when a step of another extension ran it
	if (error && CanBeCaught(*error) && IsGuardedAnywhere() && HasChangedData(program.steps[current], *error)) {
		error = MarkFailedWrite(*error);
	}
}

void PlExecutor::RunOneByOne(const PlStep &step, optional<ErrorData> &error) {
	error.reset();
	vector<idx_t> taken;
	for (idx_t i = 0; i < row_count; i++) {
		// a FETCH has sent on those that are at the end
		if (places[rows.get_index(i)] == current) {
			taken.push_back(rows.get_index(i));
		}
	}
	is_split = true;
	row_count = 1;
	for (auto row : taken) {
		PlConnection::ForgetError(context);
		rows.set_index(0, row);
		// a step may find that no row is left for it
		row_count = 1;
		TryStep(step, error);
		if (error) {
			row_count = 1;
			if (!Handle(*error)) {
				break;
			}
			error.reset();
		}
	}
	is_split = false;
}

bool PlExecutor::IsGuarded() const {
	return std::any_of(program.tries.begin(), program.tries.end(),
	                   [&](const PlTry &guard) { return current >= guard.first && current < guard.last; });
}

bool PlExecutor::IsGuardedAnywhere() const {
	if (!stack) {
		return IsGuarded();
	}
	return stack->root.IsGuarded() || std::any_of(stack->calls.begin(), stack->calls.end(),
	                                              [](const unique_ptr<PlExecutor> &call) { return call->IsGuarded(); });
}

bool PlExecutor::Handle(ErrorData &error) {
	if (!CanBeCaught(error)) {
		return false;
	}
	auto state = GetSqlState(error);
	for (idx_t index = program.tries.size(); index > 0; index--) {
		auto &guard = program.tries[index - 1];
		if (current < guard.first || current >= guard.last) {
			continue;
		}
		auto handler = std::find_if(guard.handlers.begin(), guard.handlers.end(), [&](const PlCatch &candidate) {
			return std::any_of(candidate.conditions.begin(), candidate.conditions.end(),
			                   [&](const string &condition) { return MatchesSqlState(condition, state); });
		});
		if (handler == guard.handlers.end()) {
			continue;
		}
		if (IsFailedWrite(error)) {
			error = AddWriteHint(error);
			return false;
		}
		PlConnection::ForgetError(context);
		auto message = GetPlMessage(error);
		Vector states(LogicalType::VARCHAR, count);
		Vector messages(LogicalType::VARCHAR, count);
		auto &errors = handled[index - 1];
		errors.resize(count);
		for (idx_t i = 0; i < row_count; i++) {
			states.SetValue(i, Value(state));
			messages.SetValue(i, Value(message));
			errors[rows.get_index(i)] = error;
			places[rows.get_index(i)] = handler->target;
		}
		FlatVector::SetSize(states, count_t(row_count));
		FlatVector::SetSize(messages, count_t(row_count));
		Store(guard.state_slot, states);
		Store(guard.message_slot, messages);
		// a handler further out does not see those of the blocks in between
		UndoTransactions(handler->target);
		return true;
	}
	return false;
}

bool PlExecutor::HasChangedData(const PlStep &step, const ErrorData &error) {
	auto &state = states[current];
	if ((!step.statement && !step.dynamic) || !state || !state->changes_data || state->progress == Progress::NONE) {
		return false;
	}
	if (state->progress == Progress::RUNNING) {
		return true;
	}
	// DuckDB does not tell whether it failed to plan the statement or to run it. So it is planned once more
	PlConnection::ForgetError(context);
	auto row = rows.get_index(0);
	auto parameters = GetParameters(step, row);
	optional<ErrorData> again;
	try {
		auto statement = state->statement->Copy();
		AddTables(step, *statement, row);
		auto explain = make_uniq<ExplainStatement>(std::move(statement));
		explain->named_param_map = state->statement->named_param_map;
		auto stream = GetConnection().Start(std::move(explain), parameters);
		while (PlConnection::Fetch(*stream)) {
		}
	} catch (std::exception &ex) {
		again = ErrorData(ex);
	}
	return !again || again->Type() != error.Type() || WithoutPlace(again->RawMessage()) != GetPlMessage(error);
}

void PlExecutor::Fetch(DataChunk &result) {
	D_ASSERT(count == 1 && program.is_function && returned);
	is_stopping = true;
	while (true) {
		returned->Scan(result);
		if (result.size() > 0) {
			return;
		}
		returned->Clear();
		if (has_ended) {
			return;
		}
		RunCalls();
	}
}

void PlExecutor::GetLists(Vector &result) const {
	returned->GetLists(result, count);
}

unique_ptr<PlRows> PlExecutor::TakeRows() {
	return std::move(returned);
}

bool PlExecutor::TakeStep() {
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
		return FetchTurn(step);
	case PlStepType::CLOSE:
		return Close(step);
	case PlStepType::JUMP:
	case PlStepType::JUMP_WHEN:
	case PlStepType::JUMP_UNLESS:
		return Jump(step);
	case PlStepType::CALL:
		return Call(step);
	case PlStepType::EXECUTE:
		return CallText(step);
	case PlStepType::FOREIGN:
		return RunForeign(step);
	case PlStepType::ADD_ROW:
		return AddRow(step);
	case PlStepType::ADD_ROWS:
		return AddQueryRows(step);
	case PlStepType::CLEAR_TABLE:
		tables[step.table.GetIndex()]->Remove(rows, row_count);
		return Advance();
	case PlStepType::BEGIN_TRANSACTION:
		return BeginTransaction(step);
	case PlStepType::AT_TRANSACTION:
		return RunAt(step);
	case PlStepType::WHOLE_TRANSACTION:
		return RunWhole(step);
	case PlStepType::COMMIT_TRANSACTION:
		return CommitTransaction(step);
	case PlStepType::ROLLBACK_TRANSACTION:
		transactions[step.transaction].reset();
		return Advance();
	case PlStepType::END_TRANSACTION:
		EndTransactions(current + 1);
		return Advance();
	case PlStepType::RAISE:
		Raise(step);
	case PlStepType::RAISE_AGAIN:
		// one row is enough to fail
		handled[step.guard][rows.get_index(0)].Throw();
	}
	throw InternalException("plducksql: unknown step");
}

PlExecutor::StepState &PlExecutor::GetState(const PlStep &step) {
	auto &state = states[current];
	if (!state) {
		state = make_uniq<StepState>();
		state->executor = make_uniq<ExpressionExecutor>(context);
		CheckTableNames(step);
		vector<LogicalType> result_types;
		StatementProperties properties;
		for (idx_t i = 0; i < step.expressions.size(); i++) {
			reference<const unique_ptr<Expression>> expression = step.expressions[i];
			if (step.unbound[i]) {
				auto type = step.is_record                     ? LogicalType(LogicalTypeId::INVALID)
				            : step.type == PlStepType::ASSIGN  ? types[step.slot]
				            : step.type == PlStepType::RAISE   ? LogicalType::VARCHAR
				            : step.type == PlStepType::ADD_ROW ? GetRowTypes(step)[i]
				                                               : LogicalType::BOOLEAN;
				state->bound.push_back(
				    BindPlExpression(context, step.unbound[i]->Copy(), type, step.visible, types, properties));
				expression = state->bound.back();
			}
			state->executor->AddExpression(*expression.get());
			result_types.push_back(expression.get()->GetReturnType());
		}
		StartWrites(properties);
		if (!result_types.empty()) {
			state->result.Initialize(context, result_types, count);
		}
	}
	return *state;
}

void PlExecutor::StartWrites(const StatementProperties &properties) {
	if (program.is_function && !properties.modified_databases.empty()) {
		throw BinderException("a function only reads, it cannot call nextval or another function that writes");
	}
	for (auto &entry : properties.modified_databases) {
		auto database = DatabaseManager::Get(context).GetDatabase(context, entry.first);
		if (!database || database->IsReadOnly()) {
			throw InvalidInputException("cannot write to the database %s", entry.first.GetIdentifierName());
		}
		MetaTransaction::Get(context).ModifyDatabase(*database, entry.second.modifications);
	}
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
		CopyTaken(value, fresh);
		// the old value stays when the new one does not fit
		CountMemory(slot, fresh);
		variable.Reference(fresh);
		return;
	}
	CopyTaken(value, variable);
}

void PlExecutor::CopyTaken(Vector &value, Vector &variable) const {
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
	if (states[current]) {
		return *states[current];
	}
	// kept only when it is complete: a handler may catch the error, and the step be reached again
	auto state = make_uniq<StepState>();
	if (step.statement) {
		vector<PlQueryVariable> variables;
		for (auto &variable : step.visible) {
			variables.push_back({variable.name, types[variable.slot], variable.label});
		}
		SetStatement(*state, std::move(variables), *step.statement);
	}
	if (step.type == PlStepType::RUN) {
		vector<LogicalType> result_types;
		for (auto target : step.targets) {
			result_types.push_back(types[target]);
		}
		if (!result_types.empty()) {
			state->result.Initialize(context, result_types, count);
		}
	}
	states[current] = std::move(state);
	return *states[current];
}

void PlExecutor::SetStatement(StepState &state, vector<PlQueryVariable> variables, const SQLStatement &source) const {
	state.variables = std::move(variables);
	state.statement = source.Copy();
	auto marked = MarkVariables(*state.statement, state.variables);
	state.writes = marked.writes;
	state.used = std::move(marked.used);
	state.is_checked = false;
	auto is_export =
	    state.statement->type == StatementType::COPY_STATEMENT && !state.statement->Cast<CopyStatement>().info->is_from;
	state.changes_data = is_export ? marked.has_inner_write : marked.writes;
}

static const PlDynamicStep &GetDynamic(const PlStep &step) {
	if (!step.dynamic) {
		throw InternalException("plducksql: EXECUTE without a text");
	}
	return *step.dynamic;
}

PlSignature PlExecutor::ReadText(const PlStep &step, string &text, vector<Value> &values) const {
	D_ASSERT(count == 1);
	auto &dynamic = GetDynamic(step);
	auto given = frame.data[dynamic.text_slot].GetValue(0);
	if (given.IsNull()) {
		MakePlError("the text of EXECUTE is NULL", "22004").Throw();
	}
	text = StringValue::Get(given);
	PlSignature result;
	result.is_text = true;
	result.only_reads = program.is_function;
	result.no_parallel = program.no_parallel;
	if (dynamic.values_slot.IsValid()) {
		auto row = frame.data[dynamic.values_slot.GetIndex()].GetValue(0);
		auto &fields = StructValue::GetChildren(row);
		for (idx_t i = 0; i < fields.size(); i++) {
			vector<Identifier> names {Identifier("$" + to_string(i + 1))};
			if (!dynamic.names[i].empty()) {
				names.emplace_back("$" + dynamic.names[i].GetIdentifierName());
				names.push_back(dynamic.names[i]);
			}
			for (auto &name : names) {
				result.parameters.push_back({name, fields[i].type(), PlParameterMode::IN});
				values.push_back(fields[i]);
			}
		}
	}
	for (auto &output : dynamic.outputs) {
		result.parameters.push_back({output.first, types[output.second], PlParameterMode::OUT});
	}
	return result;
}

unique_ptr<PlBlock> PlExecutor::ReadBlock(const PlStep &step, const string &text, const PlSignature &signature) const {
	auto &platform = GetDynamic(step).platform;
	if (platform) {
		platform->CheckText(text);
	}
	auto block = ParsePlFunctionBody(context, text, signature);
	if (platform) {
		// what was checked is what runs: the text is not read again
		CheckPlBlock(*block, text, platform, signature);
	}
	return block;
}

void PlExecutor::SetText(const PlStep &step, StepState &state) const {
	state.values.clear();
	auto signature = ReadText(step, state.text, state.values);
	auto block = ReadBlock(step, state.text, signature);
	MarkPlNames(*block, state.text, signature);
	auto is_query = block->statements.size() == 1 && block->statements[0]->type == PlNodeType::SQL;
	if (is_query) {
		state.query = std::move(block->statements[0]->Cast<PlSql>().statement);
	}
	if (!is_query || state.query->type != StatementType::SELECT_STATEMENT) {
		throw BinderException("the text of EXECUTE has to be a single query here: only EXECUTE as a statement of its "
		                      "own takes something else");
	}
	vector<PlQueryVariable> variables;
	for (auto &parameter : signature.parameters) {
		variables.push_back({parameter.name, parameter.type, Identifier()});
	}
	optional<ErrorData> error;
	try {
		SetStatement(state, std::move(variables), *state.query);
	} catch (std::exception &ex) {
		error = ErrorAtPlace(ex, QueryLocation(0, 0), state.text, Identifier());
	}
	if (error) {
		error->Throw();
	}
	if (program.is_function && state.writes) {
		throw BinderException("a function only reads: a statement that writes needs a procedure");
	}
}

Value PlExecutor::GetVariable(const PlStep &step, const StepState &state, idx_t index, idx_t row) const {
	return step.dynamic ? state.values[index] : frame.data[step.visible[index].slot].GetValue(row);
}

identifier_map_t<BoundParameterData> PlExecutor::GetParameters(const PlStep &step, idx_t row) {
	identifier_map_t<BoundParameterData> parameters;
	auto &state = GetQueryState(step);
	for (auto &used : state.used) {
		// a record may have another type than when the statement was marked
		auto value = GetVariable(step, state, used.index, row);
		auto type = value.type();
		parameters.emplace(used.parameter, BoundParameterData(std::move(value), type));
	}
	return parameters;
}

PlConnection &PlExecutor::GetConnection() {
	if (home.connections.empty()) {
		home.connections.push_back(make_uniq<PlConnection>(context));
	}
	return *home.connections.back();
}

unique_ptr<PlStream> PlExecutor::StartQuery(const PlStep &step, idx_t row) {
	auto &state = GetQueryState(step);
	if (state.started) {
		return std::move(state.started);
	}
	state.progress = Progress::NONE;
	if (step.dynamic) {
		SetText(step, state);
	}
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
	AddTables(step, *statement, row);
	query_count++;
	state.progress = Progress::SUBMITTED;
	auto stream = connection.Start(std::move(statement), parameters, state.text);
	state.progress = Progress::RUNNING;
	state.changes_data = state.changes_data || !stream->GetStatementProperties().modified_databases.empty();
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
		ForgetChecks();
		if (stack) {
			stack->root.ForgetChecks();
			for (auto &call : stack->calls) {
				call->ForgetChecks();
			}
		}
		return nullptr;
	default:
		return nullptr;
	}
	if (state.used.empty() || DatabaseManager::Get(context).GetRemoteCatalogCount() == 0) {
		return nullptr;
	}
	vector<Value> values(state.variables.size());
	for (auto &used : state.used) {
		values[used.index] = GetVariable(step, state, used.index, row);
	}
	auto result = (step.dynamic ? state.query : step.statement)->Copy();
	try {
		MarkVariables(*result, state.variables, values);
	} catch (const NotImplementedException &) {
		return nullptr;
	}
	if (!state.is_checked) {
		// a value has no name that could be a column too: DuckDB binds the variables once, without running anything
		auto checked = state.statement->Copy();
		AddTables(step, *checked, row);
		auto explain = make_uniq<ExplainStatement>(std::move(checked));
		explain->named_param_map = state.statement->named_param_map;
		auto stream = home.connections.back()->Start(std::move(explain), parameters, state.text);
		while (PlConnection::Fetch(*stream)) {
		}
		state.is_checked = true;
	}
	return result;
}

void PlExecutor::ForgetChecks() {
	for (auto &state : states) {
		if (state) {
			state->is_checked = false;
			// a view or a macro may be another one now
			state->only_reads.reset();
		}
	}
}

void PlExecutor::FinishStreams(optional_ptr<PlRows> table) {
	if (!stack) {
		return FinishOwnStreams(table);
	}
	stack->root.FinishOwnStreams(table);
	for (auto &call : stack->calls) {
		call->FinishOwnStreams(table);
	}
}

void PlExecutor::FinishOwnStreams(optional_ptr<PlRows> table) {
	for (auto &entry : cursors) {
		auto open = entry.first;
		bool is_read = !table;
		for (auto index : program.steps[open].tables) {
			is_read = is_read || tables[index].get() == table.get();
		}
		if (program.steps[open].is_counter || !is_read) {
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
			home.connections.push_back(std::move(cursor->connection));
		}
	}
}

void PlExecutor::ReadAhead(PlCursor &cursor, PlStream &stream) {
	cursor.rows = make_uniq<ColumnDataCollection>(BufferManager::GetBufferManager(context), stream.GetTypes());
	while (auto chunk = PlConnection::Fetch(stream)) {
		cursor.rows->Append(*chunk);
	}
}

void PlExecutor::CloseCursor(unique_ptr<PlCursor> &cursor) {
	if (cursor && cursor->stream) {
		cursor->stream.reset();
		home.connections.push_back(std::move(cursor->connection));
	}
	cursor.reset();
}

bool PlExecutor::CanBatch(const PlStep &step) {
	auto &state = GetQueryState(step);
	if (step.dynamic || batch_rows == 0 || row_count < MaxValue<idx_t>(batch_rows, 2) || state.writes ||
	    state.statement->type != StatementType::SELECT_STATEMENT) {
		return false;
	}
	if (!state.can_batch) {
		state.can_batch = false;
		ErrorData error;
		try {
			auto statement = state.statement->Copy();
			AddTables(step, *statement, rows.get_index(0));
			state.look =
			    LookAtQuery(GetConnection().GetContext(), std::move(statement), GetParameters(step, rows.get_index(0)));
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
		                  (step.is_record || step.targets.empty() || state.look.types.size() == step.targets.size()) &&
		                  (step.type != PlStepType::ADD_ROWS || state.look.types.size() == GetColumnCount(step));
	}
	return *state.can_batch;
}

bool PlExecutor::RunBatch(const PlStep &step, DataChunk &columns, vector<int64_t> &counts, optional_ptr<PlRows> found) {
	if (!CanBatch(step)) {
		return false;
	}
	auto &state = *states[current];
	ErrorData error;
	try {
		if (found) {
			CollectFromBatch(step, *found, counts);
		} else {
			FillFromBatch(step, columns, counts);
		}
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
		if (found) {
			found->Clear();
		}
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

static void CallNumbers(const SelectionVector &rows, idx_t row_count, Vector &result) {
	auto data = FlatVector::GetDataMutable<int64_t>(result);
	for (idx_t i = 0; i < row_count; i++) {
		data[i] = NumericCast<int64_t>(rows.get_index(i));
	}
	FlatVector::SetSize(result, count_t(row_count));
}

unique_ptr<PlStream> PlExecutor::StartBatch(const PlStep &step) {
	auto &state = *states[current];
	auto query = step.statement->Copy();
	auto used = MarkVariables(*query, state.variables, nullptr, Identifier(PL_BATCH)).used;
	query->named_param_map.clear();
	vector<LogicalType> batch_types {LogicalType::BIGINT};
	vector<Identifier> names;
	for (auto &variable : used) {
		batch_types.push_back(types[step.visible[variable.index].slot]);
		names.push_back(variable.parameter);
	}
	auto call_column = batch_types.size();
	if (!step.tables.empty()) {
		const Identifier call("0_call");
		batch_types.push_back(LogicalType::BIGINT);
		names.push_back(call);
		AddTables(step, *query, ColumnRefExpression(call, Identifier(PL_BATCH)));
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
	if (!step.tables.empty()) {
		CallNumbers(rows, row_count, batch.data[call_column]);
	}
	batch.SetChildCardinality(row_count);
	auto collection = make_uniq<ColumnDataCollection>(context, batch_types);
	collection->Append(batch);

	identifier_map_t<BoundParameterData> no_parameters;
	query_count++;
	return GetConnection().Start(
	    MakeBatchQuery(unique_ptr_cast<SQLStatement, SelectStatement>(std::move(query)), std::move(collection), names),
	    no_parameters);
}

void PlExecutor::FillFromBatch(const PlStep &step, DataChunk &columns, vector<int64_t> &counts) {
	auto &state = *states[current];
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
	auto stream = StartBatch(step);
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

//===--------------------------------------------------------------------===//
// A step of another extension
//===--------------------------------------------------------------------===//
class StepFrame : public PlFrame {
public:
	StepFrame(PlExecutor &executor, const PlStep &step) : executor(executor), step(step) {
	}

	ClientContext &GetContext() override {
		return executor.context;
	}
	LogicalType GetType(const Identifier &variable) override {
		return executor.types[Find(variable).slot];
	}
	Value Get(const Identifier &variable) override {
		auto slot = Find(variable).slot;
		if (executor.row_count != 1) {
			throw InvalidInputException("a step of another extension reads one value of \"%s\" where there are %llu",
			                            variable.GetIdentifierName(), executor.row_count);
		}
		return executor.frame.data[slot].GetValue(executor.rows.get_index(0));
	}
	void Set(const Identifier &variable, const Value &value) override {
		Vector values(value, count_t(executor.row_count));
		SetAll(variable, values);
	}
	idx_t RowCount() const override {
		return executor.row_count;
	}
	Vector GetAll(const Identifier &variable) override {
		auto slot = Find(variable).slot;
		Vector result(executor.types[slot], executor.row_count);
		for (idx_t i = 0; i < executor.row_count; i++) {
			auto row = executor.rows.get_index(i);
			VectorOperations::Copy(executor.frame.data[slot], result, row + 1, row, i);
		}
		FlatVector::SetSize(result, count_t(executor.row_count));
		return result;
	}
	void SetAll(const Identifier &variable, Vector &values) override {
		auto &found = Find(variable);
		if (found.is_record) {
			CheckRecordType(values.GetType());
			executor.SetType(found.slot, values.GetType());
		}
		Vector changed(executor.types[found.slot], executor.row_count);
		VectorOperations::Cast(executor.context, values, changed, executor.row_count);
		changed.Flatten();
		executor.Store(found.slot, changed);
	}
	idx_t LeafCount() const override {
		return step.leaves.size();
	}
	void Run(idx_t leaf) override {
		executor.RunLeaf(step, CheckLeaf(leaf));
	}
	void RunTogether(const vector<idx_t> &leaves) override {
		for (auto leaf : leaves) {
			CheckLeaf(leaf);
		}
		executor.RunLeaves(step, leaves);
	}

private:
	const PlVisibleVariable &Find(const Identifier &name) const {
		for (auto &variable : step.visible) {
			if (variable.name == name) {
				return variable;
			}
		}
		throw InvalidInputException("a step of another extension uses \"%s\", which is no variable here",
		                            name.GetIdentifierName());
	}
	idx_t CheckLeaf(idx_t leaf) const {
		if (leaf >= step.leaves.size()) {
			throw InvalidInputException("a step of another extension runs leaf %llu of %llu", leaf + 1,
			                            step.leaves.size());
		}
		return leaf;
	}

	PlExecutor &executor;
	const PlStep &step;
};

void PlExecutor::RunForeign(const PlStep &step) {
	StepFrame step_frame(*this, step);
	step.foreign->Run(step_frame);
	for (idx_t i = 0; i < row_count; i++) {
		places[rows.get_index(i)] = step.target;
	}
}

static idx_t GetLeafEnd(const PlStep &step, idx_t leaf) {
	return leaf + 1 < step.leaves.size() ? step.leaves[leaf + 1] : step.target;
}

void PlExecutor::RunLeaf(const PlStep &step, idx_t leaf) {
	auto place = current;
	for (current = step.leaves[leaf]; current < GetLeafEnd(step, leaf); current++) {
		Execute(program.steps[current]);
	}
	// after an error it stays at the step that failed
	current = place;
}

void PlExecutor::RunLeaves(const PlStep &step, const vector<idx_t> &leaves) {
	Value limit;
	if (count == 1 && !program.no_parallel && context.TryGetCurrentSetting(Identifier(PL_PARALLEL_SETTING), limit) &&
	    !limit.IsNull() && UBigIntValue::Get(limit) > 1) {
		return RunLeavesTogether(step, leaves, UBigIntValue::Get(limit));
	}
	for (auto leaf : leaves) {
		RunLeaf(step, leaf);
	}
}

bool PlExecutor::CanStart(const PlStep &step, idx_t leaf, const vector<idx_t> &running) {
	auto index = step.leaves[leaf];
	auto &query = program.steps[index];
	if (GetLeafEnd(step, leaf) != index + 1 || !query.statement ||
	    (query.type != PlStepType::RUN && query.type != PlStepType::ADD_ROWS) || UsesOtherDatabases()) {
		return false;
	}
	auto place = current;
	current = index;
	auto &state = GetQueryState(query);
	current = place;
	if (!state.only_reads) {
		state.only_reads = OnlyReads(context, *query.statement);
	}
	if (!*state.only_reads) {
		return false;
	}
	for (auto other : running) {
		if (other == leaf) {
			return false;
		}
		auto &before = program.steps[step.leaves[other]];
		for (auto &used : state.used) {
			auto slot = query.visible[used.index].slot;
			if (std::find(before.targets.begin(), before.targets.end(), slot) != before.targets.end() ||
			    slot == program.found_slot || slot == program.row_count_slot) {
				return false;
			}
		}
		if (before.table.IsValid() &&
		    std::find(query.tables.begin(), query.tables.end(), before.table.GetIndex()) != query.tables.end()) {
			return false;
		}
	}
	return true;
}

void PlExecutor::StartLeaf(const PlStep &step, idx_t leaf) {
	auto place = current;
	current = step.leaves[leaf];
	auto stream = StartQuery(program.steps[current], 0);
	auto &state = *states[current];
	state.started = std::move(stream);
	state.connection = std::move(home.connections.back());
	home.connections.pop_back();
	// from here on DuckDB's threads work on it. An error comes back when the rows are read
	state.started->Poll();
	current = place;
}

void PlExecutor::EndLeaf(const PlStep &step, idx_t leaf) {
	auto &state = *states[step.leaves[leaf]];
	state.started.reset();
	if (state.connection) {
		home.connections.push_back(std::move(state.connection));
	}
}

void PlExecutor::RunLeavesTogether(const PlStep &step, const vector<idx_t> &leaves, idx_t limit) {
	// those between done and next run. Their results are taken in the order of the leaves
	auto place = current;
	idx_t done = 0;
	idx_t next = 0;
	vector<idx_t> running;
	optional<ErrorData> error;
	try {
		for (; done < leaves.size(); done++) {
			while (next < leaves.size() && running.size() < limit && CanStart(step, leaves[next], running)) {
				running.push_back(leaves[next]);
				StartLeaf(step, leaves[next]);
				next++;
			}
			RunLeaf(step, leaves[done]);
			if (next == done) {
				next++;
				continue;
			}
			EndLeaf(step, leaves[done]);
			running.erase_at(0);
		}
		return;
	} catch (std::exception &ex) {
		error = ErrorData(ex);
	}
	for (auto leaf : running) {
		EndLeaf(step, leaf);
	}
	auto is_alone = running.empty() || (running.size() == 1 && current == step.leaves[running[0]]);
	// a query that starts after another one has failed finds the transaction aborted: the error itself is still to come
	if (is_alone || (!CanBeCaught(*error) && !PlConnection::IsAborted(*error))) {
		error->Throw();
	}
	// one that fails stops the others, and which one that is depends on the moment. All that ran only read: one by one
	// they give the answer, or the error, that the order of the text gives
	PlConnection::ForgetError(context);
	current = place;
	for (; done < leaves.size(); done++) {
		RunLeaf(step, leaves[done]);
	}
}

void PlExecutor::AddRow(const PlStep &step) {
	auto &state = GetState(step);
	state.result.Reset();
	state.executor->Execute(GetInput(), state.result);
	Vector numbers(LogicalType::BIGINT, row_count);
	CallNumbers(rows, row_count, numbers);
	if (step.table.IsValid()) {
		auto &table = *tables[step.table.GetIndex()];
		FinishStreams(table);
		table.Append(context, numbers, state.result.data, row_count);
		StoreCounts(vector<int64_t>(row_count, 1));
	} else {
		returned->Append(context, numbers, state.result.data, row_count);
	}
	Advance();
}

void PlExecutor::CollectFromBatch(const PlStep &step, PlRows &found, vector<int64_t> &counts) {
	counts.assign(row_count, 0);
	auto stream = StartBatch(step);
	SelectionVector hits(STANDARD_VECTOR_SIZE);
	while (auto chunk = PlConnection::Fetch(*stream)) {
		chunk->Flatten();
		auto row_numbers = FlatVector::GetData<int64_t>(chunk->data[0]);
		Vector numbers(LogicalType::BIGINT, STANDARD_VECTOR_SIZE);
		auto data = FlatVector::GetDataMutable<int64_t>(numbers);
		idx_t hit_count = 0;
		for (idx_t i = 0; i < chunk->size(); i++) {
			// NULL when the join found none
			if (FlatVector::IsNull(chunk->data[1], i)) {
				continue;
			}
			auto row = NumericCast<idx_t>(row_numbers[i]);
			counts[row]++;
			data[hit_count] = NumericCast<int64_t>(rows.get_index(row));
			hits.set_index(hit_count++, i);
		}
		if (hit_count == 0) {
			continue;
		}
		FlatVector::SetSize(numbers, count_t(hit_count));
		vector<Vector> values;
		for (idx_t column = 2; column < chunk->ColumnCount(); column++) {
			values.emplace_back(chunk->data[column], hits, hit_count);
		}
		Collect(step, found, numbers, values, hit_count);
	}
}

const vector<LogicalType> &PlExecutor::GetRowTypes(const PlStep &step) const {
	return step.table.IsValid() ? program.tables[step.table.GetIndex()].types : program.columns;
}

idx_t PlExecutor::GetColumnCount(const PlStep &step) const {
	if (step.columns.empty()) {
		return GetRowTypes(step).size();
	}
	return NumericCast<idx_t>(std::count_if(step.columns.begin(), step.columns.end(),
	                                        [](const optional_idx &column) { return column.IsValid(); }));
}

void PlExecutor::Collect(const PlStep &step, PlRows &found, Vector &numbers, vector<Vector> &values,
                         idx_t value_count) {
	if (step.columns.empty()) {
		return found.Append(context, numbers, values, value_count);
	}
	vector<Vector> arranged;
	auto &row_types = GetRowTypes(step);
	for (idx_t i = 0; i < row_types.size(); i++) {
		if (step.columns[i].IsValid()) {
			arranged.emplace_back(Vector::Ref(values[step.columns[i].GetIndex()]));
		} else {
			arranged.emplace_back(Value(row_types[i]), count_t(value_count));
		}
	}
	found.Append(context, numbers, arranged, value_count);
}

void PlExecutor::CollectRows(const PlStep &step, PlRows &found, DataChunk &chunk, idx_t row) {
	if (chunk.size() > 0) {
		Vector number(Value::BIGINT(NumericCast<int64_t>(row)), count_t(chunk.size()));
		Collect(step, found, number, chunk.data, chunk.size());
	}
}

void PlExecutor::AddFound(const PlStep &step, PlRows &found) {
	if (!step.table.IsValid()) {
		return returned->Append(found);
	}
	auto &table = *tables[step.table.GetIndex()];
	FinishStreams(table);
	if (step.replaces) {
		// the old rows stay when the new ones do not fit
		table.Reserve(found.GetCollection()->SizeInBytes());
		table.Remove(rows, row_count);
	}
	table.Append(found);
}

void PlExecutor::CheckTableNames(const PlStep &step) {
	for (auto index : step.named_tables) {
		auto &name = program.tables[index].name;
		if (Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, QualifiedName(name)),
		                      OnEntryNotFound::RETURN_NULL)) {
			throw BinderException(
			    "\"%s\" is both a table variable and a table of the database: rename the variable, or "
			    "write the table with its schema",
			    name.GetIdentifierName());
		}
	}
}

void PlExecutor::AddTables(const PlStep &step, SQLStatement &statement, const ParsedExpression &call) {
	CheckTableNames(step);
	for (auto index : step.tables) {
		AddPlTable(statement, program.tables[index], tables[index]->GetCollection(), call.Copy());
	}
}

void PlExecutor::AddTables(const PlStep &step, SQLStatement &statement, idx_t row) {
	AddTables(step, statement, *ConstantExpression::FromValue(Value::BIGINT(NumericCast<int64_t>(row))));
}

void PlExecutor::AddQueryRows(const PlStep &step) {
	vector<int64_t> counts;
	// rows that have left cannot be taken back when the query fails under a handler
	if (is_stopping && !step.table.IsValid() && !IsGuarded()) {
		if (ReturnChunk(step)) {
			// stays at this step
			return;
		}
		counts.push_back(states[current]->rows_given);
	} else {
		DataChunk no_columns;
		// not at once to where they go: the query may read that table variable, and a batch that fails halfway starts
		// again one by one
		PlRows found(context, GetRowTypes(step));
		if (!RunBatch(step, no_columns, counts, found)) {
			for (idx_t i = 0; i < row_count; i++) {
				auto row = rows.get_index(i);
				auto stream = StartQuery(step, row);
				CheckColumns(step, stream->ColumnCount(), "the query");
				counts.push_back(0);
				while (auto chunk = PlConnection::Fetch(*stream)) {
					counts.back() += NumericCast<int64_t>(chunk->size());
					CollectRows(step, found, *chunk, row);
				}
			}
		}
		AddFound(step, found);
	}
	StoreCounts(counts);
	Advance();
}

void PlExecutor::CheckColumns(const PlStep &step, idx_t column_count, const char *source) const {
	auto expected = GetColumnCount(step);
	if (column_count == expected) {
		return;
	}
	if (step.table.IsValid()) {
		throw BinderException("%s gives %llu columns for %llu of the table variable \"%s\"", source, column_count,
		                      expected, program.tables[step.table.GetIndex()].name.GetIdentifierName());
	}
	throw BinderException("%s gives %llu columns, RETURNS TABLE has %llu", source, column_count, expected);
}

bool PlExecutor::ReturnChunk(const PlStep &step) {
	auto &state = GetQueryState(step);
	if (!state.stream) {
		state.stream = StartQuery(step, 0);
		CheckColumns(step, state.stream->ColumnCount(), "the query");
		state.connection = std::move(home.connections.back());
		home.connections.pop_back();
		state.rows_given = 0;
	}
	// an attached database may allow one query at a time, and what the caller does with the rows may be another one
	auto to_end = UsesOtherDatabases();
	do {
		auto chunk = PlConnection::Fetch(*state.stream);
		if (!chunk) {
			state.stream.reset();
			home.connections.push_back(std::move(state.connection));
			return false;
		}
		state.rows_given += NumericCast<int64_t>(chunk->size());
		CollectRows(step, *returned, *chunk, 0);
	} while (to_end);
	return true;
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
				MakePlLimit("the query gives a record other columns for other rows").Throw();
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
	// not OpenedTransactions(): a query that is still open may add one to that list at this moment, on another thread
	auto &transaction = MetaTransaction::Get(context);
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		if (!database->GetCatalog().IsDuckCatalog() && transaction.TryGetTransaction(*database)) {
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
		// with NO_PARALLEL the query is not to go on while the loop runs
		auto can_stream =
		    step.is_counter || (row_count == 1 && !is_split && !program.no_parallel && !UsesOtherDatabases());
		if (can_stream && !step.materialize && stream->GetStatementProperties().modified_databases.empty()) {
			cursor->stream = std::move(stream);
			cursor->connection = std::move(home.connections.back());
			home.connections.pop_back();
		} else {
			ReadAhead(*cursor, *stream);
		}
		loops[row] = std::move(cursor);
	}
	Advance();
}

void PlExecutor::FetchTurn(const PlStep &step) {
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
		if (!cursor.is_waiting && !cursor.Next()) {
			places[row] = step.target;
			continue;
		}
		cursor.is_waiting = true;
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
	for (idx_t i = 0; i < row_count; i++) {
		auto &cursor = *loops[rows.get_index(i)];
		cursor.is_waiting = false;
		cursor.turns++;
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
				MakePlLimit("the query of a FOR gives other types to other rows").Throw();
			}
		}
	}
	idx_t taken = 0;
	for (idx_t row = 0; row < count; row++) {
		if (taken < row_count && rows.get_index(taken) == row) {
			taken++;
		} else if (!FlatVector::IsNull(frame.data[slot], row)) {
			MakePlLimit("a record gets other columns while other rows still use it").Throw();
		}
	}
	Vector column(type, count);
	for (idx_t row = 0; row < count; row++) {
		FlatVector::SetNull(column, row, true);
	}
	FlatVector::SetSize(column, count_t(count));
	// before anything changes: it may fail
	CountMemory(slot, column);
	types[slot] = type;
	DataChunk fresh;
	fresh.InitializeEmpty(types);
	for (idx_t i = 0; i < types.size(); i++) {
		fresh.data[i].Reference(i == slot ? column : frame.data[i]);
	}
	fresh.SetChildCardinality(count);
	frame.Move(fresh);
	slice.Destroy();
	slice.InitializeEmpty(types);
	// what was bound to the type before
	for (idx_t i = 0; i < states.size(); i++) {
		if (i != current) {
			// a leaf that runs now does not read the variable: it would not have been started
			if (!states[i] || !states[i]->started) {
				states[i].reset();
			}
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
		return EndTransactions(step.target);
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
	if (!transactions.empty()) {
		EndTransactions(places[0]);
	}
}

optional_idx PlExecutor::UndoTransactions(idx_t next) {
	optional_idx result;
	for (idx_t i = 0; i < transactions.size(); i++) {
		auto &block = program.transactions[i];
		if (transactions[i] && (next < block.first || next > block.last)) {
			transactions[i].reset();
			result = result.IsValid() ? result : optional_idx(i);
		}
	}
	return result;
}

void PlExecutor::EndTransactions(idx_t next) {
	auto undone = UndoTransactions(next);
	if (undone.IsValid()) {
		auto &name = program.transactions[undone.GetIndex()].name.GetIdentifierName();
		MakePlError(
		    StringUtil::Format("the transaction \"%s\" was open at the end of its block and is undone: COMMIT %s "
		                       "or ROLLBACK %s first",
		                       name, name, name),
		    "2D000")
		    .Throw();
	}
}

void PlExecutor::BeginTransaction(const PlStep &step) {
	CheckClosed(step);
	transactions[step.transaction] = OpenTransaction(step);
	Advance();
}

void PlExecutor::CheckClosed(const PlStep &step) const {
	if (transactions[step.transaction]) {
		auto &name = program.transactions[step.transaction].name.GetIdentifierName();
		MakePlError(StringUtil::Format("the transaction \"%s\" is already open", name), "25001").Throw();
	}
}

unique_ptr<PlOpenTransaction> PlExecutor::OpenTransaction(const PlStep &step) const {
	auto &variable = program.transactions[step.transaction];
	CheckPlDepth(context, "transaction", variable.name.GetIdentifierName());
	auto open = make_uniq<PlOpenTransaction>(context, variable.database);
	for (auto &crossing : step.kept) {
		if (crossing.is_table) {
			// the variable may change before AT reads it
			open->tables.push_back(make_shared_ptr<PlRows>(context, program.tables[crossing.outside].types));
			open->tables.back()->AppendCopy(*tables[crossing.outside]);
			open->values.emplace_back();
		} else {
			open->tables.emplace_back();
			open->values.push_back(frame.data[crossing.outside].GetValue(0));
		}
	}
	return open;
}

static void CheckOpen(const unique_ptr<PlOpenTransaction> &open, const Identifier &variable) {
	auto &name = variable.GetIdentifierName();
	if (!open) {
		MakePlError(StringUtil::Format("the transaction \"%s\" is not open: BEGIN %s first", name, name), "25P01")
		    .Throw();
	}
	if (open->is_broken) {
		MakePlError(
		    StringUtil::Format("an error has broken the transaction \"%s\": only ROLLBACK %s is left", name, name),
		    "25P02")
		    .Throw();
	}
}

PlResults PlExecutor::RunInside(PlOpenTransaction &open, const PlStep &step) {
	// the calls in it have a stack of their own: procedures are found and run in the transaction
	PlExecutor inner(open.home, *step.inner, 1, nullptr);
	// taken for the variables that are set now, a run takes it itself
	inner.row_count = 1;
	inner.rows.set_index(0, 0);
	for (idx_t i = 0; i < step.kept.size(); i++) {
		auto &crossing = step.kept[i];
		if (crossing.is_table) {
			inner.tables[crossing.inside] = open.tables[i];
		} else {
			inner.SetValue(crossing.inside, open.values[i]);
		}
	}
	for (auto &crossing : step.inputs) {
		if (crossing.is_table) {
			// nobody changes it before the end of this step
			inner.tables[crossing.inside] = tables[crossing.outside];
		} else {
			inner.SetValue(crossing.inside, frame.data[crossing.outside].GetValue(0));
		}
	}
	inner.Run();
	PlResults results;
	for (auto &crossing : step.outputs) {
		if (crossing.is_table) {
			// a loop may be reading the rows that are there now
			FinishStreams(*tables[crossing.outside]);
			results.tables.push_back(make_uniq<PlRows>(context, program.tables[crossing.outside].types));
			results.tables.back()->AppendCopy(*inner.tables[crossing.inside]);
			results.values.emplace_back();
		} else {
			results.tables.emplace_back();
			results.values.push_back(inner.frame.data[crossing.inside].GetValue(0));
		}
	}
	return results;
}

void PlExecutor::TakeResults(const PlStep &step, PlResults &results) {
	for (idx_t i = 0; i < step.outputs.size(); i++) {
		auto slot = step.outputs[i].outside;
		if (step.outputs[i].is_table) {
			tables[slot]->Clear();
			tables[slot]->Append(*results.tables[i]);
		} else {
			SetValue(slot, results.values[i]);
		}
	}
}

void PlExecutor::RunAt(const PlStep &step) {
	auto &open = transactions[step.transaction];
	CheckOpen(open, program.transactions[step.transaction].name);
	PlResults results;
	optional<ErrorData> error;
	try {
		results = RunInside(*open, step);
	} catch (std::exception &ex) {
		error = ErrorData(ex);
	}
	if (error) {
		// the transaction of this body is whole: a handler here may take the error of a write too
		open->is_broken = true;
		ForgetFailedWrite(*error).Throw();
	}
	TakeResults(step, results);
	Advance();
}

void PlExecutor::RunWhole(const PlStep &step) {
	CheckClosed(step);
	bool had_duplicate = false;
	for (idx_t tries = 0;; tries++) {
		PlResults results;
		optional<ErrorData> error;
		try {
			// undone when an error leaves this place
			auto open = OpenTransaction(step);
			results = RunInside(*open, step);
			open->home.connections.clear();
			open->transaction.Commit();
		} catch (std::exception &ex) {
			error = ErrorData(ex);
		}
		if (!error) {
			// it is committed: nothing from here on may lead to another try
			TakeResults(step, results);
			return Advance();
		}
		auto state = CanBeCaught(*error) ? GetSqlState(*error) : string();
		// a key that somebody has inserted since the snapshot looks like a real duplicate: the next snapshot has it
		auto is_duplicate = state == "23505" && !had_duplicate;
		if (tries >= step.retries || (state != "40001" && state != "40P01" && !is_duplicate)) {
			ForgetFailedWrite(*error).Throw();
		}
		had_duplicate = had_duplicate || is_duplicate;
		Pause(tries);
	}
}

void PlExecutor::Pause(idx_t tries) const {
	constexpr idx_t FIRST_MS = 4;
	constexpr idx_t LONGEST_MS = 1000;
	constexpr int64_t SLICE_MS = 10;
	auto longest = MinValue<idx_t>(FIRST_MS << MinValue<idx_t>(tries, 10), LONGEST_MS);
	// not the generator of the caller: setseed() gives the same numbers however many tries there are
	RandomEngine random;
	auto end = std::chrono::steady_clock::now() +
	           std::chrono::microseconds(static_cast<int64_t>(random.NextRandom() * 1000.0 * double(longest)));
	while (true) {
		context.BlockingInterruptCheck();
		auto now = std::chrono::steady_clock::now();
		if (now >= end) {
			return;
		}
		std::this_thread::sleep_for(
		    MinValue<std::chrono::steady_clock::duration>(end - now, std::chrono::milliseconds(SLICE_MS)));
	}
}

void PlExecutor::SetValue(idx_t slot, const Value &value) {
	if (types[slot] != value.type()) {
		SetType(slot, value.type());
	}
	Vector column(value, count_t(count));
	column.Flatten();
	Store(slot, column);
}

void PlExecutor::CommitTransaction(const PlStep &step) {
	auto &open = transactions[step.transaction];
	CheckOpen(open, program.transactions[step.transaction].name);
	open->home.connections.clear();
	// over in any case: DuckDB undoes what it cannot commit
	auto ending = std::move(open);
	ending->transaction.Commit();
	Advance();
}

void PlExecutor::Raise(const PlStep &step) {
	auto message = step.format[0];
	string code = "P0001";
	if (!step.expressions.empty()) {
		auto &state = GetState(step);
		state.result.Reset();
		state.executor->Execute(GetInput(), state.result);
		for (idx_t i = 0; i < step.expressions.size(); i++) {
			// one row is enough to fail
			auto value = state.result.GetValue(i, 0);
			if (step.has_code && i + 1 == step.expressions.size()) {
				auto name = value.IsNull() ? string() : StringValue::Get(value);
				code = FindSqlState(name);
				if (code.empty()) {
					throw InvalidInputException("ERRCODE needs a SQLSTATE or the name of one, not '%s'", name);
				}
				break;
			}
			message += value.IsNull() ? "<NULL>" : StringValue::Get(value);
			message += step.format[i + 1];
		}
	}
	MakePlError(message, code).Throw();
}

void PlExecutor::PrepareCall() {
	// a procedure that calls itself twice runs long without a loop
	context.BlockingInterruptCheck();
	if (!stack) {
		own_stack = make_uniq<PlCallStack>(context, *this);
		stack = own_stack.get();
	}
	if (stack->calls.size() >= PL_MAX_CALLS) {
		throw InvalidInputException("the calls are nested too deep: %llu procedures", PL_MAX_CALLS);
	}
}

void PlExecutor::CallText(const PlStep &step) {
	PrepareCall();
	string text;
	vector<Value> values;
	auto signature = ReadText(step, text, values);
	auto block = ReadBlock(step, text, signature);
	shared_ptr<PlProgram> called = CompilePlBody(context, std::move(block), text, signature);
	auto callee = make_uniq<PlExecutor>(home, called, *stack);
	callee->StartWrites(called->properties);
	for (idx_t i = 0; i < values.size(); i++) {
		callee->frame.data[i].SetValue(0, values[i]);
	}
	// a text without a statement that sets them leaves them as they are
	callee->frame.data[called->found_slot].SetValue(0, frame.data[program.found_slot].GetValue(0));
	callee->frame.data[called->row_count_slot].SetValue(0, frame.data[program.row_count_slot].GetValue(0));
	callee->frame.SetChildCardinality(1);
	auto state = make_uniq<StepState>();
	auto &outputs = GetDynamic(step).outputs;
	for (idx_t i = 0; i < outputs.size(); i++) {
		state->outputs.emplace_back(values.size() + i, outputs[i].second);
	}
	state->outputs.emplace_back(called->found_slot, program.found_slot);
	state->outputs.emplace_back(called->row_count_slot, program.row_count_slot);
	states[current] = std::move(state);
	stack->calls.push_back(std::move(callee));
}

void PlExecutor::Call(const PlStep &step) {
	PrepareCall();
	auto &state = GetCallState(step);
	CheckCalledRows(step, *state.callee);
	auto callee = make_uniq<PlExecutor>(*state.callee, *stack);
	callee->StartWrites(callee->program.properties);
	if (!state.inputs.empty()) {
		state.result.Reset();
		state.executor->Execute(GetInput(), state.result);
	}
	for (idx_t i = 0; i < state.inputs.size(); i++) {
		VectorOperations::Copy(state.result.data[i], callee->frame.data[state.inputs[i]], 1, 0, 0);
	}
	callee->frame.SetChildCardinality(1);
	stack->calls.push_back(std::move(callee));
}

PlExecutor::StepState &PlExecutor::GetCallState(const PlStep &step) {
	D_ASSERT(count == 1);
	auto procedure = stack->Find(context, step.procedure);
	auto &state = states[current];
	if (!state || state->procedure != procedure) {
		auto fresh = make_uniq<StepState>();
		fresh->procedure = std::move(procedure);
		BindArguments(step, *fresh);
		state = std::move(fresh);
	}
	return *state;
}

void PlExecutor::BindArguments(const PlStep &step, StepState &state) {
	auto signature = state.procedure->signature;
	auto &parameters = signature.parameters;
	auto is_variadic = !parameters.empty() && parameters.back().mode == PlParameterMode::VARIADIC;
	vector<unique_ptr<ParsedExpression>> further;
	auto name = step.procedure.ToString();
	vector<optional_ptr<const ParsedExpression>> arguments(parameters.size());
	bool is_named = false;
	for (idx_t i = 0; i < step.arguments.size(); i++) {
		auto &argument = step.arguments[i];
		auto place = i;
		if (argument.HasName()) {
			is_named = true;
			for (place = 0; place < parameters.size() && parameters[place].name != argument.GetName(); place++) {
			}
			if (place == parameters.size()) {
				throw BinderException("the procedure %s has no parameter \"%s\"", name,
				                      argument.GetName().GetIdentifierName());
			}
		} else if (is_named) {
			throw BinderException("an argument without a name follows one with a name");
		} else if (is_variadic && place + 1 >= parameters.size()) {
			further.push_back(argument.GetExpression().Copy());
			continue;
		} else if (place >= parameters.size()) {
			throw BinderException("the procedure %s takes %llu arguments, there are %llu", name, parameters.size(),
			                      step.arguments.size());
		}
		if (arguments[place]) {
			throw BinderException("the parameter \"%s\" is given twice", parameters[place].name.GetIdentifierName());
		}
		if (parameters[place].mode == PlParameterMode::VARIADIC) {
			throw BinderException("the values of the VARIADIC parameter \"%s\" are given without its name",
			                      parameters[place].name.GetIdentifierName());
		}
		arguments[place] = argument.GetExpression();
	}
	unique_ptr<ParsedExpression> values;
	if (is_variadic) {
		values = MakePlValues(std::move(further));
		arguments.back() = *values;
	}

	state.executor = make_uniq<ExpressionExecutor>(context);
	StatementProperties properties;
	vector<LogicalType> input_types;
	for (idx_t i = 0; i < parameters.size(); i++) {
		auto &parameter = parameters[i];
		if (parameter.GivesResult() && arguments[i]) {
			auto slot = FindOutput(step, *arguments[i], parameter.name);
			for (auto &output : state.outputs) {
				if (output.second == slot) {
					throw BinderException("one variable cannot take two results of the procedure %s", name);
				}
			}
			state.outputs.emplace_back(i, slot);
		}
		if (parameter.mode == PlParameterMode::OUT) {
			continue;
		}
		auto &value = state.procedure->object.defaults[i];
		if (arguments[i]) {
			state.bound.push_back(BindPlExpression(context, arguments[i]->Copy(), parameter.GetTargetType(),
			                                       step.visible, types, properties));
		} else if (value) {
			// a type in it is one of the author
			state.bound.push_back(BindPlExpression(state.procedure->home.context, value->Copy(),
			                                       parameter.GetTargetType(), {}, {}, properties));
		} else {
			throw BinderException("the procedure %s needs the parameter \"%s\"", name,
			                      parameter.name.GetIdentifierName());
		}
		parameter.SetArgumentType(state.bound.back()->GetReturnType());
		if (state.bound.back()->GetReturnType() != parameter.type) {
			state.bound.back() =
			    BoundCastExpression::AddCastToType(context, std::move(state.bound.back()), parameter.type);
		}
		state.executor->AddExpression(*state.bound.back());
		state.inputs.push_back(i);
		input_types.push_back(parameter.type);
	}
	state.callee = state.procedure->signature.HasAny() ? stack->FindForTypes(*state.procedure, std::move(signature))
	                                                   : state.procedure;
	StartWrites(properties);
	if (!input_types.empty()) {
		state.result.Initialize(context, input_types, 1);
	}
}

idx_t PlExecutor::FindOutput(const PlStep &step, const ParsedExpression &argument, const Identifier &parameter) const {
	if (argument.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto names = GetVariableNames(argument.Cast<ColumnRefExpression>().ColumnNames());
		vector<PlQueryVariable> variables;
		for (auto &variable : step.visible) {
			variables.push_back({variable.name, types[variable.slot], variable.label});
		}
		idx_t index;
		if (names && FindVariable(*names, variables, index) == names->size() &&
		    step.visible[index].slot != program.found_slot && step.visible[index].slot != program.row_count_slot) {
			auto &variable = step.visible[index];
			if (variable.name == Identifier("sqlstate") || variable.name == Identifier("sqlerrm")) {
				throw BinderException("\"%s\" tells about an error, it takes no result",
				                      variable.name.GetIdentifierName());
			}
			if (variable.is_input) {
				throw BinderException(
				    "\"%s\" came in through USING and cannot be set: take a result out with INTO, from "
				    "EXECUTE with OUT",
				    variable.name.GetIdentifierName());
			}
			if (variable.is_record) {
				throw BinderException("the record \"%s\" cannot take the result \"%s\" of a procedure",
				                      variable.name.GetIdentifierName(), parameter.GetIdentifierName());
			}
			CheckHasType(variable.name, program.slots[variable.slot]);
			return variable.slot;
		}
	}
	throw BinderException("the parameter \"%s\" gives a result: it needs a variable, not %s",
	                      parameter.GetIdentifierName(), argument.ToString());
}

void PlExecutor::CheckCalledRows(const PlStep &step, const PlProcedure &procedure) const {
	auto has_rows = procedure.signature.returns_rows.has_value();
	if (step.returns_rows && !has_rows) {
		throw BinderException("the procedure %s returns no rows: use CALL without RETURN QUERY",
		                      step.procedure.ToString());
	}
	if (!step.returns_rows && has_rows) {
		throw BinderException("the procedure %s returns rows: use RETURN QUERY CALL to pass them on",
		                      step.procedure.ToString());
	}
	if (has_rows) {
		CheckColumns(step, procedure.program->columns.size(), "the procedure");
	}
}

void PlExecutor::EndCall(PlExecutor &callee, optional<ErrorData> &error) {
	auto &step = program.steps[current];
	try {
		// all or none: a cast may fail
		vector<Vector> values;
		for (auto &output : states[current]->outputs) {
			values.emplace_back(types[output.second], 1);
			VectorOperations::Cast(context, callee.frame.data[output.first], values.back(), 1);
		}
		if (step.takes_code) {
			values.emplace_back(types[step.slot], 1);
			VectorOperations::Cast(context, callee.frame.data[callee.program.result_slot], values.back(), 1);
		}
		auto &outputs = states[current]->outputs;
		for (idx_t i = 0; i < outputs.size(); i++) {
			Store(outputs[i].second, values[i]);
		}
		if (step.takes_code) {
			// the last one, as in SQL Server: it may be the variable of a result too
			Store(step.slot, values.back());
		}
		if (step.returns_rows) {
			auto given = callee.TakeRows();
			DataChunk chunk;
			chunk.Initialize(context, callee.program.columns);
			for (given->Scan(chunk); chunk.size() > 0; given->Scan(chunk)) {
				CollectRows(step, *returned, chunk, 0);
				chunk.Reset();
			}
			StoreCounts({NumericCast<int64_t>(given->Count())});
		}
	} catch (std::exception &ex) {
		error = ErrorAtPlace(ex, step.location, program.body, program.name);
	}
	if (!error) {
		Advance();
	}
}

} // namespace plducksql
