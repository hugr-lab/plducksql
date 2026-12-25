#include "pl_marks.hpp"

#include "pl_error.hpp"
#include "pl_query_walk.hpp"
#include "pl_table_variable.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/copy_query_node.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

#include <algorithm>

namespace plducksql {

namespace {

//! No user has a reason to write a name that begins like this, and none may: it would pass for a variable
constexpr const char *RESERVED = "0_plducksql";
constexpr const char *VARIABLE_MARK = "0_plducksql_name:";
constexpr const char *TABLE_MARK = "0_plducksql_table:";
//! The qualifier that is DuckDB's own word for a name that is not of a table
constexpr const char *NO_TABLE = "alias";

bool HasMark(const Identifier &name, const char *mark) {
	return StringUtil::StartsWith(name.GetIdentifierName(), mark);
}

Identifier WithoutMark(const Identifier &name, const char *mark) {
	return Identifier(name.GetIdentifierName().substr(string(mark).size()));
}

//! A variable around a place of the body
struct NamedVariable {
	Identifier name;
	//! Of its block or loop, may be empty
	Identifier label;
	//! It is a row, or may turn out to be one: x.y can be its field
	bool may_have_fields = false;
	bool is_table = false;
	//! FOUND and ROW_COUNT are not visible inside a query
	bool in_query = true;
	//! It is outside of the transaction around this place
	bool is_hidden = false;
};

using expression_set_t = reference_set_t<const ParsedExpression>;

//! Marks the names of one statement or expression, where DuckDB's own iterator finds expressions
class NameMarker : public PlQueryWalk {
public:
	explicit NameMarker(const vector<NamedVariable> &variables) : variables(variables) {
	}

	//! Of a hidden variable that is named, empty without one
	Identifier hidden;

public:
	void Expression(unique_ptr<ParsedExpression> &expression, bool in_query) {
		switch (expression->GetExpressionClass()) {
		case ExpressionClass::COLUMN_REF:
			return Name(expression, in_query);
		case ExpressionClass::PARAMETER:
			return Parameter(expression);
		case ExpressionClass::SUBQUERY:
			Query(*expression->Cast<SubqueryExpression>().SubqueryMutable()->node);
			break;
		case ExpressionClass::LAMBDA: {
			auto &lambda = expression->Cast<LambdaExpression>();
			if (lambda.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD) {
				// the JSON operator ->
				break;
			}
			// its parameters hide the variables
			auto outer_count = lambda_parameters.size();
			string error;
			for (auto &parameter : lambda.ExtractColumnRefExpressions(error)) {
				lambda_parameters.push_back(parameter.get().Cast<ColumnRefExpression>().ColumnNames()[0]);
			}
			Expression(lambda.RightMutable(), in_query);
			lambda_parameters.resize(outer_count);
			return;
		}
		default:
			break;
		}
		ParsedExpressionIterator::EnumerateChildren(
		    *expression, [&](unique_ptr<ParsedExpression> &child) { Expression(child, in_query); });
	}

	void CopiedTable(QualifiedName &name) override {
		Table(name, true);
	}

	//! A target is the variable also when a WITH has a table of its name
	bool Table(QualifiedName &name, bool is_target) {
		if (name.Path().size() != 1) {
			return false;
		}
		CheckReserved(name.Name());
		auto is_cte = std::find(tables_of_with.begin(), tables_of_with.end(), name.Name()) != tables_of_with.end();
		if (is_cte && !is_target) {
			return false;
		}
		optional_ptr<const NamedVariable> found;
		for (auto &variable : variables) {
			if (variable.is_table && variable.name == name.Name() && (!found || !variable.is_hidden)) {
				found = variable;
			}
		}
		if (!found) {
			return false;
		}
		if (found->is_hidden) {
			hidden = found->name;
			return false;
		}
		name = QualifiedName(MarkTableName(found->name));
		return true;
	}

private:
	void Expression(unique_ptr<ParsedExpression> &expression) override {
		Expression(expression, true);
	}

