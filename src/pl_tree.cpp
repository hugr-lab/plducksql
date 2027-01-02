#include "pl_tree.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"

#include <algorithm>

namespace plducksql {

namespace {

unique_ptr<ParsedExpression> CopyOf(const unique_ptr<ParsedExpression> &expression) {
	return expression ? expression->Copy() : nullptr;
}

unique_ptr<SQLStatement> CopyOf(const unique_ptr<SQLStatement> &statement) {
	return statement ? statement->Copy() : nullptr;
}

unique_ptr<PlDynamicSql> CopyOf(const unique_ptr<PlDynamicSql> &dynamic) {
	return dynamic ? dynamic->Copy() : nullptr;
}

pl_statements_t CopyOf(const pl_statements_t &statements) {
	pl_statements_t result;
	for (auto &statement : statements) {
		result.push_back(statement->Copy());
	}
	return result;
}

void VisitAll(PlVisitor &visitor, pl_statements_t &statements) {
	for (auto &statement : statements) {
		visitor.VisitNode(*statement);
	}
}

void VisitOptional(PlVisitor &visitor, unique_ptr<ParsedExpression> &expression) {
	if (expression) {
		visitor.VisitExpression(expression);
	}
}

//! At most one of the two is set
void VisitQuery(PlVisitor &visitor, unique_ptr<SQLStatement> &query, unique_ptr<PlDynamicSql> &dynamic) {
	if (query) {
		visitor.VisitStatement(query);
	}
	if (dynamic) {
		visitor.VisitDynamicSql(*dynamic);
	}
}

} // namespace

void PlVisitor::VisitNode(PlNode &node) {
	node.VisitChildren(*this);
}

void PlVisitor::VisitHandler(PlHandler &handler) {
	VisitAll(*this, handler.statements);
}

void PlVisitor::VisitDynamicSql(PlDynamicSql &dynamic) {
	VisitExpression(dynamic.text);
	for (auto &input : dynamic.inputs) {
		VisitExpression(input.value);
	}
}

unique_ptr<PlDynamicSql> PlDynamicSql::Copy() const {
	auto result = make_uniq<PlDynamicSql>();
	result->location = location;
	result->text = text->Copy();
	for (auto &input : inputs) {
		result->inputs.push_back({input.name, input.value->Copy()});
	}
	result->outputs = outputs;
	result->platform = platform;
	return result;
}

string PlDynamicSql::ToString() const {
	vector<string> list;
	for (auto &input : inputs) {
		list.push_back((input.name.empty() ? "" : SQLIdentifier::ToString(input.name) + " => ") +
		               input.value->ToString());
	}
	for (auto &output : outputs) {
		list.push_back("OUT " + SQLIdentifier::ToString(output));
	}
	return text->ToString() + (list.empty() ? "" : " USING " + StringUtil::Join(list, ", "));
}

unique_ptr<PlNode> PlBlock::Copy() const {
	return CopyBlock();
}

unique_ptr<PlBlock> PlBlock::CopyBlock() const {
	auto result = make_uniq<PlBlock>(location);
	result->is_marked = is_marked;
	result->label = label;
	for (auto &variable : variables) {
		PlVariable copy;
		copy.name = variable.name;
		copy.location = variable.location;
		copy.type = variable.type;
		copy.is_table = variable.is_table;
		copy.is_shared = variable.is_shared;
		copy.in_memory = variable.in_memory;
		copy.is_transaction = variable.is_transaction;
		copy.database = variable.database;
		copy.value = CopyOf(variable.value);
		result->variables.push_back(std::move(copy));
	}
	result->statements = CopyOf(statements);
	for (auto &handler : handlers) {
		result->handlers.push_back({handler.location, handler.conditions, CopyOf(handler.statements)});
	}
	return result;
}

void PlBlock::VisitChildren(PlVisitor &visitor) {
	for (auto &variable : variables) {
		if (!variable.IsRecord() && !variable.is_transaction) {
			visitor.VisitType(variable.type);
		}
		VisitOptional(visitor, variable.value);
	}
	VisitAll(visitor, statements);
	for (auto &handler : handlers) {
		visitor.VisitHandler(handler);
	}
}

unique_ptr<PlNode> PlAssign::Copy() const {
	auto result = make_uniq<PlAssign>(location);
	result->targets = targets;
	result->expression = CopyOf(expression);
	result->query = CopyOf(query);
	result->dynamic = CopyOf(dynamic);
	return std::move(result);
}

void PlAssign::VisitChildren(PlVisitor &visitor) {
	VisitOptional(visitor, expression);
	VisitQuery(visitor, query, dynamic);
}

unique_ptr<PlNode> PlSql::Copy() const {
	auto result = make_uniq<PlSql>(location);
	result->statement = CopyOf(statement);
	return std::move(result);
}

void PlSql::VisitChildren(PlVisitor &visitor) {
	visitor.VisitStatement(statement);
}

unique_ptr<PlNode> PlIf::Copy() const {
	auto result = make_uniq<PlIf>(location);
	for (auto &branch : branches) {
		result->branches.push_back({CopyOf(branch.condition), CopyOf(branch.statements)});
	}
	return std::move(result);
}

void PlIf::VisitChildren(PlVisitor &visitor) {
	for (auto &branch : branches) {
		VisitOptional(visitor, branch.condition);
		VisitAll(visitor, branch.statements);
	}
}

unique_ptr<PlNode> PlLoop::Copy() const {
	auto result = make_uniq<PlLoop>(location);
	result->label = label;
	result->condition = CopyOf(condition);
	result->query = CopyOf(query);
	result->dynamic = CopyOf(dynamic);
	result->targets = targets;
	result->by_column = by_column;
	result->materialize = materialize;
	result->statements = CopyOf(statements);
	return std::move(result);
}

void PlLoop::VisitChildren(PlVisitor &visitor) {
	VisitOptional(visitor, condition);
	VisitQuery(visitor, query, dynamic);
	VisitAll(visitor, statements);
}

unique_ptr<PlNode> PlExit::Copy() const {
	auto result = make_uniq<PlExit>(location, kind);
	result->label = label;
	result->condition = CopyOf(condition);
	result->value = CopyOf(value);
	return std::move(result);
}

void PlExit::VisitChildren(PlVisitor &visitor) {
	VisitOptional(visitor, condition);
	VisitOptional(visitor, value);
}

unique_ptr<PlNode> PlRaise::Copy() const {
	auto result = make_uniq<PlRaise>(location);
	result->format = format;
	for (auto &value : values) {
		result->values.push_back(value->Copy());
	}
	result->code = CopyOf(code);
	result->is_again = is_again;
	return std::move(result);
}

void PlRaise::VisitChildren(PlVisitor &visitor) {
	for (auto &value : values) {
		visitor.VisitExpression(value);
	}
	VisitOptional(visitor, code);
}

unique_ptr<PlNode> PlReturnRows::Copy() const {
	auto result = make_uniq<PlReturnRows>(location);
	for (auto &value : values) {
		result->values.push_back(value->Copy());
	}
	result->query = CopyOf(query);
	result->dynamic = CopyOf(dynamic);
	return std::move(result);
}

void PlReturnRows::VisitChildren(PlVisitor &visitor) {
	for (auto &value : values) {
		visitor.VisitExpression(value);
	}
	VisitQuery(visitor, query, dynamic);
}

unique_ptr<PlNode> PlCall::Copy() const {
	auto result = make_uniq<PlCall>(location);
	result->name = name;
	result->target = target;
	result->returns_rows = returns_rows;
	for (auto &argument : arguments) {
		result->arguments.push_back(argument.Copy());
	}
	return std::move(result);
}

void PlCall::VisitChildren(PlVisitor &visitor) {
	for (auto &argument : arguments) {
		visitor.VisitExpression(argument.GetExpressionMutable());
	}
}

unique_ptr<PlNode> PlExecute::Copy() const {
	auto result = make_uniq<PlExecute>(location);
	result->dynamic = CopyOf(dynamic);
	return std::move(result);
}

void PlExecute::VisitChildren(PlVisitor &visitor) {
	visitor.VisitDynamicSql(*dynamic);
}

unique_ptr<PlNode> PlTransaction::Copy() const {
	auto result = make_uniq<PlTransaction>(location, kind);
	result->name = name;
	result->inputs = inputs;
	result->outputs = outputs;
	result->retries = retries;
	result->statements = CopyOf(statements);
	return std::move(result);
}

void PlTransaction::VisitChildren(PlVisitor &visitor) {
	VisitAll(visitor, statements);
}

namespace {

class TreeCheck : public PlVisitor {
public:
	explicit TreeCheck(const PlSignature &signature)
	    : has_value(signature.returns), has_rows(signature.returns_rows), is_procedure(signature.is_procedure),
	      is_text(signature.is_text), only_reads(signature.only_reads || (!is_procedure && (has_value || has_rows))) {
		for (auto &parameter : signature.parameters) {
			Declare(parameter.name, QueryLocation(), VariableKind::VALUE);
			variables.back().is_input = is_text && !parameter.GivesResult();
		}
	}

