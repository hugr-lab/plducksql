#include "pl_program.hpp"

#include "pl_error.hpp"
#include "pl_marks.hpp"
#include "pl_operators.hpp"
#include "pl_procedure.hpp"
#include "pl_variables.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"

#include <algorithm>

namespace plducksql {

namespace {

//! The table DuckDB finds the variables in. No user writes a name like this
constexpr const char *VARIABLES = "0_plducksql_variables";

//! DuckDB's own rules for names, with the variables as the only columns
class VariableBinder : public ExpressionBinder {
public:
	VariableBinder(Binder &binder, ClientContext &context, const vector<PlVisibleVariable> &variables)
	    : ExpressionBinder(binder, context), variables(variables) {
	}

protected:
	BindResult BindExpression(unique_ptr<ParsedExpression> &expr, idx_t depth, bool root_expression) override {
		switch (expr->GetExpressionClass()) {
		case ExpressionClass::COLUMN_REF: {
			// binding takes the expression apart
			auto name = expr->Cast<ColumnRefExpression>().ColumnNames()[0];
			auto location = expr->GetQueryLocation();
			auto result = ExpressionBinder::BindExpression(expr, depth, root_expression);
			if (!result.HasError() || IsVariable(name)) {
				return result;
			}
			return BindResult(
			    BinderException(location, "there is no variable \"%s\"", WithoutMarks(name.GetIdentifierName())));
		}
		default:
			return ExpressionBinder::BindExpression(expr, depth, root_expression);
		}
	}

	string UnsupportedAggregateMessage() override {
		return "an aggregate needs a query";
	}
	string UnsupportedWindowMessage() override {
		return "a window function needs a query";
	}
	string UnsupportedUnnestMessage() override {
		return "UNNEST needs a query";
	}

private:
	bool IsVariable(const Identifier &name) const {
		for (auto &variable : variables) {
			if (MarkVariableName(variable.name) == name) {
				return true;
			}
		}
		return false;
	}

	const vector<PlVisibleVariable> &variables;
};

void ColumnsToSlots(unique_ptr<Expression> &expression, const vector<PlVisibleVariable> &visible) {
	if (expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &column = expression->Cast<BoundColumnRefExpression>();
		auto slot = visible[column.Binding().column_index].slot;
		expression = make_uniq<BoundReferenceExpression>(column.GetAlias(), column.GetReturnType(), slot);
		return;
	}
	ExpressionIterator::EnumerateChildren(*expression,
	                                      [&](unique_ptr<Expression> &child) { ColumnsToSlots(child, visible); });
}

//! Takes the labels off: without a query there is nothing but variables
void RemoveLabels(ParsedExpression &expression, const vector<PlQueryVariable> &variables) {
	ParsedExpressionIterator::VisitExpressionMutable<ColumnRefExpression>(expression, [&](ColumnRefExpression &column) {
		auto names = GetVariableNames(column.ColumnNames());
		idx_t index;
		if (names && FindVariable(*names, variables, index) == 2) {
			names->erase_at(0);
			(*names)[0] = MarkVariableName((*names)[0]);
			column.ColumnNamesMutable() = std::move(*names);
		}
	});
}

//! SELECT .. FROM range(..) or generate_series(..), and nothing else that could read or change anything
bool IsCounter(SQLStatement &statement) {
	if (statement.type != StatementType::SELECT_STATEMENT) {
		return false;
	}
	auto &node = *statement.Cast<SelectStatement>().node;
	if (node.type != QueryNodeType::SELECT_NODE || !node.cte_map.map.empty()) {
		return false;
	}
	auto &from = node.Cast<SelectNode>().from_table;
	if (!from || from->type != TableReferenceType::TABLE_FUNCTION) {
		return false;
	}
	auto &function = *from->Cast<TableFunctionRef>().function;
	if (function.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	auto &name = function.Cast<FunctionExpression>().FunctionName();
	bool result = name == Identifier("range") || name == Identifier("generate_series");
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &expression) { result = result && !expression->HasSubquery(); });
	return result;
}

class Compiler {
public:
	Compiler(ClientContext &context, PlProgram &program, QueryLocation &location)
	    : location(location), context(context), program(program) {
	}