	void Query(QueryNode &node) override {
		auto outer_tables = tables_of_with;
		Collect(node);
		ParsedExpressionIterator::EnumerateQueryNodeChildren(node, [&](unique_ptr<ParsedExpression> &expression) {
			if (columns.find(*expression) != columns.end()) {
				CheckReserved(expression->Cast<ColumnRefExpression>().ColumnNames());
				return;
			}
			auto is_result = results.find(*expression) != results.end();
			auto name = is_result ? expression->GetName() : Identifier();
			auto count = marked;
			auto outer_aliases = std::move(visible_aliases);
			auto aliases = select_aliases.find(*expression);
			visible_aliases = aliases == select_aliases.end() ? vector<Identifier>() : aliases->second;
			auto with = with_around.find(*expression);
			tables_of_with = with == with_around.end() ? outer_tables : with->second;
			auto outer_do_update = in_do_update;
			in_do_update = do_update.find(*expression) != do_update.end();
			Expression(expression, true);
			in_do_update = outer_do_update;
			visible_aliases = std::move(outer_aliases);
			if (is_result && marked != count && !expression->HasAlias()) {
				// the column of the result keeps the name it would have
				expression->SetAlias(name);
			}
		});
		tables_of_with = std::move(outer_tables);
	}

	static void CheckReserved(const Identifier &name) {
		if (StringUtil::StartsWith(StringUtil::Lower(name.GetIdentifierName()), RESERVED)) {
			throw BinderException("a name cannot begin with \"%s\"", RESERVED);
		}
	}

	static void CheckReserved(const vector<Identifier> &names) {
		for (auto &name : names) {
			CheckReserved(name);
		}
	}

	//! It gives several columns, each with its own name
	static bool HasStar(const ParsedExpression &expression) {
		bool result = false;
		ParsedExpressionIterator::VisitExpression<StarExpression>(expression,
		                                                          [&](const StarExpression &) { result = true; });
		return result;
	}

	void Collect(unique_ptr<TableRef> &ref, bool is_target = false) {
		if (!ref) {
			return;
		}
		switch (ref->type) {
		case TableReferenceType::BASE_TABLE: {
			auto &table = ref->Cast<BaseTableRef>();
			auto name = table.Table();
			if (Table(table.GetQualifiedNameMutable(), is_target) && table.alias.empty()) {
				// t.x goes on to mean its column
				table.alias = name;
			}
			break;
		}
		case TableReferenceType::JOIN:
			Collect(ref->Cast<JoinRef>().left);
			Collect(ref->Cast<JoinRef>().right);
			break;
		case TableReferenceType::PIVOT:
			Collect(ref->Cast<PivotRef>().source);
			break;
		case TableReferenceType::SUBQUERY:
			Collect(*ref->Cast<SubqueryRef>().subquery->node);
			break;
		case TableReferenceType::SHOW_REF:
			if (ref->Cast<ShowRef>().query) {
				Collect(*ref->Cast<ShowRef>().query);
			}
			break;
		default:
			break;
		}
	}

	//! Looks at a query and all that DuckDB's iterator goes into by itself: marks the tables, and finds the expressions
	//! with rules of their own. ORDER BY x, GROUP BY x and DISTINCT ON (x) always mean a column; what a SELECT returns
	//! has a name to keep
	void Collect(QueryNode &node) {
		auto outer_count = tables_of_with.size();
		for (auto &entry : node.cte_map.map) {
			CheckReserved(entry.first);
			tables_of_with.push_back(entry.first);
		}
		if (tables_of_with.size() > outer_count) {
			// an inner query with a WITH of its own puts its list in place of this one
			ParsedExpressionIterator::EnumerateQueryNodeChildren(
			    node, [&](unique_ptr<ParsedExpression> &expression) { with_around[*expression] = tables_of_with; });
		}
		for (auto &entry : node.cte_map.map) {
			if (entry.second->query_node) {
				Collect(*entry.second->query_node);
			}
		}
		CollectModifiers(node);
		CollectParts(node);
		tables_of_with.resize(outer_count);
	}

	void CollectColumn(const unique_ptr<ParsedExpression> &expression) {
		if (expression->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			columns.insert(*expression);
		}
	}

