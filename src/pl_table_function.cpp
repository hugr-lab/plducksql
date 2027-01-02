#include "pl_table_function.hpp"

#include "pl_executor.hpp"
#include "pl_function.hpp"
#include "pl_grammar.hpp"
#include "pl_inline.hpp"
#include "pl_operators.hpp"
#include "pl_procedure.hpp"
#include "pl_storage.hpp"
#include "pl_threads.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_unnest_expression.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

namespace plducksql {

namespace {

void CheckNotCalled(ClientContext &context, const string &name) {
	if (IsCalled(context, name)) {
		throw BinderException("\"%s\" is a function: use SELECT * FROM %s(..)", name, name);
	}
}

//===--------------------------------------------------------------------===//
// FROM f(1): one call, its rows leave while it runs
//===--------------------------------------------------------------------===//
struct RowsData : public TableFunctionData {
	PlTableCall call;
};

struct RowsState : public GlobalTableFunctionState {
	unique_ptr<PlConnection> home;
	unique_ptr<PlProgram> program;
	unique_ptr<PlExecutor> executor;
	bool has_given = false;
	bool has_ended = false;

	void Start(ClientContext &context, const PlTableCall &call, const PlAlone &alone) {
		executor.reset();
		program.reset();
		home = make_uniq<PlConnection>(context, call.path);
		alone.Enter(home->GetContext());
		auto &names = home->GetContext();
		auto block = ParsePlFunctionBody(names, call.object.body, call.signature);
		program = CompilePlBody(names, std::move(block), call.object.body, call.signature);
		executor = make_uniq<PlExecutor>(names, *program, 1);
		for (idx_t i = 0; i < call.arguments.size(); i++) {
			executor->frame.data[i].SetValue(0, call.arguments[i]);
		}
	}