	void Compile(PlPlanNode &plan, const PlSignature &signature) {
		for (auto &parameter : signature.parameters) {
			variables.push_back({parameter.name, AddSlot(parameter.type), signature.name});
			variables.back().is_input = signature.is_text && !parameter.GivesResult();
		}
		program.found_slot = AddSlot(LogicalType::BOOLEAN);
		program.row_count_slot = AddSlot(LogicalType::BIGINT);
		if (signature.returns_rows) {
			for (auto &column : StructType::GetChildTypes(*signature.returns_rows)) {
				program.columns.push_back(column.second);
			}
		}
		program.no_parallel = signature.no_parallel;
		if (signature.is_procedure) {
			return Procedure(plan);
		}
		if (signature.is_text) {
			program.is_function = signature.only_reads;
			Node(plan);
			return signature.only_reads ? CheckFunction() : void();
		}
		if (signature.returns_rows) {
			program.is_function = true;
			Node(plan);
			return CheckFunction();
		}
		if (!signature.returns) {
			return Node(plan);
		}
		program.is_function = true;
		program.result_slot = AddSlot(*signature.returns);
		Node(plan);
		// who gets here has not met a RETURN
		PlStep missing(PlStepType::RAISE, plan.location);
		missing.format.push_back("the function \"" + signature.name.GetIdentifierName() + "\" ended without RETURN");
		program.steps.push_back(std::move(missing));
		SetTargets(returning);
		CheckFunction();
	}

	//! The node being compiled, for an error that names no place
	QueryLocation &location;

private:
	//! A block or a loop around the current place
	struct Scope {
		Identifier label;
		bool is_loop;
		idx_t start;
		//! The jumps to its end, which is not known yet
		vector<idx_t> leaving;
	};

	//! A named transaction that is declared around the current place
	struct Transaction {
		Identifier name;
		idx_t index;
		//! What BEGIN takes
		vector<PlCrossing> kept;
		vector<Identifier> names;
	};

	void CheckFunction() {
		// after an error the rows of a batch go on one by one, from the step where they are: a leaf is none
		program.is_row_by_row = program.is_row_by_row || (has_foreign && !program.tries.empty());
		if (!program.properties.modified_databases.empty()) {
			throw BinderException("a function only reads, it cannot call nextval or another function that writes");
		}
	}

	void Procedure(PlPlanNode &plan) {
		program.result_slot = AddSlot(LogicalType::INTEGER);
		PlStep code(PlStepType::ASSIGN, plan.location);
		code.slot = program.result_slot;
		AddExpression(code, ConstantExpression::FromValue(Value::INTEGER(0)), LogicalType::INTEGER);
		program.steps.push_back(std::move(code));
		Node(plan);
		SetTargets(returning);
	}

	void Node(PlPlanNode &node) {
		location = node.location;
		switch (node.type) {
		case PlPlanType::BLOCK:
			return Block(node);
		case PlPlanType::ASSIGN:
			return Assign(node);
		case PlPlanType::IF:
			return If(node);
		case PlPlanType::LOOP:
			return Loop(node);
		case PlPlanType::EXIT:
			return Exit(node);
		case PlPlanType::RAISE:
			return Raise(node);
		case PlPlanType::RUN:
			return Sql(node);
		case PlPlanType::CALL:
			return Call(node);
		case PlPlanType::ROWS:
			return Rows(node);
		case PlPlanType::TABLE:
			return Table(node);
		case PlPlanType::FOREIGN:
			return Foreign(node);
		case PlPlanType::TRY:
			return Try(node);
		case PlPlanType::TRANSACTION:
			return Declare(node);
		case PlPlanType::BEGIN:
			return Begin(node);
		case PlPlanType::AT:
			return At(node, PlStepType::AT_TRANSACTION);
		case PlPlanType::WHOLE_TRANSACTION:
			return At(node, PlStepType::WHOLE_TRANSACTION);
		case PlPlanType::COMMIT:
			return AddTransactionStep(PlStepType::COMMIT_TRANSACTION, node.location, FindTransaction(node));
		case PlPlanType::ROLLBACK:
			return AddTransactionStep(PlStepType::ROLLBACK_TRANSACTION, node.location, FindTransaction(node));
		case PlPlanType::EXECUTE:
			return Execute(node, PlStepType::EXECUTE);
		}
		throw InternalException("plducksql: unknown node of a plan");
	}

	void Foreign(PlPlanNode &node) {
		program.is_row_by_row = program.is_row_by_row || !node.foreign->CanBatch();
		has_foreign = true;
		auto index = program.steps.size();
		PlStep step(PlStepType::FOREIGN, node.location);
		step.foreign = node.foreign;
		step.visible = VisibleVariables();
		program.steps.push_back(std::move(step));
		vector<idx_t> leaves;
		for (auto &child : node.children) {
			if (child->declared_type || (child->type != PlPlanType::ASSIGN && child->type != PlPlanType::RUN)) {
				throw InvalidInputException("a step of another extension runs assignments and queries, not %s",
				                            child->TypeName());
			}
			leaves.push_back(program.steps.size());
			Node(*child);
		}
		program.steps[index].leaves = std::move(leaves);
		program.steps[index].target = program.steps.size();
	}

	void Nodes(vector<unique_ptr<PlPlanNode>> &nodes) {
		for (auto &node : nodes) {
			Node(*node);
		}
	}