	void CollectModifiers(QueryNode &node) {
		for (auto &modifier : node.modifiers) {
			if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
				for (auto &order : modifier->Cast<OrderModifier>().orders) {
					CollectColumn(order.expression);
				}
			} else if (modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
				for (auto &target : modifier->Cast<DistinctModifier>().distinct_on_targets) {
					CollectColumn(target);
				}
			}
		}
	}

	void CollectParts(QueryNode &node) {
		switch (node.type) {
		case QueryNodeType::SELECT_NODE: {
			auto &select = node.Cast<SelectNode>();
			Collect(select.from_table);
			for (auto &expression : select.select_list) {
				if (!HasStar(*expression)) {
					results.insert(*expression);
				}
			}
			for (auto &expression : select.groups.group_expressions) {
				CollectColumn(expression);
			}
			CollectAliases(select);
			break;
		}
		case QueryNodeType::SET_OPERATION_NODE:
			for (auto &child : node.Cast<SetOperationNode>().children) {
				Collect(*child);
			}
			break;
		case QueryNodeType::RECURSIVE_CTE_NODE:
			Collect(*node.Cast<RecursiveCTENode>().left);
			Collect(*node.Cast<RecursiveCTENode>().right);
			break;
		case QueryNodeType::INSERT_QUERY_NODE: {
			auto &insert = node.Cast<InsertQueryNode>();
			Table(insert.qualified_name, true);
			if (insert.select_statement) {
				Collect(*insert.select_statement->node);
			}
			Collect(insert.table_ref);
			if (insert.on_conflict_info && insert.on_conflict_info->set_info) {
				auto &set_info = *insert.on_conflict_info->set_info;
				for (auto &expression : set_info.expressions) {
					do_update.insert(*expression);
				}
				if (set_info.condition) {
					do_update.insert(*set_info.condition);
				}
			}
			break;
		}
		case QueryNodeType::UPDATE_QUERY_NODE:
			Collect(node.Cast<UpdateQueryNode>().table, true);
			Collect(node.Cast<UpdateQueryNode>().from_table);
			break;
		case QueryNodeType::DELETE_QUERY_NODE:
			Collect(node.Cast<DeleteQueryNode>().table, true);
			for (auto &table : node.Cast<DeleteQueryNode>().using_clauses) {
				Collect(table);
			}
			break;
		case QueryNodeType::MERGE_QUERY_NODE:
			Collect(node.Cast<MergeQueryNode>().target, true);
			Collect(node.Cast<MergeQueryNode>().source);
			break;
		case QueryNodeType::COPY_QUERY_NODE:
			if (node.Cast<CopyQueryNode>().info->select_statement) {
				Collect(*node.Cast<CopyQueryNode>().info->select_statement);
			}
			break;
		default:
			break;
		}
	}

	//! DuckDB lets the other parts of a SELECT use the names it gives to its results
	void CollectAliases(SelectNode &select) {
		vector<Identifier> aliases;
		for (auto &expression : select.select_list) {
			if (expression->HasAlias()) {
				aliases.push_back(expression->GetAlias());
			}
		}
		if (aliases.empty()) {
			return;
		}
		ParsedExpressionIterator::EnumerateQueryNodeModifiers(
		    select, [&](unique_ptr<ParsedExpression> &expression) { select_aliases[*expression] = aliases; });
		for (auto &expression : select.groups.group_expressions) {
			select_aliases[*expression] = aliases;
		}
		for (auto &clause : {reference<unique_ptr<ParsedExpression>>(select.where_clause),
		                     reference<unique_ptr<ParsedExpression>>(select.having),
		                     reference<unique_ptr<ParsedExpression>>(select.qualify)}) {
			if (clause.get()) {
				select_aliases[*clause.get()] = aliases;
			}
		}
		for (auto &expression : select.select_list) {
			// x + 1 AS x reads the variable
			auto others = aliases;
			if (expression->HasAlias()) {
				others.erase_at(NumericCast<idx_t>(std::find(others.begin(), others.end(), expression->GetAlias()) -
				                                   others.begin()));
			}
			select_aliases[*expression] = std::move(others);
		}
	}