	void End() {
		executor.reset();
		program.reset();
		home.reset();
		has_ended = true;
	}
};

unique_ptr<FunctionData> BindRows(ClientContext &context, TableFunctionBindInput &input,
                                  vector<LogicalType> &return_types, vector<Identifier> &names) {
	CheckDuckDBSource(DuckDB::SourceID());
	auto result = make_uniq<RowsData>();
	result->call = ReadPlTableCall(context, input.inputs, PlHeader::TABLE_FUNCTION);
	CheckNotCalled(context, result->call.object.header.name);
	auto &rows = result->call.signature.returns_rows;
	if (!rows) {
		throw InternalException("plducksql: a function with rows has no columns");
	}
	for (auto &column : StructType::GetChildTypes(*rows)) {
		names.push_back(column.first);
		return_types.push_back(column.second);
	}
	return std::move(result);
}

unique_ptr<GlobalTableFunctionState> InitRows(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<RowsState>();
}

OperatorResultType RunRows(ExecutionContext &execution, TableFunctionInput &input, DataChunk &, DataChunk &output) {
	auto &context = execution.client;
	auto &state = input.global_state->Cast<RowsState>();
	auto &call = input.bind_data->Cast<RowsData>().call;
	if (state.has_ended) {
		return OperatorResultType::FINISHED;
	}
	CheckPlDepth(context, "function", call.object.header.name);
	RunPlFunction(context, !state.has_given, [&]() {
		if (!state.has_given) {
			PlAlone alone(context, call.signature.no_parallel);
			state.Start(context, call, alone);
			if (call.signature.no_parallel || MetaTransaction::Get(context).ModifiedDatabase()) {
				// the statement around may write to a table that the function reads. With NO_PARALLEL no query of the
				// body is to go on between two rows
				state.executor->Run();
			}
		}
		state.executor->Fetch(output);
	});
	state.has_given = true;
	if (output.size() == 0) {
		state.End();
		return OperatorResultType::FINISHED;
	}
	return OperatorResultType::HAVE_MORE_OUTPUT;
}

//===--------------------------------------------------------------------===//
// FROM t, f(t.x): DuckDB would run our function row by row. A scalar function takes a batch of calls and gives a list
// of rows for each
//===--------------------------------------------------------------------===//
unique_ptr<Expression> Column(const LogicalType &type, TableIndex table, idx_t column) {
	return make_uniq<BoundColumnRefExpression>(type, ColumnBinding(table, ProjectionIndex(column)));
}

//! FROM f(1): the query of the body, if the body is no more than that
unique_ptr<LogicalOperator> PlanOneCall(ClientContext &context, TableFunctionBindInput &input,
                                        const vector<Value> &inputs, TableIndex bind_index, vector<Identifier> &names) {
	if (input.table_function.GetName() == Identifier(PL_ROWS_VOLATILE)) {
		return nullptr;
	}
	auto call = ReadPlTableCall(context, inputs, PlHeader::TABLE_FUNCTION);
	CheckNotCalled(context, call.object.header.name);
	auto result = PlanPlBody(*input.binder, call, bind_index);
	auto &rows = call.signature.returns_rows;
	if (result && rows) {
		for (auto &column : StructType::GetChildTypes(*rows)) {
			names.push_back(column.first);
		}
	}
	return result;
}

//! SELECT row.a, row.b FROM (SELECT unnest(call(body, header, arguments)) AS row FROM <input>)
unique_ptr<LogicalOperator> PlanRows(ClientContext &context, TableFunctionBindInput &input, TableIndex bind_index,
                                     vector<Identifier> &names) {
	CheckDuckDBSource(DuckDB::SourceID());
	if (!input.input_plan || !*input.input_plan) {
		return PlanOneCall(context, input, input.inputs, bind_index, names);
	}
	// SELECT body, header, row(arguments), made by DuckDB of the arguments of our function
	auto &plan = *input.input_plan;
	if (plan->type != LogicalOperatorType::LOGICAL_PROJECTION || plan->expressions.size() != 3 ||
	    plan->expressions[2]->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		throw BinderException("a function of plducksql is called by its name only");
	}
	auto body = ExpressionExecutor::EvaluateScalar(context, *plan->expressions[0]);
	auto header_value = ExpressionExecutor::EvaluateScalar(context, *plan->expressions[1]);
	auto header = PlHeader::FromValue(header_value);
	CheckNotCalled(context, header.name);
	Value row;
	if (plan->children[0]->type == LogicalOperatorType::LOGICAL_DUMMY_SCAN && IsConsistent(*plan->expressions[2]) &&
	    plan->expressions[2]->IsFoldable() &&
	    ExpressionExecutor::TryEvaluateScalar(context, *plan->expressions[2], row)) {
		// a variable of a body around this one: its value is known, but DuckDB goes by the name that was written
		auto result = PlanOneCall(context, input, {body, header_value, row}, bind_index, names);
		if (result) {
			// DuckDB would put what is left here below the scan of the body
			plan.reset();
			return result;
		}
	}

	auto &binder = *input.binder;
	auto arguments = std::move(plan->expressions[2]->Cast<BoundFunctionExpression>().GetChildrenMutable());
	plan->expressions = std::move(arguments);
	plan->ResolveOperatorTypes();
	auto input_index = plan->Cast<LogicalProjection>().table_index;

	vector<unique_ptr<Expression>> children;
	children.push_back(make_uniq<BoundConstantExpression>(std::move(body)));
	children.push_back(make_uniq<BoundConstantExpression>(std::move(header_value)));
	for (idx_t i = 0; i < plan->types.size(); i++) {
		children.push_back(Column(plan->types[i], input_index, i));
	}
	FunctionBinder functions(binder);
	vector<unique_ptr<Expression>> call;
	call.push_back(functions.BindScalarFunction(
	    Identifier(DEFAULT_SCHEMA), Identifier(GetListFunction(input.table_function.GetName())), std::move(children)));
	auto list_type = call[0]->GetReturnType();
	auto row_type = ListType::GetChildType(list_type);

	auto call_index = binder.GenerateTableIndex();
	unique_ptr<LogicalOperator> calls = make_uniq<LogicalProjection>(call_index, std::move(call));
	calls->children.push_back(std::move(plan));

	auto unnest_index = binder.GenerateTableIndex();
	unique_ptr<LogicalOperator> rows = make_uniq<LogicalUnnest>(unnest_index);
	auto unnest = make_uniq<BoundUnnestExpression>(row_type);
	unnest->ChildMutable() = Column(list_type, call_index, 0);
	rows->expressions.push_back(std::move(unnest));
	rows->children.push_back(std::move(calls));

	vector<unique_ptr<Expression>> columns;
	for (auto &column : StructType::GetChildTypes(row_type)) {
		vector<unique_ptr<Expression>> field;
		field.push_back(Column(row_type, unnest_index, 0));
		field.push_back(make_uniq<BoundConstantExpression>(Value(column.first.GetIdentifierName())));
		columns.push_back(
		    functions.BindScalarFunction(Identifier(DEFAULT_SCHEMA), Identifier("struct_extract"), std::move(field)));
		names.push_back(column.first);
	}
	auto result = make_uniq<LogicalProjection>(bind_index, std::move(columns));
	result->children.push_back(std::move(rows));
	return std::move(result);
}

} // namespace

void RegisterPlTableFunctions(ExtensionLoader &loader) {
	for (auto name : {PL_ROWS_IMMUTABLE, PL_ROWS_STABLE, PL_ROWS_VOLATILE}) {
		TableFunctionSet set {Identifier(name)};
		for (auto &arguments : {vector<LogicalType> {LogicalType::VARCHAR, LogicalType::ANY},
		                        vector<LogicalType> {LogicalType::VARCHAR, LogicalType::ANY, LogicalType::ANY}}) {
			TableFunction function(arguments, nullptr, BindRows, InitRows);
			function.in_out_function = RunRows;
			function.bind_operator = PlanRows;
			set.AddFunction(std::move(function));
		}
		loader.RegisterFunction(std::move(set));
	}
}

} // namespace plducksql