	void Block(PlPlanNode &node) {
		auto variable_count = variables.size();
		auto table_count = visible_tables.size();
		auto transaction_count = transactions.size();
		Enter(node, false);
		Nodes(node.children);
		Leave();
		if (transactions.size() > transaction_count) {
			// EXIT from the block lands here too
			auto end = program.steps.size();
			for (idx_t i = transaction_count; i < transactions.size(); i++) {
				program.transactions[transactions[i].index].last = end;
			}
			AddTransactionStep(PlStepType::END_TRANSACTION, node.location, transactions[transaction_count]);
			transactions.resize(transaction_count);
		}
		variables.resize(variable_count);
		visible_tables.resize(table_count);
	}

	//! The statements and a jump to the end, then the handlers, each with its jump
	void Try(PlPlanNode &node) {
		auto index = program.tries.size();
		program.tries.push_back(
		    {program.steps.size(), 0, {}, AddSlot(LogicalType::VARCHAR), AddSlot(LogicalType::VARCHAR)});
		vector<idx_t> to_end;
		for (idx_t i = 0; i < node.children.size(); i++) {
			auto &block = *node.children[i];
			if (i == 0) {
				Nodes(block.children);
				program.tries[index].last = program.steps.size();
			} else {
				program.tries[index].handlers.push_back({block.conditions, program.steps.size()});
				Handler(block, index);
			}
			to_end.push_back(Jump(PlStepType::JUMP, block.location));
		}
		SetTargets(to_end);
	}

	void Handler(PlPlanNode &block, idx_t index) {
		const Identifier state("sqlstate");
		const Identifier message("sqlerrm");
		// a handler in a handler has its own
		auto outer_variables = variables;
		variables.erase(std::remove_if(variables.begin(), variables.end(),
		                               [&](const PlVisibleVariable &variable) {
			                               return variable.name == state || variable.name == message;
		                               }),
		                variables.end());
		variables.push_back({state, program.tries[index].state_slot, Identifier()});
		variables.push_back({message, program.tries[index].message_slot, Identifier()});
		handling.push_back(index);
		Nodes(block.children);
		handling.pop_back();
		variables = std::move(outer_variables);
	}

	void Declare(PlPlanNode &node) {
		// a step that does nothing: a jump from outside to the start of the block is not one to its first statement
		SetTargets({Jump(PlStepType::JUMP, node.location)});
		transactions.push_back({node.transaction, program.transactions.size(), {}, {}});
		program.transactions.push_back({node.transaction, node.database, program.steps.size(), 0});
	}

	Transaction &FindTransaction(const PlPlanNode &node) {
		for (auto &transaction : transactions) {
			if (transaction.name == node.transaction) {
				return transaction;
			}
		}
		throw InternalException("plducksql: an unknown transaction");
	}

	void AddTransactionStep(PlStepType type, QueryLocation location, const Transaction &transaction) {
		PlStep step(type, location);
		step.transaction = transaction.index;
		program.steps.push_back(std::move(step));
	}

	void Begin(PlPlanNode &node) {
		auto &transaction = FindTransaction(node);
		vector<PlCrossing> kept;
		for (auto &name : node.inputs) {
			auto table = FindTable(name);
			kept.push_back({table.IsValid(), table.IsValid() ? table.GetIndex() : FindVariable(name).slot, 0});
		}
		if (!transaction.names.empty()) {
			for (idx_t i = 0; i < kept.size(); i++) {
				if (kept[i].outside != transaction.kept[i].outside) {
					throw BinderException(node.location, "\"%s\" is another variable than in the BEGIN before",
					                      node.inputs[i].GetIdentifierName());
				}
			}
		}
		transaction.kept = kept;
		transaction.names = node.inputs;
		AddTransactionStep(PlStepType::BEGIN_TRANSACTION, node.location, transaction);
		program.steps.back().kept = std::move(kept);
	}

	//! The statements become a program of their own, whose only variables are those that cross the border
	void At(PlPlanNode &node, PlStepType type) {
		auto &transaction = FindTransaction(node);
		PlStep step(type, node.location);
		step.retries = node.retries;
		step.transaction = transaction.index;
		step.inner = make_shared_ptr<PlProgram>();
		step.inner->body = program.body;
		step.inner->name = program.name;
		Compiler inner(context, *step.inner, location);
		for (idx_t i = 0; type == PlStepType::AT_TRANSACTION && i < transaction.kept.size(); i++) {
			step.kept.push_back(Cross(inner, transaction.kept[i], transaction.names[i], true));
		}
		for (auto &name : node.inputs) {
			step.inputs.push_back(Cross(inner, name, true));
		}
		for (auto &name : node.targets) {
			step.outputs.push_back(Cross(inner, name, false));
		}
		inner.program.found_slot = inner.AddSlot(LogicalType::BOOLEAN);
		inner.program.row_count_slot = inner.AddSlot(LogicalType::BIGINT);
		inner.Nodes(node.children);
		program.steps.push_back(std::move(step));
	}