	//! How many of the names are that of the variable, 2 with a label. A field of a row goes before a label of the same
	//! name
	idx_t Find(const vector<Identifier> &names, bool in_query, bool is_hidden,
	           optional_ptr<const NamedVariable> &result) const {
		idx_t matched = 0;
		for (auto &variable : variables) {
			if (variable.is_table || variable.is_hidden != is_hidden || (in_query && !variable.in_query)) {
				continue;
			}
			if (variable.name == names[0]) {
				// in a query r.x may be the column of a table, which a hidden record does not stand in the way of
				if (names.size() == 1 || (variable.may_have_fields && !(in_query && is_hidden))) {
					result = variable;
					return 1;
				}
				// without a query there are no tables: what is wrong with x.y is said when it is bound
				if (!in_query && matched == 0) {
					result = variable;
					matched = 1;
				}
			}
			if (names.size() > 1 && !variable.label.empty() && variable.label == names[0] &&
			    variable.name == names[1]) {
				result = variable;
				matched = 2;
			}
		}
		return matched;
	}

	void Name(unique_ptr<ParsedExpression> &expression, bool in_query) {
		auto &names = expression->Cast<ColumnRefExpression>().ColumnNamesMutable();
		CheckReserved(names);
		optional_ptr<const NamedVariable> variable;
		auto matched = Find(names, in_query, false, variable);
		if (matched == 0) {
			matched = Find(names, in_query, true, variable);
		}
		if (matched == 0) {
			return;
		}
		if (matched == 1 &&
		    std::find(lambda_parameters.begin(), lambda_parameters.end(), names[0]) != lambda_parameters.end()) {
			return;
		}
		auto is_result = matched == 1 &&
		                 std::find(visible_aliases.begin(), visible_aliases.end(), names[0]) != visible_aliases.end();
		if (variable->is_hidden) {
			if (!is_result) {
				hidden = variable->name;
			}
			return;
		}
		if (is_result) {
			throw BinderException(expression->GetQueryLocation(),
			                      "\"%s\" is both a variable and a result of the SELECT: rename one of them",
			                      names[0].GetIdentifierName());
		}
		Mark(names);
	}

	void Mark(vector<Identifier> &names) {
		names[0] = MarkVariableName(names[0]);
		if (in_do_update) {
			names.insert(names.begin(), Identifier(NO_TABLE));
		}
		marked++;
	}

	//! $1 or $day in the text of an EXECUTE, which gives them as variables of these names. Never a column
	void Parameter(unique_ptr<ParsedExpression> &expression) {
		auto &given = expression->Cast<ParameterExpression>().Identifier();
		vector<Identifier> names {Identifier("$" + given.GetIdentifierName())};
		auto variable = std::find_if(variables.begin(), variables.end(),
		                             [&](const NamedVariable &candidate) { return candidate.name == names[0]; });
		if (variable == variables.end()) {
			throw BinderException(expression->GetQueryLocation(), "there is no value %s: EXECUTE gives it with USING",
			                      names[0].GetIdentifierName());
		}
		if (variable->is_hidden) {
			hidden = variable->name;
			return;
		}
		Mark(names);
		auto result = make_uniq<ColumnRefExpression>(std::move(names));
		result->SetQueryLocation(expression->GetQueryLocation());
		result->SetAlias(expression->GetAlias());
		expression = std::move(result);
	}

	const vector<NamedVariable> &variables;
	idx_t marked = 0;
	//! Expressions with rules of their own, see Collect
	expression_set_t columns;
	expression_set_t results;
	expression_set_t do_update;
	bool in_do_update = false;
	reference_map_t<const ParsedExpression, vector<Identifier>> select_aliases;
	vector<Identifier> visible_aliases;
	vector<Identifier> lambda_parameters;
	//! The names of the WITH around the current place: they hide table variables
	vector<Identifier> tables_of_with;
	reference_map_t<const ParsedExpression, vector<Identifier>> with_around;
};

//! Goes through a body as the compiler does: a variable is visible behind its own value
class TreeMarker : public PlVisitor {
public:
	explicit TreeMarker(const PlSignature &signature) {
		for (auto &parameter : signature.parameters) {
			Declare(parameter.name, signature.name, MayHaveFields(parameter.type));
		}
		DeclareState();
	}

