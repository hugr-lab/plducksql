#include "pl_program.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace plducksql {

namespace {

//! The table DuckDB finds the variables in. No user writes a name like this
constexpr const char *VARIABLES = "0_plducksql_variables";

struct VisibleVariable {
	Identifier name;
	idx_t slot;
};

//! DuckDB's own rules for names, with the variables as the only columns
class VariableBinder : public ExpressionBinder {
public:
	VariableBinder(Binder &binder, ClientContext &context, const vector<VisibleVariable> &variables)
	    : ExpressionBinder(binder, context), variables(variables) {
	}

protected:
	BindResult BindExpression(unique_ptr<ParsedExpression> &expr, idx_t depth, bool root_expression) override {
		switch (expr->GetExpressionClass()) {
		case ExpressionClass::SUBQUERY:
			throw NotImplementedException("DO: a query inside an expression is not implemented yet");
		case ExpressionClass::COLUMN_REF: {
			// binding takes the expression apart
			auto name = expr->Cast<ColumnRefExpression>().ColumnNames()[0];
			auto location = expr->GetQueryLocation();
			auto result = ExpressionBinder::BindExpression(expr, depth, root_expression);
			if (!result.HasError() || IsVariable(name)) {
				return result;
			}
			if (name == Identifier("found") || name == Identifier("row_count")) {
				throw NotImplementedException("DO: FOUND and ROW_COUNT are not implemented yet");
			}
			return BindResult(BinderException(location, "there is no variable \"%s\"", name.GetIdentifierName()));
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
			if (variable.name == name) {
				return true;
			}
		}
		return false;
	}

	const vector<VisibleVariable> &variables;
};

class Compiler {
public:
	Compiler(ClientContext &context, PlProgram &program) : context(context), program(program) {
	}

	void Compile(PlPlanNode &plan, const vector<PlParameter> &parameters) {
		for (auto &parameter : parameters) {
			Declare(parameter.name, parameter.type);
		}
		Node(plan);
	}

	//! The node being compiled, for an error that names no place
	QueryLocation location;

private:
	//! A block or a loop around the current place
	struct Scope {
		Identifier label;
		bool is_loop;
		idx_t start;
		//! The jumps to its end, which is not known yet
		vector<idx_t> leaving;
	};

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
			throw NotImplementedException("DO: a query in a block is not implemented yet");
		}
		throw InternalException("plducksql: unknown node of a plan");
	}

	void Nodes(vector<unique_ptr<PlPlanNode>> &nodes) {
		for (auto &node : nodes) {
			Node(*node);
		}
	}

	void Block(PlPlanNode &node) {
		auto variable_count = variables.size();
		Enter(node, false);
		Nodes(node.children);
		Leave();
		variables.resize(variable_count);
	}

	void Assign(PlPlanNode &node) {
		if (!node.expression) {
			throw NotImplementedException("DO: assignment from a query is not implemented yet");
		}
		auto &name = node.targets[0];
		PlStep step(PlStepType::ASSIGN, node.location);
		if (node.declared_type) {
			auto type = *node.declared_type;
			Binder::CreateBinder(context)->BindLogicalType(type);
			// the value does not see its own variable
			step.expressions.push_back(Bind(std::move(node.expression), type));
			step.slot = Declare(name, type);
		} else {
			step.slot = FindSlot(name);
			step.expressions.push_back(Bind(std::move(node.expression), program.slots[step.slot]));
		}
		program.steps.push_back(std::move(step));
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
			throw NotImplementedException("DO: FOR is not implemented yet");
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

	void Exit(PlPlanNode &node) {
		auto type = node.expression ? PlStepType::JUMP_WHEN : PlStepType::JUMP;
		auto jump = Jump(type, node.location, std::move(node.expression));
		auto &scope = FindScope(node);
		if (node.exit_kind == PlExitKind::CONTINUE) {
			program.steps[jump].target = scope.start;
		} else {
			scope.leaving.push_back(jump);
		}
	}

	void Raise(PlPlanNode &node) {
		PlStep step(PlStepType::RAISE, node.location);
		step.format = SplitRaiseFormat(node.format);
		for (auto &value : node.values) {
			step.expressions.push_back(Bind(std::move(value), LogicalType::VARCHAR));
		}
		program.steps.push_back(std::move(step));
	}

	//! Appends a jump, returns its place: the target may be set later
	idx_t Jump(PlStepType type, QueryLocation location, unique_ptr<ParsedExpression> condition = nullptr) {
		this->location = location;
		PlStep step(type, location);
		if (condition) {
			step.expressions.push_back(Bind(std::move(condition), LogicalType::BOOLEAN));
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

	idx_t Declare(const Identifier &name, const LogicalType &type) {
		program.slots.push_back(type);
		variables.push_back({name, program.slots.size() - 1});
		return variables.back().slot;
	}

	idx_t FindSlot(const Identifier &name) const {
		for (auto &variable : variables) {
			if (variable.name == name) {
				return variable.slot;
			}
		}
		throw InternalException("plducksql: assignment to an unknown variable");
	}

	unique_ptr<Expression> Bind(unique_ptr<ParsedExpression> expression, const LogicalType &type) {
		auto binder = Binder::CreateBinder(context);
		auto table_index = binder->GenerateTableIndex();
		vector<Identifier> names;
		vector<LogicalType> types;
		for (auto &variable : variables) {
			names.push_back(variable.name);
			types.push_back(program.slots[variable.slot]);
		}
		binder->bind_context.AddGenericBinding(table_index, Identifier(VARIABLES), names, types);
		VariableBinder expression_binder(*binder, context, variables);
		expression_binder.target_type = type;
		auto result = expression_binder.Bind(expression);
		ColumnsToSlots(result);
		for (auto &entry : binder->GetStatementProperties().modified_databases) {
			program.properties.modified_databases.insert(entry);
		}
		return result;
	}

	void ColumnsToSlots(unique_ptr<Expression> &expression) const {
		if (expression->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			auto &column = expression->Cast<BoundColumnRefExpression>();
			auto slot = variables[column.Binding().column_index].slot;
			expression = make_uniq<BoundReferenceExpression>(column.GetAlias(), column.GetReturnType(), slot);
			return;
		}
		ExpressionIterator::EnumerateChildren(*expression,
		                                      [&](unique_ptr<Expression> &child) { ColumnsToSlots(child); });
	}

	ClientContext &context;
	PlProgram &program;
	vector<VisibleVariable> variables;
	vector<Scope> scopes;
};

} // namespace

void ThrowAtPlace(std::exception &ex, QueryLocation location, const string &body) {
	ErrorData error(ex);
	switch (error.Type()) {
	case ExceptionType::INTERRUPT:
	case ExceptionType::INTERNAL:
	case ExceptionType::FATAL:
		// not a mistake of the block
		throw;
	default:
		break;
	}
	if (error.ExtraInfo().find("position") == error.ExtraInfo().end()) {
		error.AddQueryLocation(location);
	}
	error.AddErrorLocation(body);
	error.Throw();
}

unique_ptr<PlProgram> CompilePlPlan(ClientContext &context, unique_ptr<PlPlanNode> plan, const string &body,
                                    const vector<PlParameter> &parameters) {
	auto program = make_uniq<PlProgram>();
	program->body = body;
	Compiler compiler(context, *program);
	try {
		compiler.Compile(*plan, parameters);
	} catch (std::exception &ex) {
		ThrowAtPlace(ex, compiler.location, body);
	}
	return program;
}

} // namespace plducksql