	PlCrossing Cross(Compiler &inner, const Identifier &name, bool is_input) const {
		auto table = FindTable(name);
		PlCrossing crossing {table.IsValid(), table.IsValid() ? table.GetIndex() : FindVariable(name).slot, 0};
		if (!is_input && !crossing.is_table && records.count(crossing.outside) == 0) {
			CheckHasType(name, program.slots[crossing.outside]);
		}
		return Cross(inner, crossing, name, is_input);
	}

	//! Declares it inside
	PlCrossing Cross(Compiler &inner, PlCrossing crossing, const Identifier &name, bool is_input) const {
		if (crossing.is_table) {
			auto table = program.tables[crossing.outside];
			table.is_shared = false;
			table.is_input = is_input;
			crossing.inside = inner.program.tables.size();
			inner.visible_tables.push_back(crossing.inside);
			inner.program.tables.push_back(std::move(table));
			return crossing;
		}
		crossing.inside = inner.AddSlot(program.slots[crossing.outside]);
		if (records.count(crossing.outside) > 0) {
			inner.records.insert(crossing.inside);
		}
		PlVisibleVariable variable {name, crossing.inside, Identifier()};
		variable.is_input = is_input;
		inner.variables.push_back(std::move(variable));
		return crossing;
	}

	const PlVisibleVariable &FindVariable(const Identifier &name) const {
		for (auto &variable : variables) {
			if (variable.name == name) {
				return variable;
			}
		}
		throw InternalException("plducksql: an unknown variable crosses the border of a transaction");
	}

	void Table(PlPlanNode &node) {
		PlTable table;
		table.name = node.targets[0];
		table.is_shared = node.is_shared;
		table.in_memory = node.in_memory;
		for (auto &column : node.GetColumns()) {
			auto type = column.second;
			Binder::CreateBinder(context)->BindLogicalType(type);
			table.columns.push_back(column.first);
			table.types.push_back(std::move(type));
		}
		PlStep step(PlStepType::CLEAR_TABLE, node.location);
		step.table = program.tables.size();
		visible_tables.push_back(program.tables.size());
		if (!table.is_shared) {
			program.steps.push_back(std::move(step));
		}
		program.tables.push_back(std::move(table));
	}

	optional_idx FindTable(const Identifier &name) const {
		for (auto table : visible_tables) {
			if (program.tables[table].name == name) {
				return table;
			}
		}
		return optional_idx();
	}

	void Sql(PlPlanNode &node) {
		if (node.statement->type == StatementType::INSERT_STATEMENT) {
			auto &insert = node.statement->Cast<InsertStatement>();
			auto name = GetTableVariable(insert.node->qualified_name);
			auto table = name ? FindTable(*name) : optional_idx();
			if (table.IsValid()) {
				return Insert(insert, node.location, table.GetIndex());
			}
		}
		Run(std::move(node.statement), node.location, {}, true);
	}

	void Insert(InsertStatement &insert, QueryLocation location, idx_t table_index) {
		auto &table = program.tables[table_index];
		if (table.is_input) {
			throw BinderException(location,
			                      "\"%s\" came in through USING and cannot be set: take a result out with INTO",
			                      table.name.GetIdentifierName());
		}
		vector<optional_idx> columns;
		auto row = GetSingleRow(insert);
		auto query = TakeInsertedQuery(insert, table, columns);
		if (!row) {
			Run(std::move(query), location, {}, true);
			auto &step = program.steps.back();
			step.type = PlStepType::ADD_ROWS;
			step.table = table_index;
			step.columns = std::move(columns);
			step.named_tables.push_back(table_index);
			return;
		}
		// a row of values needs no query
		auto expected = columns.empty() ? table.types.size() : insert.node->columns.size();
		if (row->size() != expected) {
			throw BinderException(location, "VALUES has %llu values for %llu columns of the table variable \"%s\"",
			                      row->size(), expected, table.name.GetIdentifierName());
		}
		PlStep step(PlStepType::ADD_ROW, location);
		step.table = table_index;
		step.named_tables.push_back(table_index);
		for (idx_t i = 0; i < table.types.size(); i++) {
			auto place = columns.empty() ? optional_idx(i) : columns[i];
			AddExpression(step, place.IsValid() ? std::move((*row)[place.GetIndex()]) : ConstantExpression::Null(),
			              table.types[i]);
		}
		program.steps.push_back(std::move(step));
	}

