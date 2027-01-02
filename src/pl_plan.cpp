#include "pl_plan.hpp"

#include "pl_error.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"

namespace plducksql {

namespace {

unique_ptr<PlPlanNode> BuildNode(PlNode &node);

void BuildAll(pl_statements_t &statements, PlPlanNode &parent) {
	for (auto &statement : statements) {
		parent.children.push_back(BuildNode(*statement));
	}
}

unique_ptr<PlPlanNode> BuildRun(unique_ptr<SQLStatement> statement, QueryLocation location) {
	auto result = make_uniq<PlPlanNode>(PlPlanType::RUN, location);
	result->statement = std::move(statement);
	return result;
}

unique_ptr<PlPlanNode> BuildExecute(unique_ptr<PlDynamicSql> dynamic) {
	auto result = make_uniq<PlPlanNode>(PlPlanType::EXECUTE, dynamic->location);
	result->dynamic = std::move(dynamic);
	return result;
}

//! Adds what gives the rows, if the node has it
void AddQuery(PlPlanNode &parent, unique_ptr<SQLStatement> &query, unique_ptr<PlDynamicSql> &dynamic) {
	if (query) {
		parent.children.push_back(BuildRun(std::move(query), parent.location));
	}
	if (dynamic) {
		parent.children.push_back(BuildExecute(std::move(dynamic)));
	}
}

unique_ptr<PlPlanNode> BuildBlock(PlBlock &block) {
	auto result = make_uniq<PlPlanNode>(PlPlanType::BLOCK, block.location);
	result->label = block.label;
	// a block in a loop declares its variables anew at every turn, so NULL is assigned too
	for (auto &variable : block.variables) {
		if (variable.is_transaction) {
			auto transaction = make_uniq<PlPlanNode>(PlPlanType::TRANSACTION, variable.location);
			transaction->transaction = variable.name;
			transaction->database = variable.database;
			result->children.push_back(std::move(transaction));
			continue;
		}
		if (variable.is_table) {
			auto table = make_uniq<PlPlanNode>(PlPlanType::TABLE, variable.location);
			table->targets.push_back(variable.name);
			table->declared_type = variable.type;
			table->is_shared = variable.is_shared;
			table->in_memory = variable.in_memory;
			result->children.push_back(std::move(table));
			continue;
		}
		auto assign = make_uniq<PlPlanNode>(PlPlanType::ASSIGN, variable.location);
		assign->targets.push_back(variable.name);
		assign->declared_type = variable.type;
		assign->expression = std::move(variable.value);
		if (!assign->expression) {
			assign->expression = ConstantExpression::Null();
		}
		result->children.push_back(std::move(assign));
	}
	if (block.handlers.empty()) {
		BuildAll(block.statements, *result);
		return result;
	}
	// what DECLARE computes is not guarded by the handlers
	auto guarded = make_uniq<PlPlanNode>(PlPlanType::TRY, block.location);
	guarded->children.push_back(make_uniq<PlPlanNode>(PlPlanType::BLOCK, block.location));
	BuildAll(block.statements, *guarded->children.back());
	for (auto &handler : block.handlers) {
		guarded->children.push_back(make_uniq<PlPlanNode>(PlPlanType::BLOCK, handler.location));
		guarded->children.back()->conditions = handler.conditions;
		BuildAll(handler.statements, *guarded->children.back());
	}
	result->children.push_back(std::move(guarded));
	return result;
}

unique_ptr<PlPlanNode> BuildAssign(PlAssign &assign) {
	auto result = make_uniq<PlPlanNode>(PlPlanType::ASSIGN, assign.location);
	result->targets = assign.targets;
	result->expression = std::move(assign.expression);
	AddQuery(*result, assign.query, assign.dynamic);
	return result;
}

unique_ptr<PlPlanNode> BuildIf(PlIf &node) {
	auto result = make_uniq<PlPlanNode>(PlPlanType::IF, node.location);
	for (auto &branch : node.branches) {
		auto location = branch.condition ? branch.condition->GetQueryLocation() : node.location;
		auto block = make_uniq<PlPlanNode>(PlPlanType::BLOCK, location);
		block->is_else = !branch.condition;
		block->expression = std::move(branch.condition);
		BuildAll(branch.statements, *block);
		result->children.push_back(std::move(block));
	}
	return result;
}

unique_ptr<PlPlanNode> BuildLoop(PlLoop &loop) {
	auto result = make_uniq<PlPlanNode>(PlPlanType::LOOP, loop.location);
	result->label = loop.label;
	result->expression = std::move(loop.condition);
	result->targets = loop.targets;
	result->by_column = loop.by_column;
	result->materialize = loop.materialize;
	AddQuery(*result, loop.query, loop.dynamic);
	BuildAll(loop.statements, *result);
	return result;
}

unique_ptr<PlPlanNode> BuildExit(PlExit &exit) {
	auto result = make_uniq<PlPlanNode>(PlPlanType::EXIT, exit.location);
	result->exit_kind = exit.kind;
	result->label = exit.label;
	result->expression = std::move(exit.condition);
	if (exit.value) {
		result->values.push_back(std::move(exit.value));
	}
	return result;
}

unique_ptr<PlPlanNode> BuildRaise(PlRaise &raise) {
	auto result = make_uniq<PlPlanNode>(PlPlanType::RAISE, raise.location);
	result->format = raise.format;
	result->is_again = raise.is_again;
	result->expression = std::move(raise.code);
	result->values = std::move(raise.values);
	return result;
}

unique_ptr<PlPlanNode> BuildCall(PlCall &call) {
	auto result = make_uniq<PlPlanNode>(PlPlanType::CALL, call.location);
	result->procedure = call.name;
	result->returns_rows = call.returns_rows;
	if (!call.target.empty()) {
		result->targets.push_back(call.target);
	}
	result->arguments = std::move(call.arguments);
	return result;
}

unique_ptr<PlPlanNode> BuildRows(PlReturnRows &rows) {
	auto result = make_uniq<PlPlanNode>(PlPlanType::ROWS, rows.location);
	result->values = std::move(rows.values);
	AddQuery(*result, rows.query, rows.dynamic);
	return result;
}

unique_ptr<PlPlanNode> BuildTransaction(PlTransaction &node) {
	auto type = node.kind == PlTransactionKind::BEGIN    ? PlPlanType::BEGIN
	            : node.kind == PlTransactionKind::AT     ? PlPlanType::AT
	            : node.kind == PlTransactionKind::WHOLE  ? PlPlanType::WHOLE_TRANSACTION
	            : node.kind == PlTransactionKind::COMMIT ? PlPlanType::COMMIT
	                                                     : PlPlanType::ROLLBACK;
	auto result = make_uniq<PlPlanNode>(type, node.location);
	result->transaction = node.name;
	result->inputs = node.inputs;
	result->retries = node.retries;
	result->targets = node.outputs;
	BuildAll(node.statements, *result);
	return result;
}

unique_ptr<PlPlanNode> BuildNode(PlNode &node) {
	switch (node.type) {
	case PlNodeType::BLOCK:
		return BuildBlock(node.Cast<PlBlock>());
	case PlNodeType::ASSIGN:
		return BuildAssign(node.Cast<PlAssign>());
	case PlNodeType::SQL:
		return BuildRun(std::move(node.Cast<PlSql>().statement), node.location);
	case PlNodeType::IF:
		return BuildIf(node.Cast<PlIf>());
	case PlNodeType::LOOP:
		return BuildLoop(node.Cast<PlLoop>());
	case PlNodeType::EXIT:
		return BuildExit(node.Cast<PlExit>());
	case PlNodeType::RAISE:
		return BuildRaise(node.Cast<PlRaise>());
	case PlNodeType::CALL:
		return BuildCall(node.Cast<PlCall>());
	case PlNodeType::RETURN_ROWS:
		return BuildRows(node.Cast<PlReturnRows>());
	case PlNodeType::TRANSACTION:
		return BuildTransaction(node.Cast<PlTransaction>());
	case PlNodeType::EXECUTE:
		return BuildExecute(std::move(node.Cast<PlExecute>().dynamic));
	}
	throw InternalException("plducksql: unknown node of a body");
}

string Quoted(const Identifier &name) {
	return SQLIdentifier::ToString(name);
}

string LabelToString(const PlPlanNode &node) {
	return node.label.empty() ? "" : Quoted(node.label);
}

string NamesToString(const vector<Identifier> &names) {
	return StringUtil::Join(names, names.size(), ", ", [](const Identifier &name) { return Quoted(name); });
}

string TargetsToString(const PlPlanNode &node, bool brackets) {
	auto list = NamesToString(node.targets);
	return brackets ? "(" + list + ")" : list;
}

} // namespace

string PlPlanNode::TypeName() const {
	switch (type) {
	case PlPlanType::BLOCK:
		return "BLOCK";
	case PlPlanType::ASSIGN:
		return "ASSIGN";
	case PlPlanType::RUN:
		return "RUN";
	case PlPlanType::IF:
		return "IF";
	case PlPlanType::LOOP:
		return "LOOP";
	case PlPlanType::EXIT:
		return "EXIT";
	case PlPlanType::RAISE:
		return "RAISE";
	case PlPlanType::CALL:
		return "CALL";
	case PlPlanType::ROWS:
		return "ROWS";
	case PlPlanType::TABLE:
		return "TABLE";
	case PlPlanType::TRY:
		return "TRY";
	case PlPlanType::TRANSACTION:
		return "TRANSACTION";
	case PlPlanType::BEGIN:
		return "BEGIN";
	case PlPlanType::AT:
		return "AT";
	case PlPlanType::COMMIT:
		return "COMMIT";
	case PlPlanType::ROLLBACK:
		return "ROLLBACK";
	case PlPlanType::WHOLE_TRANSACTION:
		return "WHOLE TRANSACTION";
	case PlPlanType::EXECUTE:
		return "EXECUTE";
	case PlPlanType::FOREIGN:
		return "FOREIGN";
	}
	throw InternalException("plducksql: unknown node of a plan");
}

const child_list_t<LogicalType> &PlPlanNode::GetColumns() const {
	if (!declared_type) {
		throw InternalException("plducksql: a table variable without columns");
	}
	return StructType::GetChildTypes(*declared_type);
}

string PlPlanNode::ToString() const {
	switch (type) {
	case PlPlanType::BLOCK:
		if (is_else) {
			return "ELSE";
		}
		if (!conditions.empty()) {
			return "EXCEPTION WHEN " +
			       StringUtil::Join(conditions, conditions.size(), " OR ", [](const string &condition) {
				       return condition == PL_OTHERS ? "OTHERS" : "SQLSTATE " + SQLString::ToString(condition);
			       });
		}
		return expression ? "WHEN " + expression->ToString() : LabelToString(*this);
	case PlPlanType::ASSIGN: {
		auto result = TargetsToString(*this, targets.size() > 1);
		if (declared_type) {
			result += " " + (declared_type->id() == PlVariable::RECORD ? "RECORD" : declared_type->ToString());
		}
		return expression ? result + " := " + expression->ToString() : result;
	}
	case PlPlanType::RUN:
		return statement->ToString();
	case PlPlanType::EXECUTE:
		return dynamic->ToString();
	case PlPlanType::IF:
	case PlPlanType::TRY:
		return "";
	case PlPlanType::LOOP: {
		auto result = LabelToString(*this);
		string head;
		if (expression) {
			head = "WHILE " + expression->ToString();
		} else if (!targets.empty()) {
			head = "FOR " + TargetsToString(*this, by_column) + (materialize ? " MATERIALIZE" : "");
		}
		return result.empty() || head.empty() ? result + head : result + " " + head;
	}
	case PlPlanType::EXIT: {
		string result = "RETURN";
		if (exit_kind != PlExitKind::RETURN) {
			result = exit_kind == PlExitKind::EXIT ? "EXIT" : "CONTINUE";
		}
		if (!values.empty()) {
			result += " " + values[0]->ToString();
		}
		if (!label.empty()) {
			result += " " + Quoted(label);
		}
		return expression ? result + " WHEN " + expression->ToString() : result;
	}
	case PlPlanType::RAISE: {
		if (is_again) {
			return "";
		}
		auto result = SQLString::ToString(format);
		for (auto &value : values) {
			result += ", " + value->ToString();
		}
		return expression ? result + " USING ERRCODE = " + expression->ToString() : result;
	}
	case PlPlanType::TABLE: {
		auto &columns = GetColumns();
		return (is_shared ? "SHARED " : "") + Quoted(targets[0]) + " (" +
		       StringUtil::Join(columns, columns.size(), ", ",
		                        [](const pair<Identifier, LogicalType> &column) {
			                        return Quoted(column.first) + " " + column.second.ToString();
		                        }) +
		       ")" + (in_memory ? " IN MEMORY" : "");
	}
	case PlPlanType::TRANSACTION:
	case PlPlanType::BEGIN:
	case PlPlanType::AT:
	case PlPlanType::COMMIT:
	case PlPlanType::ROLLBACK:
	case PlPlanType::WHOLE_TRANSACTION:
		return Quoted(transaction) + (database.empty() ? "" : " ON " + Quoted(database)) +
		       (inputs.empty() ? "" : " USING " + NamesToString(inputs)) +
		       (targets.empty() ? "" : " INTO " + NamesToString(targets)) +
		       (retries == 0 ? "" : " RETRY " + std::to_string(retries));
	case PlPlanType::ROWS:
		return StringUtil::Join(values, values.size(), ", ",
		                        [](const unique_ptr<ParsedExpression> &value) { return value->ToString(); });
	case PlPlanType::CALL:
		return (returns_rows ? "RETURN QUERY " : "") + (targets.empty() ? "" : Quoted(targets[0]) + " := ") +
		       procedure.ToString() + "(" +
		       StringUtil::Join(arguments, arguments.size(), ", ",
		                        [](const FunctionArgument &argument) {
			                        auto name = argument.HasName() ? Quoted(argument.GetName()) + " => " : "";
			                        return name + argument.GetExpression().ToString();
		                        }) +
		       ")";
	case PlPlanType::FOREIGN:
		return "";
	}
	throw InternalException("plducksql: unknown node of a plan");
}

unique_ptr<PlPlanNode> BuildPlPlan(unique_ptr<PlBlock> block) {
	return BuildBlock(*block);
}

} // namespace plducksql