	void VisitNode(PlNode &node) override {
		// what a block or a loop declares is gone after it
		auto variable_count = variables.size();
		auto scope_count = scopes.size();
		switch (node.type) {
		case PlNodeType::BLOCK: {
			auto &block = node.Cast<PlBlock>();
			Enter(block.label, false, node.location);
			for (auto &variable : block.variables) {
				if (variable.is_shared && !is_procedure) {
					throw BinderException(variable.location,
					                      "SHARED needs a procedure: its calls of itself share the table");
				}
				if (variable.is_shared && !inside.empty()) {
					throw BinderException(variable.location,
					                      "SHARED is not allowed in a transaction: no other call sees the table");
				}
				if (variable.is_transaction) {
					CheckDeclared(variable);
				}
				Declare(variable.name, variable.location,
				        variable.is_transaction ? VariableKind::TRANSACTION
				        : variable.is_table     ? VariableKind::TABLE
				        : variable.IsRecord()   ? VariableKind::RECORD
				                                : VariableKind::VALUE);
			}
			break;
		}
		case PlNodeType::LOOP: {
			auto &loop = node.Cast<PlLoop>();
			Enter(loop.label, true, node.location);
			for (auto &target : loop.targets) {
				if (!loop.by_column && IsRecord(target)) {
					// the loop fills the one that is declared
					CheckTargets({target}, node.location);
					continue;
				}
				Declare(target, node.location, VariableKind::VALUE);
			}
			break;
		}
		case PlNodeType::ASSIGN: {
			auto &assign = node.Cast<PlAssign>();
			CheckTargets(assign.targets, node.location);
			if (assign.expression && IsTable(assign.targets[0])) {
				auto &name = assign.targets[0].GetIdentifierName();
				throw BinderException(
				    node.location, "the table variable \"%s\" takes the rows of a query: %s := SELECT ..", name, name);
			}
			break;
		}
		case PlNodeType::CALL: {
			auto &call = node.Cast<PlCall>();
			if (call.returns_rows) {
				CheckRows("RETURN QUERY", node.location);
			}
			if (!call.target.empty()) {
				CheckTargets({call.target}, node.location);
				if (IsRecord(call.target)) {
					throw BinderException(node.location, "the record \"%s\" cannot take a return code",
					                      call.target.GetIdentifierName());
				}
				if (IsTable(call.target)) {
					throw BinderException(node.location, "the table variable \"%s\" cannot take a return code",
					                      call.target.GetIdentifierName());
				}
			}
			break;
		}
		case PlNodeType::RETURN_ROWS:
			CheckRows(node.Cast<PlReturnRows>().values.empty() ? "RETURN QUERY" : "RETURN NEXT", node.location);
			break;
		case PlNodeType::EXIT:
			CheckExit(node.Cast<PlExit>());
			break;
		case PlNodeType::RAISE:
			CheckRaise(node.Cast<PlRaise>());
			break;
		case PlNodeType::TRANSACTION:
			return Transaction(node.Cast<PlTransaction>());
		default:
			break;
		}
		PlVisitor::VisitNode(node);
		for (idx_t i = variable_count; i < variables.size(); i++) {
			// the next block may have another one of this name
			if (variables[i].kind == VariableKind::TRANSACTION) {
				begun.erase(variables[i].name);
			}
		}
		variables.resize(variable_count);
		scopes.resize(scope_count);
	}

