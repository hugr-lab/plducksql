#include "pl_variables.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/constants.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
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
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/planner_extension.hpp"

#include <algorithm>
#include <cstdlib>

namespace plducksql {

namespace {

//! The names of the parameters, which no user has a reason to write: this and the name of the variable
constexpr const char *PREFIX = "0_plducksql:";
//! .. or this, the length of the label, a colon, the label and the name
constexpr const char *LABEL_PREFIX = "0_plducksql_label:";
//! Around each variable in a query. DuckDB sends a whole query to an attached database as text before the names in it
//! are bound, but not one with a function of a local database. Once bound the call is gone. See also InsertValues
constexpr const char *LOCAL_FUNCTION = "plducksql_variable";

using expression_set_t = reference_set_t<const ParsedExpression>;

//! Finds the names of variables where DuckDB's own iterator finds expressions
class VariableMarker {
public:
	VariableMarker(SQLStatement &statement, const vector<PlQueryVariable> &variables,
	               optional_ptr<const vector<Value>> values, const Identifier &table)
	    : statement(statement), variables(variables), values(values), table(table) {
	}

	PlMarkedStatement result;

public:
	void Statement(SQLStatement &part) {
		result.writes = result.writes || part.type != StatementType::SELECT_STATEMENT;
		switch (part.type) {
		case StatementType::SELECT_STATEMENT:
			return Query(*part.Cast<SelectStatement>().node);
		case StatementType::INSERT_STATEMENT:
			return Query(*part.Cast<InsertStatement>().node);
		case StatementType::UPDATE_STATEMENT:
			return Query(*part.Cast<UpdateStatement>().node);
		case StatementType::DELETE_STATEMENT:
			return Query(*part.Cast<DeleteStatement>().node);
		case StatementType::MERGE_INTO_STATEMENT:
			return Query(*part.Cast<MergeIntoStatement>().node);
		case StatementType::COPY_STATEMENT:
			return Copy(*part.Cast<CopyStatement>().info);
		case StatementType::CREATE_STATEMENT: {
			// CREATE TABLE .. AS. What a view or a macro keeps would outlive the variable
			auto &info = *part.Cast<CreateStatement>().info;
			if (info.type == CatalogType::TABLE_ENTRY && info.Cast<CreateTableInfo>().query) {
				Query(*info.Cast<CreateTableInfo>().query->node);
			}
			return;
		}
		default:
			return;
		}
	}