	void Assign(PlPlanNode &node) {
		if (!node.expression) {
			auto table = FindTable(node.targets[0]);
			if (table.IsValid()) {
				RunChild(*node.children[0], node.location);
				auto &step = program.steps.back();
				step.type = PlStepType::ADD_ROWS;
				step.table = table;
				step.replaces = true;
				return;
			}
			vector<idx_t> targets;
			for (auto &target : node.targets) {
				targets.push_back(FindSlot(target));
			}
			auto is_record = records.count(targets[0]) > 0;
			RunChild(*node.children[0], node.location);
			program.steps.back().targets = std::move(targets);
			program.steps.back().is_record = is_record;
			return;
		}
		auto &name = node.targets[0];
		idx_t slot;
		if (node.declared_type) {
			auto type = *node.declared_type;
			auto is_record = type.id() == PlVariable::RECORD;
			if (!is_record) {
				Binder::CreateBinder(context)->BindLogicalType(type);
			}
			slot = AddSlot(type);
			if (is_record) {
				records.insert(slot);
			}
		} else {
			slot = FindSlot(name);
		}
		SetSlot(slot, std::move(node.expression), node.location);
		program.steps.back().is_record = records.count(slot) > 0;
		if (node.declared_type) {
			// only now: the value does not see its own variable
			variables.push_back({name, slot, scopes.back().label});
		}
	}

	void SetSlot(idx_t slot, unique_ptr<ParsedExpression> expression, QueryLocation location) {
		if (expression->HasSubquery()) {
			return RunExpression(std::move(expression), location, slot);
		}
		PlStep step(PlStepType::ASSIGN, location);
		step.slot = slot;
		AddExpression(step, std::move(expression), program.slots[slot]);
		program.steps.push_back(std::move(step));
	}

	//! The query that a node gets its rows from: a RUN or an EXECUTE
	void RunChild(PlPlanNode &child, QueryLocation location) {
		if (child.type == PlPlanType::EXECUTE) {
			Execute(child, PlStepType::RUN);
			program.steps.back().sets_state = true;
			return;
		}
		if (!child.statement) {
			throw InvalidInputException("an optimizer put %s in the place of a query", child.TypeName());
		}
		Run(std::move(child.statement), location, {}, true);
	}

	void Execute(PlPlanNode &node, PlStepType type) {
		auto dynamic = TakeDynamic(*node.dynamic);
		PlStep step(type, node.location);
		step.dynamic = std::move(dynamic);
		program.steps.push_back(std::move(step));
	}

	//! The text and the values are computed before the step. What types the values have may be known only then
	PlDynamicStep TakeDynamic(PlDynamicSql &dynamic) {
		program.is_row_by_row = true;
		PlDynamicStep result;
		result.platform = dynamic.platform;
		result.text_slot = AddSlot(LogicalType::VARCHAR);
		SetSlot(result.text_slot, std::move(dynamic.text), dynamic.location);
		vector<FunctionArgument> fields;
		for (auto &input : dynamic.inputs) {
			fields.emplace_back(Identifier("v" + to_string(fields.size() + 1)), std::move(input.value));
			result.names.push_back(input.name);
		}
		if (!fields.empty()) {
			result.values_slot = SetRecord(std::move(fields), dynamic.location);
		}
		for (auto &output : dynamic.outputs) {
			result.outputs.emplace_back(output, FindSlot(output));
		}
		return result;
	}

	//! Returns the slot of a new record with these fields
	idx_t SetRecord(vector<FunctionArgument> fields, QueryLocation location) {
		auto slot = AddSlot(LogicalType(LogicalTypeId::UNKNOWN));
		SetSlot(slot,
		        make_uniq<FunctionExpression>(
		            QualifiedName(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA), Identifier("struct_pack")),
		            std::move(fields)),
		        location);
		program.steps.back().is_record = true;
		return slot;
	}

	void Run(unique_ptr<SQLStatement> statement, QueryLocation location, vector<idx_t> targets, bool sets_state) {
		PlStep step(PlStepType::RUN, location);
		LookAtTables(step, *statement);
		step.statement = std::move(statement);
		step.targets = std::move(targets);
		step.sets_state = sets_state;
		step.visible = VisibleVariables();
		program.steps.push_back(std::move(step));
	}

	void Call(PlPlanNode &node) {
		if (program.is_function) {
			throw BinderException(node.location, "a function only reads: CALL needs a procedure or a block");
		}
		// one that is not there yet may be made before the call
		FindPlProcedure(context, node.procedure);
		PlStep step(PlStepType::CALL, node.location);
		step.procedure = node.procedure;
		step.returns_rows = node.returns_rows;
		vector<PlVisibleVariable> results;
		for (auto &argument : node.arguments) {
			auto &expression = argument.GetExpressionMutable();
			if (!expression->HasSubquery()) {
				if (!ReadsUnknown(*expression, VisibleVariables())) {
					// for its mistakes, the type comes with the procedure
					BindPlExpression(context, expression->Copy(), LogicalType(LogicalTypeId::INVALID),
					                 VisibleVariables(), program.slots, program.properties);
				}
				continue;
			}
			// a query runs before the call. Its type is not known yet, so it goes into a record of one column
			const Identifier column("value");
			vector<FunctionArgument> fields;
			fields.emplace_back(column, std::move(expression));
			PlVisibleVariable result {Identifier("0_plducksql_argument_" + to_string(results.size())),
			                          SetRecord(std::move(fields), node.location), Identifier(), true};
			expression = make_uniq<ColumnRefExpression>(column, MarkVariableName(result.name));
			results.push_back(std::move(result));
		}
		step.arguments = std::move(node.arguments);
		if (!node.targets.empty()) {
			step.takes_code = true;
			step.slot = FindSlot(node.targets[0]);
		}
		step.visible = VisibleVariables();
		step.visible.insert(step.visible.end(), results.begin(), results.end());
		program.steps.push_back(std::move(step));
	}