	void VisitHandler(PlHandler &handler) override {
		handler_count++;
		PlVisitor::VisitHandler(handler);
		handler_count--;
	}

	void VisitDynamicSql(PlDynamicSql &dynamic) override {
		identifier_set_t names;
		for (auto &input : dynamic.inputs) {
			if (!input.name.empty()) {
				CheckName(input.name, dynamic.location);
				CheckGivenOnce(names, input.name, dynamic.location);
			}
		}
		for (auto &output : dynamic.outputs) {
			CheckTargets({output}, dynamic.location);
			CheckGivenOnce(names, output, dynamic.location);
			if (IsRecord(output) || IsTable(output)) {
				throw BinderException(dynamic.location, "OUT gives a value, \"%s\" takes rows: %s := EXECUTE ..",
				                      output.GetIdentifierName(), output.GetIdentifierName());
			}
		}
		PlVisitor::VisitDynamicSql(dynamic);
	}

private:
	struct Scope {
		Identifier label;
		bool is_loop;
	};

	void Enter(const Identifier &label, bool is_loop, QueryLocation location) {
		if (!label.empty()) {
			for (auto &scope : scopes) {
				if (scope.label == label) {
					throw BinderException(location, "the label \"%s\" is already used around this place",
					                      label.GetIdentifierName());
				}
			}
		}
		scopes.push_back({label, is_loop});
	}