	void Expression(unique_ptr<ParsedExpression> &expression, bool in_query) {
		switch (expression->GetExpressionClass()) {
		case ExpressionClass::COLUMN_REF:
			return Name(expression, in_query);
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

private:
	void Query(QueryNode &node) {
		Collect(node);
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [](unique_ptr<ParsedExpression> &) {},
		    [&](TableRef &ref) {
			    if (ref.type == TableReferenceType::SUBQUERY) {
				    Collect(*ref.Cast<SubqueryRef>().subquery->node);
			    } else if (ref.type == TableReferenceType::BASE_TABLE) {
				    AddBareName(result.tables, ref.Cast<BaseTableRef>().GetQualifiedName());
			    }
		    });
		ParsedExpressionIterator::EnumerateQueryNodeChildren(node, [&](unique_ptr<ParsedExpression> &expression) {
			if (columns.find(*expression) != columns.end()) {
				return;
			}
			auto is_result = results.find(*expression) != results.end();
			auto name = is_result ? expression->GetName() : Identifier();
			auto count = marked;
			auto outer_aliases = std::move(visible_aliases);
			auto aliases = select_aliases.find(*expression);
			visible_aliases = aliases == select_aliases.end() ? vector<Identifier>() : aliases->second;
			in_do_update = do_update.find(*expression) != do_update.end();
			Expression(expression, true);
			in_do_update = false;
			visible_aliases = std::move(outer_aliases);
			if (is_result && marked != count && !expression->HasAlias()) {
				// the column of the result keeps the name it would have
				expression->SetAlias(name);
			}
		});
	}

	static void AddBareName(identifier_set_t &names, const QualifiedName &name) {
		if (name.Path().size() == 1) {
			names.insert(name.Name());
		}
	}

	void AddChanged(const unique_ptr<TableRef> &table) {
		if (table && table->type == TableReferenceType::BASE_TABLE) {
			AddBareName(result.changed_tables, table->Cast<BaseTableRef>().GetQualifiedName());
		}
	}

	//! It gives several columns, each with its own name
	static bool HasStar(const ParsedExpression &expression) {
		bool result = false;
		ParsedExpressionIterator::VisitExpression<StarExpression>(expression,
		                                                          [&](const StarExpression &) { result = true; });
		return result;
	}

	//! ORDER BY x, GROUP BY x and DISTINCT ON (x) always mean a column; what a SELECT returns has a name to keep
	void Collect(QueryNode &node) {
		auto collect_column = [&](unique_ptr<ParsedExpression> &expression) {
			if (expression->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
				columns.insert(*expression);
			}
		};
		for (auto &modifier : node.modifiers) {
			if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
				for (auto &order : modifier->Cast<OrderModifier>().orders) {
					collect_column(order.expression);
				}
			} else if (modifier->type == ResultModifierType::DISTINCT_MODIFIER) {
				for (auto &target : modifier->Cast<DistinctModifier>().distinct_on_targets) {
					collect_column(target);
				}
			}
		}
		for (auto &entry : node.cte_map.map) {
			result.ctes.insert(entry.first);
			if (entry.second->query_node) {
				Collect(*entry.second->query_node);
			}
		}
		switch (node.type) {
		case QueryNodeType::SELECT_NODE:
		case QueryNodeType::SET_OPERATION_NODE:
		case QueryNodeType::RECURSIVE_CTE_NODE:
		case QueryNodeType::CTE_NODE:
			break;
		default:
			// INSERT and the like. A kind of node DuckDB adds later counts too
			result.writes = true;
			result.has_inner_write = true;
		}
		switch (node.type) {
		case QueryNodeType::SELECT_NODE: {
			auto &select = node.Cast<SelectNode>();
			for (auto &expression : select.select_list) {
				if (!HasStar(*expression)) {
					results.insert(*expression);
				}
			}
			for (auto &expression : select.groups.group_expressions) {
				collect_column(expression);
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
			AddBareName(result.changed_tables, insert.qualified_name);
			if (insert.select_statement) {
				Collect(*insert.select_statement->node);
			}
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
			AddChanged(node.Cast<UpdateQueryNode>().table);
			break;
		case QueryNodeType::DELETE_QUERY_NODE:
			AddChanged(node.Cast<DeleteQueryNode>().table);
			break;
		case QueryNodeType::MERGE_QUERY_NODE:
			AddChanged(node.Cast<MergeQueryNode>().target);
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

	void Copy(CopyInfo &info) {
		if (info.select_statement) {
			Query(*info.select_statement);
		} else {
			// COPY t TO reads it, but there is no query to read it with
			AddBareName(result.changed_tables, info.GetQualifiedName());
		}
		if (info.file_path_expression) {
			Expression(info.file_path_expression, true);
		}
		for (auto &option : info.parsed_options) {
			if (option.second) {
				Expression(option.second, true);
			}
		}
	}

	static Identifier LabelledParameter(const PlQueryVariable &variable) {
		auto &label = variable.label.GetIdentifierName();
		return Identifier(LABEL_PREFIX + to_string(label.size()) + ":" + label + variable.name.GetIdentifierName());
	}

	void Name(unique_ptr<ParsedExpression> &expression, bool in_query) {
		auto names = expression->Cast<ColumnRefExpression>().ColumnNames();
		idx_t index = 0;
		auto matched = FindVariable(names, variables, in_query, index);
		if (matched == 0) {
			return;
		}
		if (matched == 1 &&
		    std::find(lambda_parameters.begin(), lambda_parameters.end(), names[0]) != lambda_parameters.end()) {
			return;
		}
		auto &variable = variables[index];
		for (auto &visible_alias : visible_aliases) {
			if (matched == 1 && visible_alias == names[0]) {
				throw BinderException(expression->GetQueryLocation(),
				                      "\"%s\" is both a variable and a result of the SELECT: rename one of them",
				                      names[0].GetIdentifierName());
			}
		}
		auto alias = expression->GetAlias();
		auto location = expression->GetQueryLocation();
		auto parameter =
		    matched == 1 ? Identifier(PREFIX + variable.name.GetIdentifierName()) : LabelledParameter(variable);
		// DuckDB puts the table before each bare name of DO UPDATE SET. The qualifier "alias" is its own word for
		// a name that is not of a table
		expression = in_do_update ? make_uniq<ColumnRefExpression>(parameter, Identifier("alias"))
		                          : make_uniq<ColumnRefExpression>(parameter);
		expression->SetQueryLocation(location);
		if (values) {
			expression = ConstantExpression::FromValue((*values)[index]);
		} else if (!table.empty()) {
			expression = make_uniq<ColumnRefExpression>(parameter, table);
		} else {
			expression = MakeLocalExpression(std::move(expression));
		}
		expression->SetQueryLocation(location);
		for (idx_t i = matched; i < names.size(); i++) {
			vector<unique_ptr<ParsedExpression>> arguments;
			arguments.push_back(std::move(expression));
			arguments.push_back(ConstantExpression::String(names[i].GetIdentifierName()));
			expression = make_uniq<FunctionExpression>("struct_extract", std::move(arguments));
			expression->SetQueryLocation(location);
		}
		expression->SetAlias(alias);
		marked++;
		if (values) {
			return;
		}
		if (statement.named_param_map.emplace(parameter, statement.named_param_map.size() + 1).second) {
			result.used.push_back({parameter, index});
		}
	}

	SQLStatement &statement;
	const vector<PlQueryVariable> &variables;
	optional_ptr<const vector<Value>> values;
	const Identifier &table;
	idx_t marked = 0;
	//! Expressions with rules of their own, see Collect
	expression_set_t columns;
	expression_set_t results;
	expression_set_t do_update;
	bool in_do_update = false;
	reference_map_t<const ParsedExpression, vector<Identifier>> select_aliases;
	vector<Identifier> visible_aliases;
	vector<Identifier> lambda_parameters;
};

unique_ptr<Expression> TakeArgument(FunctionBindExpressionInput &input) {
	return std::move(input.children[0]);
}

void ReturnArgument(DataChunk &args, ExpressionState &, Vector &result) {
	result.Reference(args.data[0]);
}

bool IsVisible(Binder &binder, const Identifier &name) {
	for (auto &binding : binder.bind_context.GetBindingsList()) {
		if (binding->HasMatchingBinding(name) || binding->GetAlias() == name) {
			return true;
		}
	}
	return false;
}

//! DuckDB asks for a name that is no column, as it does for current_date
GetSQLValueFunctionReturnType BindVariable(PlannerExtensionInput &input, const string &column_name,
                                           unique_ptr<ParsedExpression> &result) {
	string name;
	// what must not be a column or a table here: the label when there is one
	string first_name;
	if (StringUtil::StartsWith(column_name, PREFIX)) {
		name = column_name.substr(string(PREFIX).size());
		first_name = name;
	} else if (StringUtil::StartsWith(column_name, LABEL_PREFIX)) {
		auto start = string(LABEL_PREFIX).size();
		auto colon = column_name.find(':', start);
		auto label_size = colon == string::npos ? 0 : std::strtoull(column_name.c_str() + start, nullptr, 10);
		if (label_size == 0 || label_size >= column_name.size() - colon) {
			return GetSQLValueFunctionReturnType::CONTINUE_BINDING;
		}
		first_name = column_name.substr(colon + 1, label_size);
		name = first_name + "." + column_name.substr(colon + 1 + label_size);
	} else {
		return GetSQLValueFunctionReturnType::CONTINUE_BINDING;
	}
	if (!input.binder.GetParameters() || !input.binder.StatementHasParameter(Identifier(column_name))) {
		throw BinderException("the variable \"%s\" cannot be used here", name);
	}
	auto conflict = IsVisible(input.binder, Identifier(first_name));
	for (auto &scope : input.binder.GetEnclosingScopes()) {
		conflict = conflict || IsVisible(scope.get().GetBinder(), Identifier(first_name));
	}
	if (conflict) {
		if (name != first_name) {
			throw BinderException(
			    "\"%s\" is both a label of the block and a column or a table of the query: rename one "
			    "of them",
			    first_name);
		}
		throw BinderException("\"%s\" is both a variable and a column or a table of the query: rename the variable, or "
		                      "write the column with its table and the variable with the label of its block",
		                      name);
	}
	auto parameter = make_uniq<ParameterExpression>();
	parameter->IdentifierMutable() = Identifier(column_name);
	result = std::move(parameter);
	return GetSQLValueFunctionReturnType::FINISH_BINDING;
}

} // namespace

idx_t FindVariable(const vector<Identifier> &names, const vector<PlQueryVariable> &variables, bool in_query,
                   idx_t &index) {
	idx_t matched = 0;
	for (idx_t i = 0; i < variables.size(); i++) {
		auto &variable = variables[i];
		if (in_query && !variable.in_query) {
			continue;
		}
		if (variable.name == names[0] && names.size() > 1 && variable.type.id() == LogicalTypeId::SQLNULL) {
			throw BinderException("the record \"%s\" has no row yet, assign one first: %s := (SELECT ..)",
			                      names[0].GetIdentifierName(), names[0].GetIdentifierName());
		}
		// with more names it is a field, or a column of a table with the name of the variable
		if (variable.name == names[0] && (names.size() == 1 || variable.type.id() == LogicalTypeId::STRUCT)) {
			index = i;
			return 1;
		}
		if (names.size() > 1 && !variable.label.empty() && variable.label == names[0] && variable.name == names[1]) {
			index = i;
			matched = 2;
		}
	}
	return matched;
}

PlMarkedStatement MarkVariables(SQLStatement &statement, const vector<PlQueryVariable> &variables, bool is_expression,
                                optional_ptr<const vector<Value>> values, const Identifier &table) {
	VariableMarker marker(statement, variables, values, table);
	if (is_expression) {
		auto &node = statement.Cast<SelectStatement>().node->Cast<SelectNode>();
		marker.Expression(node.select_list[0], false);
	} else {
		marker.Statement(statement);
	}
	return std::move(marker.result);
}

unique_ptr<ParsedExpression> MakeLocalExpression(unique_ptr<ParsedExpression> expression) {
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(std::move(expression));
	return make_uniq<FunctionExpression>(
	    QualifiedName(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA), Identifier(LOCAL_FUNCTION)),
	    std::move(arguments));
}

void RegisterPlVariables(ExtensionLoader &loader) {
	ScalarFunction local(LOCAL_FUNCTION, {LogicalType::ANY}, LogicalType::ANY, ReturnArgument);
	local.SetBindExpressionCallback(TakeArgument);
	// else a variable that is NULL would become a NULL without a type
	local.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	loader.RegisterFunction(std::move(local));
	PlannerExtension extension;
	extension.get_sql_value_function = BindVariable;
	PlannerExtension::Register(DBConfig::GetConfig(loader.GetDatabaseInstance()), std::move(extension));
}

} // namespace plducksql