	//! Finds the table variables of a statement, and what it may not do
	void LookAtTables(PlStep &step, SQLStatement &statement) const {
		auto marked = LookAtStatement(statement);
		for (auto table : visible_tables) {
			auto &name = program.tables[table].name;
			if (marked.changed_tables.count(name) > 0) {
				throw BinderException(step.location,
				                      "the table variable \"%s\" is changed by %s := SELECT .. and INSERT INTO %s, and "
				                      "read by queries: nothing else is there for it",
				                      name.GetIdentifierName(), name.GetIdentifierName(), name.GetIdentifierName());
			}
			if (marked.tables.count(name) == 0) {
				continue;
			}
			step.tables.push_back(table);
			step.named_tables.push_back(table);
		}
		if (program.is_function && marked.writes) {
			throw BinderException(step.location, "a function only reads: a statement that writes needs a procedure");
		}
	}

	//! An expression with a query inside is run as SELECT <expression>
	void RunExpression(unique_ptr<ParsedExpression> expression, QueryLocation location, idx_t slot) {
		Run(MakeSelect(std::move(expression)), location, {slot}, false);
	}

	static unique_ptr<SelectStatement> MakeSelect(unique_ptr<ParsedExpression> expression) {
		auto node = make_uniq<SelectNode>();
		node->select_list.push_back(std::move(expression));
		node->from_table = make_uniq<EmptyTableRef>();
		auto select = make_uniq<SelectStatement>();
		select->node = std::move(node);
		return select;
	}

	void If(PlPlanNode &node) {
		vector<idx_t> to_end;
		for (auto &branch : node.children) {
			optional_idx to_next;
			if (branch->expression) {
				to_next = Jump(PlStepType::JUMP_UNLESS, branch->location, std::move(branch->expression));
			}
			Nodes(branch->children);
			if (branch != node.children.back()) {
				to_end.push_back(Jump(PlStepType::JUMP, branch->location));
			}
			if (to_next.IsValid()) {
				program.steps[to_next.GetIndex()].target = program.steps.size();
			}
		}
		SetTargets(to_end);
	}

	void Loop(PlPlanNode &node) {
		if (!node.targets.empty()) {
			return For(node);
		}
		Enter(node, true);
		auto start = program.steps.size();
		if (node.expression) {
			scopes.back().leaving.push_back(Jump(PlStepType::JUMP_UNLESS, node.location, std::move(node.expression)));
		}
		Nodes(node.children);
		program.steps[Jump(PlStepType::JUMP, node.location)].target = start;
		Leave();
	}

	//! OPEN, then for each turn FETCH, the body and a jump to the FETCH, then CLOSE
	void For(PlPlanNode &node) {
		auto variable_count = variables.size();
		PlStep open_step(PlStepType::OPEN, node.location);
		auto &query = *node.children[0];
		if (query.type == PlPlanType::EXECUTE) {
			open_step.dynamic = TakeDynamic(*query.dynamic);
		} else if (!query.statement) {
			throw InvalidInputException("an optimizer put %s in the place of a query", query.TypeName());
		} else {
			open_step.statement = std::move(query.statement);
			LookAtTables(open_step, *open_step.statement);
			open_step.is_counter = IsCounter(*open_step.statement);
		}
		auto open = program.steps.size();
		open_step.by_column = node.by_column;
		open_step.materialize = node.materialize;
		open_step.visible = VisibleVariables();
		if (!node.by_column && IsRecord(node.targets[0])) {
			open_step.is_record = true;
			open_step.targets.push_back(FindSlot(node.targets[0]));
			node.targets.clear();
		}
		for (auto &target : node.targets) {
			open_step.targets.push_back(AddSlot(LogicalType(LogicalTypeId::UNKNOWN)));
			variables.push_back({target, open_step.targets.back(), node.label});
		}
		auto targets = open_step.targets;
		auto is_record = open_step.is_record;
		program.steps.push_back(std::move(open_step));

		// CONTINUE goes to the FETCH, EXIT to the CLOSE
		Enter(node, true);
		scopes.back().leaving.push_back(program.steps.size());
		PlStep fetch(PlStepType::FETCH, node.location);
		fetch.targets = std::move(targets);
		fetch.open = open;
		fetch.is_record = is_record;
		program.steps.push_back(std::move(fetch));
		for (idx_t i = 1; i < node.children.size(); i++) {
			Node(*node.children[i]);
		}
		program.steps[Jump(PlStepType::JUMP, node.location)].target = open + 1;
		Leave();
		PlStep close(PlStepType::CLOSE, node.location);
		close.open = open;
		program.steps.push_back(std::move(close));
		variables.resize(variable_count);
	}

