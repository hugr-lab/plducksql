#include "pl_variables.hpp"

#include "pl_inline.hpp"
#include "pl_marks.hpp"
#include "pl_query_walk.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/constants.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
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

//! Puts what DuckDB can bind in the place of the marked names, and looks at what the statement does
class VariableMarker : public PlQueryWalk {
public:
	//! Without the variables it only looks
	VariableMarker(SQLStatement &statement, optional_ptr<const vector<PlQueryVariable>> variables,
	               optional_ptr<const vector<Value>> values, const Identifier &table,
	               optional_ptr<PlStatementNames> seen = nullptr)
	    : statement(statement), visible(variables), values(values), table(table), seen(seen) {
	}

	PlMarkedStatement result;

private:
	void Expression(unique_ptr<ParsedExpression> &expression) override {
		if (expression->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			return Name(expression);
		}
		if (expression->GetExpressionClass() == ExpressionClass::SUBQUERY) {
			Query(*expression->Cast<SubqueryExpression>().SubqueryMutable()->node);
		}
		if (seen && expression->GetExpressionClass() == ExpressionClass::FUNCTION) {
			seen->functions.push_back(expression->Cast<FunctionExpression>().GetQualifiedName());
		}
		ParsedExpressionIterator::EnumerateChildren(*expression,
		                                            [&](unique_ptr<ParsedExpression> &child) { Expression(child); });
	}

	void Query(QueryNode &node) override {
		LookAt(node);
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [&](unique_ptr<ParsedExpression> &expression) { Expression(expression); },
		    [&](TableRef &ref) {
			    if (ref.type == TableReferenceType::SUBQUERY) {
				    LookAt(*ref.Cast<SubqueryRef>().subquery->node);
			    } else if (ref.type == TableReferenceType::BASE_TABLE) {
				    AddRead(ref.Cast<BaseTableRef>().GetQualifiedName());
			    }
		    });
	}

	void CopiedTable(QualifiedName &name) override {
		AddChanged(name);
	}

	//! Returns false for a table of the database
	static bool AddTable(identifier_set_t &names, const QualifiedName &name) {
		auto table = GetTableVariable(name);
		if (table) {
			names.insert(*table);
		}
		return table.has_value();
	}

	void AddRead(const QualifiedName &name) {
		if (!AddTable(result.tables, name) && seen) {
			seen->tables.push_back(name);
		}
	}

	void AddChanged(const QualifiedName &name) {
		if (!AddTable(result.changed_tables, name) && seen) {
			seen->changed_tables.push_back(name);
		}
	}

	void AddChanged(const unique_ptr<TableRef> &changed) {
		if (changed && changed->type == TableReferenceType::BASE_TABLE) {
			AddChanged(changed->Cast<BaseTableRef>().GetQualifiedName());
		}
	}

	//! Whether it changes something, and which table variables
	void LookAt(QueryNode &node) {
		for (auto &entry : node.cte_map.map) {
			if (entry.second->query_node) {
				LookAt(*entry.second->query_node);
			}
		}
		switch (node.type) {
		case QueryNodeType::SELECT_NODE:
		case QueryNodeType::CTE_NODE:
			return;
		case QueryNodeType::SET_OPERATION_NODE:
			for (auto &child : node.Cast<SetOperationNode>().children) {
				LookAt(*child);
			}
			return;
		case QueryNodeType::RECURSIVE_CTE_NODE:
			LookAt(*node.Cast<RecursiveCTENode>().left);
			LookAt(*node.Cast<RecursiveCTENode>().right);
			return;
		default:
			// INSERT and the like. A kind of node DuckDB adds later counts too
			result.writes = true;
			result.has_inner_write = true;
		}
		switch (node.type) {
		case QueryNodeType::INSERT_QUERY_NODE: {
			auto &insert = node.Cast<InsertQueryNode>();
			AddChanged(insert.qualified_name);
			if (insert.select_statement) {
				LookAt(*insert.select_statement->node);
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
				LookAt(*node.Cast<CopyQueryNode>().info->select_statement);
			}
			break;
		default:
			break;
		}
	}

	static Identifier LabelledParameter(const PlQueryVariable &variable) {
		auto &label = variable.label.GetIdentifierName();
		return Identifier(LABEL_PREFIX + to_string(label.size()) + ":" + label + variable.name.GetIdentifierName());
	}

	void Name(unique_ptr<ParsedExpression> &expression) {
		auto &written = expression->Cast<ColumnRefExpression>().ColumnNames();
		auto in_do_update = IsInDoUpdate(written);
		auto marked = GetVariableNames(written);
		if (marked && seen) {
			seen->variables.push_back(*marked);
		}
		if (!marked || !visible) {
			return;
		}
		auto &variables = *visible;
		auto names = std::move(*marked);
		idx_t index = 0;
		auto matched = FindVariable(names, variables, index);
		if (matched == 0) {
			throw BinderException(expression->GetQueryLocation(),
			                      "\"%s\" is a variable without fields: rename it, or give the table an alias",
			                      names[0].GetIdentifierName());
		}
		auto &variable = variables[index];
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
		if (values) {
			return;
		}
		if (statement.named_param_map.emplace(parameter, statement.named_param_map.size() + 1).second) {
			result.used.push_back({parameter, index});
		}
	}

	SQLStatement &statement;
	optional_ptr<const vector<PlQueryVariable>> visible;
	optional_ptr<const vector<Value>> values;
	const Identifier &table;
	optional_ptr<PlStatementNames> seen;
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
	auto value = FindInlinedVariable(input.context, Identifier(column_name));
	if (!value && (!input.binder.GetParameters() || !input.binder.StatementHasParameter(Identifier(column_name)))) {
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
	if (value) {
		result = ConstantExpression::FromValue(*value);
		return GetSQLValueFunctionReturnType::FINISH_BINDING;
	}
	auto parameter = make_uniq<ParameterExpression>();
	parameter->IdentifierMutable() = Identifier(column_name);
	result = std::move(parameter);
	return GetSQLValueFunctionReturnType::FINISH_BINDING;
}

} // namespace

idx_t FindVariable(const vector<Identifier> &names, const vector<PlQueryVariable> &variables, idx_t &index) {
	idx_t matched = 0;
	for (idx_t i = 0; i < variables.size(); i++) {
		auto &variable = variables[i];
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

PlMarkedStatement MarkVariables(SQLStatement &statement, const vector<PlQueryVariable> &variables,
                                optional_ptr<const vector<Value>> values, const Identifier &table) {
	VariableMarker marker(statement, variables, values, table);
	marker.result.writes = statement.type != StatementType::SELECT_STATEMENT;
	marker.Statement(statement);
	return std::move(marker.result);
}

PlMarkedStatement LookAtStatement(SQLStatement &statement, optional_ptr<PlStatementNames> names) {
	const Identifier no_table;
	VariableMarker marker(statement, nullptr, nullptr, no_table, names);
	marker.result.writes = statement.type != StatementType::SELECT_STATEMENT;
	marker.Statement(statement);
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