	enum class VariableKind : uint8_t { VALUE, RECORD, TABLE, TRANSACTION };

	struct Variable {
		Identifier name;
		VariableKind kind;
		//! It came in through USING
		bool is_input;
	};

	static void CheckGivenOnce(identifier_set_t &names, const Identifier &name, QueryLocation location) {
		if (!names.insert(name).second) {
			throw BinderException(location, "\"%s\" is given twice to the text of EXECUTE", name.GetIdentifierName());
		}
	}

	void CheckDeclared(const PlVariable &variable) const {
		if (only_reads) {
			throw BinderException(variable.location,
			                      "a function only reads: a transaction needs a procedure or a block");
		}
		if (!inside.empty()) {
			throw BinderException(variable.location,
			                      "a transaction cannot be declared in another one: call a procedure that does");
		}
	}

	void Transaction(PlTransaction &node) {
		if (!inside.empty()) {
			throw BinderException(node.location, "no other transaction can be used in \"%s\"",
			                      inside.GetIdentifierName());
		}
		auto entry = FindVariable(node.name);
		if (entry == variables.end() || entry->kind != VariableKind::TRANSACTION) {
			throw BinderException(node.location, "there is no transaction \"%s\": DECLARE %s TRANSACTION",
			                      node.name.GetIdentifierName(), node.name.GetIdentifierName());
		}
		vector<Variable> visible;
		for (auto &name : node.inputs) {
			AddCrossing(visible, name, node, true);
		}
		if (node.kind == PlTransactionKind::BEGIN) {
			auto known = begun.find(node.name);
			if (known != begun.end() && !HasSameNames(known->second, visible)) {
				throw BinderException(node.location,
				                      "each BEGIN \"%s\" needs the same USING: what AT sees depends on it",
				                      node.name.GetIdentifierName());
			}
			begun[node.name] = std::move(visible);
			return;
		}
		if (node.kind == PlTransactionKind::COMMIT || node.kind == PlTransactionKind::ROLLBACK) {
			return;
		}
		auto known = begun.find(node.name);
		auto is_whole = node.kind == PlTransactionKind::WHOLE;
		if (!is_whole && known == begun.end()) {
			throw BinderException(node.location, "AT \"%s\" needs a BEGIN %s above it", node.name.GetIdentifierName(),
			                      node.name.GetIdentifierName());
		}
		for (auto &name : node.outputs) {
			AddCrossing(visible, name, node, false);
		}
		// a whole one does not take what a BEGIN takes
		auto kept = is_whole ? vector<Variable>() : known->second;
		for (auto &given : kept) {
			for (auto &variable : visible) {
				if (variable.name == given.name) {
					throw BinderException(node.location, "\"%s\" is already in the USING of BEGIN \"%s\"",
					                      given.name.GetIdentifierName(), node.name.GetIdentifierName());
				}
			}
			visible.push_back(given);
		}
		// nothing else crosses the border: no variable, no label, no error
		std::swap(variables, visible);
		auto outer_scopes = std::move(scopes);
		scopes.clear();
		auto outer_handlers = handler_count;
		handler_count = 0;
		inside = node.name;
		PlVisitor::VisitNode(node);
		inside = Identifier();
		handler_count = outer_handlers;
		scopes = std::move(outer_scopes);
		std::swap(variables, visible);
	}

	static bool HasSameNames(const vector<Variable> &left, const vector<Variable> &right) {
		return left.size() == right.size() &&
		       std::equal(left.begin(), left.end(), right.begin(),
		                  [](const Variable &a, const Variable &b) { return a.name == b.name && a.kind == b.kind; });
	}