	void Exit(PlPlanNode &node) {
		if (!node.values.empty()) {
			return Return(node);
		}
		auto type = node.expression ? PlStepType::JUMP_WHEN : PlStepType::JUMP;
		auto jump = Jump(type, node.location, std::move(node.expression));
		auto &scope = FindScope(node);
		if (node.exit_kind == PlExitKind::CONTINUE) {
			program.steps[jump].target = scope.start;
		} else {
			scope.leaving.push_back(jump);
		}
	}

	void Rows(PlPlanNode &node) {
		if (!node.children.empty()) {
			RunChild(*node.children[0], node.location);
			program.steps.back().type = PlStepType::ADD_ROWS;
			return;
		}
		if (node.values.size() != program.columns.size()) {
			throw BinderException(node.location, "RETURN NEXT gives %llu values for %llu columns", node.values.size(),
			                      program.columns.size());
		}
		PlStep step(PlStepType::ADD_ROW, node.location);
		for (idx_t i = 0; i < node.values.size(); i++) {
			AddExpression(step, std::move(node.values[i]), program.columns[i]);
		}
		program.steps.push_back(std::move(step));
	}

	void Return(PlPlanNode &node) {
		if (!program.is_function) {
			// a return code is never NULL
			node.values[0] = make_uniq<OperatorExpression>(
			    ExpressionType::OPERATOR_COALESCE,
			    make_uniq<CastExpression>(LogicalType::INTEGER, std::move(node.values[0])),
			    ConstantExpression::FromValue(Value::INTEGER(0)));
		}
		SetSlot(program.result_slot, std::move(node.values[0]), node.location);
		returning.push_back(Jump(PlStepType::JUMP, node.location));
	}

	void Raise(PlPlanNode &node) {
		if (node.is_again) {
			PlStep again(PlStepType::RAISE_AGAIN, node.location);
			again.guard = handling.back();
			program.steps.push_back(std::move(again));
			return;
		}
		PlStep step(PlStepType::RAISE, node.location);
		step.format = SplitRaiseFormat(node.format);
		for (auto &value : node.values) {
			AddExpression(step, std::move(value), LogicalType::VARCHAR);
		}
		if (node.expression) {
			step.has_code = true;
			AddExpression(step, std::move(node.expression), LogicalType::VARCHAR);
		}
		program.steps.push_back(std::move(step));
	}

	//! Appends a jump, returns its place: the target may be set later
	idx_t Jump(PlStepType type, QueryLocation location, unique_ptr<ParsedExpression> condition = nullptr) {
		this->location = location;
		PlStep step(type, location);
		if (condition) {
			AddExpression(step, std::move(condition), LogicalType::BOOLEAN);
		}
		program.steps.push_back(std::move(step));
		return program.steps.size() - 1;
	}

	void SetTargets(const vector<idx_t> &jumps) {
		for (auto jump : jumps) {
			program.steps[jump].target = program.steps.size();
		}
	}

	void Enter(const PlPlanNode &node, bool is_loop) {
		scopes.push_back({node.label, is_loop, program.steps.size(), {}});
	}

	void Leave() {
		SetTargets(scopes.back().leaving);
		scopes.pop_back();
	}

	//! CheckPlTree has seen that it is there
	Scope &FindScope(const PlPlanNode &node) {
		if (node.exit_kind == PlExitKind::RETURN) {
			return scopes.front();
		}
		for (idx_t i = scopes.size(); i > 0; i--) {
			auto &scope = scopes[i - 1];
			if (node.label.empty() ? scope.is_loop : scope.label == node.label) {
				return scope;
			}
		}
		throw InternalException("plducksql: EXIT without its loop");
	}

	idx_t AddSlot(const LogicalType &type) {
		program.slots.push_back(type);
		return program.slots.size() - 1;
	}

	bool IsRecord(const Identifier &name) const {
		for (auto &variable : variables) {
			if (variable.name == name) {
				return records.count(variable.slot) > 0;
			}
		}
		return false;
	}

	idx_t FindSlot(const Identifier &name) const {
		for (auto &variable : variables) {
			if (variable.name == name) {
				CheckHasType(name, program.slots[variable.slot]);
				return variable.slot;
			}
		}
		throw InternalException("plducksql: assignment to an unknown variable");
	}