	//! The node that is looked at, for an error that names no place
	QueryLocation location;

	void VisitNode(PlNode &node) override {
		location = node.location;
		auto count = variables.size();
		switch (node.type) {
		case PlNodeType::BLOCK:
			Block(node.Cast<PlBlock>());
			break;
		case PlNodeType::LOOP:
			Loop(node.Cast<PlLoop>());
			break;
		case PlNodeType::TRANSACTION:
			Transaction(node.Cast<PlTransaction>());
			break;
		default:
			PlVisitor::VisitNode(node);
		}
		variables.resize(count);
	}

	void VisitHandler(PlHandler &handler) override {
		auto outer = variables;
		// also those that a transaction around this hides
		for (auto name : {"sqlstate", "sqlerrm"}) {
			variables.erase(
			    std::remove_if(variables.begin(), variables.end(),
			                   [&](const NamedVariable &variable) { return variable.name == Identifier(name); }),
			    variables.end());
			Declare(Identifier(name), Identifier(), false);
		}
		PlVisitor::VisitHandler(handler);
		variables = std::move(outer);
	}

	void VisitStatement(unique_ptr<SQLStatement> &statement) override {
		NameMarker marker(variables);
		if (statement->type == StatementType::INSERT_STATEMENT) {
			auto &insert = statement->Cast<InsertStatement>();
			auto row = GetSingleRow(insert);
			auto is_plain = row && insert.node->returning_list.empty() && !insert.node->on_conflict_info;
			if (is_plain && marker.Table(insert.node->qualified_name, true)) {
				// such a row needs no query
				for (auto &value : *row) {
					marker.Expression(value, false);
				}
				return CheckHidden(marker);
			}
		}
		if (marker.hidden.empty()) {
			marker.Statement(*statement);
		}
		// what a text calls $1 is a variable now
		statement->named_param_map.clear();
		CheckHidden(marker);
	}

	void VisitExpression(unique_ptr<ParsedExpression> &expression) override {
		NameMarker marker(variables);
		marker.Expression(expression, false);
		CheckHidden(marker);
	}

private:
	//! What DuckDB cannot tell without a catalog may be a row
	static bool MayHaveFields(const LogicalType &type) {
		switch (UnboundType::TryDefaultBind(type).id()) {
		case LogicalTypeId::STRUCT:
		case LogicalTypeId::INVALID:
		case LogicalTypeId::UNKNOWN:
		case LogicalTypeId::UNBOUND:
		case LogicalTypeId::ANY:
		case LogicalTypeId::SQLNULL:
			return true;
		default:
			return false;
		}
	}

	void Declare(const Identifier &name, const Identifier &label, bool may_have_fields, bool is_table = false) {
		NamedVariable variable;
		variable.name = name;
		variable.label = label;
		variable.may_have_fields = may_have_fields;
		variable.is_table = is_table;
		variables.push_back(std::move(variable));
	}

	void DeclareState() {
		for (auto name : {"found", "row_count"}) {
			Declare(Identifier(name), Identifier(), false);
			variables.back().in_query = false;
		}
	}

	void CheckHidden(const NameMarker &marker) const {
		if (!marker.hidden.empty()) {
			throw BinderException(
			    location,
			    "the variable \"%s\" is not visible in the transaction \"%s\": add it to USING, or write a column "
			    "of this name with its table",
			    marker.hidden.GetIdentifierName(), inside.GetIdentifierName());
		}
	}

	void Statements(pl_statements_t &statements) {
		for (auto &statement : statements) {
			VisitNode(*statement);
		}
	}

	void Block(PlBlock &block) {
		for (auto &variable : block.variables) {
			if (variable.is_transaction) {
				continue;
			}
			if (variable.value) {
				location = variable.location;
				VisitExpression(variable.value);
			}
			Declare(variable.name, block.label, !variable.is_table && MayHaveFields(variable.type), variable.is_table);
		}
		Statements(block.statements);
		for (auto &handler : block.handlers) {
			VisitHandler(handler);
		}
	}