	void AddCrossing(vector<Variable> &visible, const Identifier &name, const PlTransaction &node,
	                 bool is_input) const {
		auto kind = VariableKind::VALUE;
		auto is_error = name == Identifier("sqlstate") || name == Identifier("sqlerrm");
		if (!is_input || !is_error || handler_count == 0) {
			auto entry = FindVariable(name);
			if (entry == variables.end()) {
				throw BinderException(node.location, "there is no variable \"%s\"", name.GetIdentifierName());
			}
			kind = entry->kind;
		}
		if (kind == VariableKind::TRANSACTION) {
			throw BinderException(node.location, "\"%s\" is a transaction, it has no value", name.GetIdentifierName());
		}
		for (auto &variable : visible) {
			if (variable.name == name) {
				throw BinderException(node.location,
				                      "\"%s\" is given twice: a variable goes in with USING or comes out "
				                      "with INTO",
				                      name.GetIdentifierName());
			}
		}
		visible.push_back({name, kind, is_input});
	}

	vector<Variable>::const_iterator FindVariable(const Identifier &name) const {
		return std::find_if(variables.begin(), variables.end(),
		                    [&](const Variable &variable) { return variable.name == name; });
	}

	bool IsVariable(const Identifier &name) const {
		return FindVariable(name) != variables.end();
	}

	bool IsRecord(const Identifier &name) const {
		auto entry = FindVariable(name);
		return entry != variables.end() && entry->kind == VariableKind::RECORD;
	}

	bool IsTable(const Identifier &name) const {
		auto entry = FindVariable(name);
		return entry != variables.end() && entry->kind == VariableKind::TABLE;
	}

	static void CheckName(const Identifier &name, QueryLocation location) {
		if (name == Identifier("found") || name == Identifier("row_count")) {
			throw BinderException(location, "\"%s\" tells what the last statement did, a variable needs another name",
			                      name.GetIdentifierName());
		}
		if (name == Identifier("sqlstate") || name == Identifier("sqlerrm")) {
			throw BinderException(location,
			                      "\"%s\" tells about the error in an EXCEPTION, a variable needs another name",
			                      name.GetIdentifierName());
		}
	}

	void Declare(const Identifier &name, QueryLocation location, VariableKind kind) {
		CheckName(name, location);
		if (IsVariable(name)) {
			throw BinderException(location, "the variable \"%s\" is already declared", name.GetIdentifierName());
		}
		variables.push_back({name, kind, false});
	}

	void CheckTargets(const vector<Identifier> &targets, QueryLocation location) const {
		for (idx_t i = 0; i < targets.size(); i++) {
			auto &target = targets[i];
			if (!IsVariable(target)) {
				throw BinderException(location, "there is no variable \"%s\"", target.GetIdentifierName());
			}
			auto entry = FindVariable(target);
			if (entry->kind == VariableKind::TRANSACTION) {
				throw BinderException(location, "\"%s\" is a transaction, it has no value", target.GetIdentifierName());
			}
			if (entry->is_input) {
				throw BinderException(location,
				                      "\"%s\" came in through USING and cannot be set: take a result out "
				                      "with INTO, from EXECUTE with OUT",
				                      target.GetIdentifierName());
			}
			if (targets.size() > 1 && IsRecord(target)) {
				throw BinderException(location, "the record \"%s\" takes a whole row: %s := (SELECT ..)",
				                      target.GetIdentifierName(), target.GetIdentifierName());
			}
			if (targets.size() > 1 && IsTable(target)) {
				throw BinderException(location, "the table variable \"%s\" takes whole rows: %s := SELECT ..",
				                      target.GetIdentifierName(), target.GetIdentifierName());
			}
			for (idx_t j = 0; j < i; j++) {
				if (targets[j] == target) {
					throw BinderException(location, "the variable \"%s\" is assigned twice",
					                      target.GetIdentifierName());
				}
			}
		}
	}

	void CheckRows(const char *words, QueryLocation location) const {
		if (!inside.empty()) {
			throw BinderException(location, "%s cannot leave the transaction \"%s\": take the rows out with INTO",
			                      words, inside.GetIdentifierName());
		}
		if (is_text) {
			throw BinderException(location, "%s cannot leave the text of an EXECUTE: use RETURN QUERY EXECUTE", words);
		}
		if (!has_rows) {
			throw BinderException(location, "%s needs RETURNS TABLE (..) in the header of its function or procedure",
			                      words);
		}
	}