	//! With FOUND and ROW_COUNT, whose names no variable takes: CheckPlTree refuses it
	vector<PlVisibleVariable> VisibleVariables() const {
		auto result = variables;
		for (auto &variable : result) {
			variable.is_record = records.count(variable.slot) > 0;
		}
		result.push_back({Identifier("found"), program.found_slot, Identifier()});
		result.push_back({Identifier("row_count"), program.row_count_slot, Identifier()});
		return result;
	}

	//! A query inside runs just before the step
	void AddExpression(PlStep &step, unique_ptr<ParsedExpression> expression, const LogicalType &type) {
		if (expression->HasSubquery()) {
			auto slot = AddSlot(type);
			auto location = expression->GetQueryLocation();
			RunExpression(std::move(expression), location, slot);
			step.expressions.push_back(make_uniq<BoundReferenceExpression>(type, slot));
			step.unbound.push_back(nullptr);
			return;
		}
		auto visible = VisibleVariables();
		if (type.id() == LogicalTypeId::UNKNOWN || ReadsUnknown(*expression, visible)) {
			step.expressions.push_back(nullptr);
			step.unbound.push_back(std::move(expression));
			step.visible = std::move(visible);
			return;
		}
		step.expressions.push_back(
		    BindPlExpression(context, std::move(expression), type, visible, program.slots, program.properties));
		step.unbound.push_back(nullptr);
	}

	bool ReadsUnknown(const ParsedExpression &expression, const vector<PlVisibleVariable> &visible) const {
		bool result = false;
		ParsedExpressionIterator::VisitExpression<ColumnRefExpression>(
		    expression, [&](const ColumnRefExpression &column) {
			    // the first name may be a label
			    auto names = GetVariableNames(column.ColumnNames());
			    for (auto &variable : visible) {
				    auto is_named =
				        names && (variable.name == (*names)[0] || (names->size() > 1 && variable.name == (*names)[1]));
				    result = result || (is_named && program.slots[variable.slot].id() == LogicalTypeId::UNKNOWN);
			    }
		    });
		return result;
	}

	ClientContext &context;
	PlProgram &program;
	vector<PlVisibleVariable> variables;
	//! Places in the tables of the program
	vector<idx_t> visible_tables;
	unordered_set<idx_t> records;
	vector<Scope> scopes;
	//! The jumps of RETURN with a value
	vector<idx_t> returning;
	//! The handlers around the current place
	vector<idx_t> handling;
	vector<Transaction> transactions;
	bool has_foreign = false;
};

} // namespace

unique_ptr<Expression> BindPlExpression(ClientContext &context, unique_ptr<ParsedExpression> expression,
                                        const LogicalType &type, const vector<PlVisibleVariable> &visible,
                                        const vector<LogicalType> &slots, StatementProperties &properties) {
	auto binder = Binder::CreateBinder(context);
	auto table_index = binder->GenerateTableIndex();
	vector<Identifier> names;
	vector<LogicalType> types;
	vector<PlQueryVariable> variables;
	for (auto &variable : visible) {
		names.push_back(MarkVariableName(variable.name));
		types.push_back(slots[variable.slot]);
		variables.push_back({variable.name, types.back(), variable.label});
	}
	RemoveLabels(*expression, variables);
	binder->bind_context.AddGenericBinding(table_index, Identifier(VARIABLES), names, types);
	VariableBinder expression_binder(*binder, context, visible);
	expression_binder.target_type = type;
	auto result = expression_binder.Bind(expression);
	ColumnsToSlots(result, visible);
	auto &bound = binder->GetStatementProperties();
	for (auto &entry : bound.modified_databases) {
		properties.modified_databases.insert(entry);
	}
	// now() is a constant by here: that of this statement
	properties.always_require_rebind = properties.always_require_rebind || bound.always_require_rebind;
	return result;
}

void CheckHasType(const Identifier &variable, const LogicalType &type) {
	if (type.id() == LogicalTypeId::SQLNULL) {
		throw BinderException(
		    "\"%s\" cannot take a value: the call gave NULL for it, which has no type. Write the type in "
		    "the call, as NULL::INTEGER",
		    variable.GetIdentifierName());
	}
}

unique_ptr<PlProgram> CompilePlBlock(ClientContext &context, unique_ptr<PlBlock> block, const string &body,
                                     const PlSignature &signature) {
	MarkPlNames(*block, body, signature);
	return CompilePlPlan(context, *BuildPlPlan(std::move(block)), body, signature);
}

unique_ptr<PlProgram> CompilePlPlan(ClientContext &context, PlPlanNode &plan, const string &body,
                                    const PlSignature &signature) {
	auto program = make_uniq<PlProgram>();
	program->body = body;
	program->name = signature.name;
	QueryLocation location;
	Compiler compiler(context, *program, location);
	ErrorData error;
	try {
		compiler.Compile(plan, signature);
	} catch (std::exception &ex) {
		error = ErrorAtPlace(ex, location, body, signature.name);
	}
	if (error.HasError()) {
		error.Throw();
	}
	return program;
}

} // namespace plducksql