	void Loop(PlLoop &loop) {
		if (loop.condition) {
			VisitExpression(loop.condition);
		}
		if (loop.query) {
			VisitStatement(loop.query);
		}
		if (loop.dynamic) {
			VisitDynamicSql(*loop.dynamic);
		}
		for (auto &target : loop.targets) {
			// a record that is declared around it is there already
			if (loop.by_column || !IsVisible(target)) {
				Declare(target, loop.label, true);
			}
		}
		Statements(loop.statements);
	}

	bool IsVisible(const Identifier &name) const {
		return std::any_of(variables.begin(), variables.end(),
		                   [&](const NamedVariable &variable) { return !variable.is_hidden && variable.name == name; });
	}

	void Transaction(PlTransaction &node) {
		if (node.kind == PlTransactionKind::BEGIN) {
			begun[node.name] = Cross(node.inputs);
			return;
		}
		if (node.kind == PlTransactionKind::COMMIT || node.kind == PlTransactionKind::ROLLBACK) {
			return;
		}
		auto crossing = Cross(node.inputs);
		for (auto &variable : Cross(node.outputs)) {
			crossing.push_back(variable);
		}
		if (node.kind == PlTransactionKind::AT) {
			for (auto &variable : begun[node.name]) {
				crossing.push_back(variable);
			}
		}
		auto outer = std::move(variables);
		variables = std::move(crossing);
		for (auto &variable : outer) {
			// FOUND and ROW_COUNT are there on both sides
			if (variable.in_query && !IsVisible(variable.name)) {
				variables.push_back(variable);
				variables.back().is_hidden = true;
			}
		}
		DeclareState();
		inside = node.name;
		Statements(node.statements);
		inside = Identifier();
		variables = std::move(outer);
	}

	//! They leave their labels behind
	vector<NamedVariable> Cross(const vector<Identifier> &names) const {
		vector<NamedVariable> result;
		for (auto &name : names) {
			for (auto &variable : variables) {
				if (variable.name == name) {
					result.push_back(variable);
					result.back().label = Identifier();
					break;
				}
			}
		}
		return result;
	}

	vector<NamedVariable> variables;
	//! What each transaction got with its BEGIN
	identifier_map_t<vector<NamedVariable>> begun;
	//! The transaction around the current place
	Identifier inside;
};

} // namespace

Identifier MarkVariableName(const Identifier &name) {
	return Identifier(VARIABLE_MARK + name.GetIdentifierName());
}

Identifier MarkTableName(const Identifier &name) {
	return Identifier(TABLE_MARK + name.GetIdentifierName());
}

bool IsInDoUpdate(const vector<Identifier> &names) {
	return names.size() > 1 && names[0] == Identifier(NO_TABLE) && HasMark(names[1], VARIABLE_MARK);
}

optional<vector<Identifier>> GetVariableNames(const vector<Identifier> &names) {
	auto result = names;
	if (IsInDoUpdate(names)) {
		result.erase_at(0);
	}
	if (!HasMark(result[0], VARIABLE_MARK)) {
		return {};
	}
	result[0] = WithoutMark(result[0], VARIABLE_MARK);
	return result;
}

optional<Identifier> GetTableVariable(const QualifiedName &name) {
	if (name.Path().size() != 1 || !HasMark(name.Name(), TABLE_MARK)) {
		return {};
	}
	return WithoutMark(name.Name(), TABLE_MARK);
}

string WithoutMarks(const string &text) {
	return StringUtil::Replace(StringUtil::Replace(text, VARIABLE_MARK, ""), TABLE_MARK, "");
}

void MarkPlNames(PlBlock &block, const string &body, const PlSignature &signature) {
	if (block.is_marked) {
		return;
	}
	TreeMarker marker(signature);
	ErrorData error;
	try {
		marker.VisitNode(block);
	} catch (std::exception &ex) {
		error = ErrorAtPlace(ex, marker.location, body, signature.name);
	}
	if (error.HasError()) {
		error.Throw();
	}
	block.is_marked = true;
}

} // namespace plducksql