	void CheckExit(const PlExit &exit) const {
		if (exit.kind == PlExitKind::RETURN) {
			if (!inside.empty()) {
				throw BinderException(exit.location, "RETURN cannot leave the transaction \"%s\"",
				                      inside.GetIdentifierName());
			}
			if (is_text) {
				throw BinderException(exit.location, "RETURN cannot leave the text of an EXECUTE");
			}
			if (has_value && !exit.value) {
				throw BinderException(exit.location, "RETURN in a function needs a value");
			}
			if (has_rows && !is_procedure && exit.value) {
				throw BinderException(exit.location, "RETURN ends a table function: its rows come from RETURN NEXT and "
				                                     "RETURN QUERY");
			}
			if (!has_value && !is_procedure && exit.value) {
				throw BinderException(exit.location, "RETURN gives a value only in a function or a procedure");
			}
			return;
		}
		string word = exit.kind == PlExitKind::EXIT ? "EXIT" : "CONTINUE";
		for (auto &scope : scopes) {
			if (exit.label.empty()) {
				if (scope.is_loop) {
					return;
				}
			} else if (scope.label == exit.label) {
				if (scope.is_loop || exit.kind == PlExitKind::EXIT) {
					return;
				}
				throw BinderException(exit.location, "CONTINUE needs a loop, \"%s\" is a block",
				                      exit.label.GetIdentifierName());
			}
		}
		if (!inside.empty()) {
			throw BinderException(exit.location, "%s cannot leave the transaction \"%s\"", word,
			                      inside.GetIdentifierName());
		}
		if (exit.label.empty()) {
			throw BinderException(exit.location, "%s without a label is allowed only in a loop", word);
		}
		throw BinderException(exit.location, "there is no label \"%s\" around this %s", exit.label.GetIdentifierName(),
		                      word);
	}

	void CheckRaise(const PlRaise &raise) const {
		if (raise.is_again) {
			if (handler_count == 0) {
				throw BinderException(raise.location,
				                      "RAISE without an error of its own is allowed only in an EXCEPTION");
			}
			return;
		}
		auto expected = SplitRaiseFormat(raise.format).size() - 1;
		if (raise.values.size() != expected) {
			throw BinderException(raise.location, "the format of RAISE takes %llu values, there are %llu", expected,
			                      raise.values.size());
		}
	}

	const bool has_value;
	const bool has_rows;
	const bool is_procedure;
	const bool is_text;
	const bool only_reads;
	vector<Variable> variables;
	vector<Scope> scopes;
	idx_t handler_count = 0;
	//! What each transaction got with its BEGIN
	identifier_map_t<vector<Variable>> begun;
	//! The transaction of the AT around the current place
	Identifier inside;
};

} // namespace

vector<string> SplitRaiseFormat(const string &format) {
	vector<string> result(1);
	for (idx_t i = 0; i < format.size(); i++) {
		if (format[i] != '%') {
			result.back() += format[i];
		} else if (i + 1 < format.size() && format[i + 1] == '%') {
			result.back() += format[i++];
		} else {
			result.emplace_back();
		}
	}
	return result;
}

bool PlParameter::IsAny() const {
	return type.id() == LogicalTypeId::ANY ||
	       (type.id() == LogicalTypeId::LIST && ListType::GetChildType(type).id() == LogicalTypeId::ANY);
}

LogicalType PlParameter::GetTargetType() const {
	return IsAny() ? LogicalType(LogicalTypeId::INVALID) : type;
}

void PlParameter::SetArgumentType(const LogicalType &argument) {
	if (!IsAny()) {
		return;
	}
	auto given = LogicalType::NormalizeType(argument);
	if (type.id() == LogicalTypeId::ANY || given.id() == LogicalTypeId::LIST) {
		type = std::move(given);
	} else if (given.id() == LogicalTypeId::ARRAY) {
		type = LogicalType::LIST(ArrayType::GetChildType(given));
	} else if (given.id() == LogicalTypeId::SQLNULL) {
		type = LogicalType::LIST(LogicalType::SQLNULL);
	} else {
		throw BinderException("the parameter \"%s\" takes a list, not %s", name.GetIdentifierName(), given.ToString());
	}
}

bool PlSignature::HasAny() const {
	for (auto &parameter : parameters) {
		if (parameter.IsAny()) {
			return true;
		}
	}
	return false;
}

void CheckPlTree(PlBlock &block, const PlSignature &signature) {
	TreeCheck check(signature);
	check.VisitNode(block);
}

} // namespace plducksql
