// A loop that only inserts -> one INSERT. Everything that could give other rows or another error stays a loop
#include "pl_fold.hpp"

#include "pl_marks.hpp"
#include "pl_operators.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include <algorithm>

namespace plducksql {

namespace {

constexpr const char *ROWS = "plducksql_rows";

Identifier ColumnName(idx_t index) {
	return Identifier("c" + to_string(index));
}

optional_ptr<PlPlanNode> GetNode(LogicalOperator &op) {
	auto pl = GetPl(op);
	if (!pl || pl->kind != PlNodeKind::STEP) {
		return nullptr;
	}
	return *pl->Cast<LogicalPlNode>().node;
}

bool Holds(const vector<PlUsedName> &names, const Identifier &name) {
	return std::any_of(names.begin(), names.end(), [&](const PlUsedName &used) { return used.name == name; });
}

//! Whether it is one column: a star, or UNNEST of a STRUCT, may be several
bool IsOneColumn(const ParsedExpression &expression) {
	if (expression.GetExpressionClass() == ExpressionClass::STAR ||
	    expression.GetExpressionType() == ExpressionType::OPERATOR_UNPACK ||
	    (expression.GetExpressionClass() == ExpressionClass::FUNCTION &&
	     (expression.Cast<FunctionExpression>().FunctionName() == Identifier("unnest") ||
	      expression.Cast<FunctionExpression>().FunctionName() == Identifier("unlist")))) {
		return false;
	}
	bool result = true;
	ParsedExpressionIterator::EnumerateChildren(
	    expression, [&](const ParsedExpression &child) { result = result && IsOneColumn(child); });
	return result;
}

//! The names of the columns of a query, as far as its text says them: an empty one is not known. Nothing when even
//! their number is not
optional<vector<Identifier>> GetColumns(const QueryNode &query) {
	if (query.type == QueryNodeType::SET_OPERATION_NODE) {
		auto &children = query.Cast<SetOperationNode>().children;
		// BY NAME may have more columns than the first query
		if (children.empty() || query.Cast<SetOperationNode>().setop_type == SetOperationType::UNION_BY_NAME) {
			return {};
		}
		return GetColumns(*children[0]);
	}
	if (query.type != QueryNodeType::SELECT_NODE) {
		return {};
	}
	auto &select = query.Cast<SelectNode>();
	if (select.select_list.size() == 1 && select.select_list[0]->GetExpressionClass() == ExpressionClass::STAR &&
	    select.from_table && select.from_table->type == TableReferenceType::TABLE_FUNCTION) {
		// FOR i IN FROM range(10)
		auto &from = select.from_table->Cast<TableFunctionRef>();
		auto &name = from.function->Cast<FunctionExpression>().FunctionName();
		if (from.with_ordinality == OrdinalityType::WITHOUT_ORDINALITY &&
		    (name == Identifier("range") || name == Identifier("generate_series")) &&
		    select.select_list[0]->ToString() == "*") {
			return vector<Identifier> {Identifier()};
		}
	}
	vector<Identifier> result;
	for (auto &column : select.select_list) {
		if (!IsOneColumn(*column)) {
			return {};
		}
		if (column->HasAlias()) {
			result.push_back(column->GetAlias());
		} else if (column->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			result.push_back(column->Cast<ColumnRefExpression>().ColumnNames().back());
		} else {
			result.emplace_back();
		}
	}
	return result;
}

class Folder {
public:
	Folder(OptimizerExtensionInput &input, LogicalPlRoot &root) : context(input.context), root(root) {
	}

	void Run() {
		Value is_ordered;
		if (context.TryGetCurrentSetting(Identifier("preserve_insertion_order"), is_ordered) && !is_ordered.IsNull() &&
		    !BooleanValue::Get(is_ordered)) {
			return;
		}
		if (IsStable(root)) {
			Visit(*root.children[0]);
		}
	}

private:
	//! Whether names mean when the loop is reached what they mean now. The tables that the body makes are no harm: a
	//! table that is not there yet has neither a trigger nor a foreign key then
	bool IsStable(LogicalOperator &op) {
		auto pl = GetPl(op);
		if (!pl || pl->kind == PlNodeKind::FOREIGN) {
			return false;
		}
		auto node = GetNode(op);
		if (node) {
			switch (node->type) {
			case PlPlanType::CALL:
			case PlPlanType::EXECUTE:
				return false;
			case PlPlanType::TABLE:
				if (node->is_shared) {
					shared.insert(node->targets[0]);
				}
				break;
			case PlPlanType::RUN:
				if (!IsStable(*node->statement)) {
					return false;
				}
				break;
			default:
				break;
			}
		}
		return std::all_of(op.children.begin(), op.children.end(),
		                   [&](const unique_ptr<LogicalOperator> &child) { return IsStable(*child); });
	}

	static bool IsStable(SQLStatement &statement) {
		switch (statement.type) {
		case StatementType::SELECT_STATEMENT:
		case StatementType::INSERT_STATEMENT:
		case StatementType::UPDATE_STATEMENT:
		case StatementType::DELETE_STATEMENT:
		case StatementType::MERGE_INTO_STATEMENT:
		case StatementType::COPY_STATEMENT:
		case StatementType::DROP_STATEMENT:
			return true;
		case StatementType::CREATE_STATEMENT: {
			auto &info = *statement.Cast<CreateStatement>().info;
			if (info.type != CatalogType::TABLE_ENTRY) {
				return false;
			}
			auto &constraints = info.Cast<CreateTableInfo>().constraints;
			return std::none_of(constraints.begin(), constraints.end(), [](const unique_ptr<Constraint> &constraint) {
				return constraint->type == ConstraintType::FOREIGN_KEY;
			});
		}
		default:
			return false;
		}
	}

	void Visit(LogicalOperator &op) {
		for (auto &child : op.children) {
			Fold(child);
			auto node = GetNode(*child);
			// not into TRY: a handler would find the rows before the error today. Not into a transaction either
			if (node &&
			    (node->type == PlPlanType::BLOCK || node->type == PlPlanType::IF || node->type == PlPlanType::LOOP)) {
				Visit(*child);
			}
		}
	}

	void Fold(unique_ptr<LogicalOperator> &op) {
		auto loop = GetNode(*op);
		if (!loop || loop->type != PlPlanType::LOOP || loop->targets.empty() || op->children.size() != 2) {
			return;
		}
		auto query = GetNode(*op->children[0]);
		auto insert = GetNode(*op->children[1]);
		if (!query || !insert || query->type != PlPlanType::RUN || insert->type != PlPlanType::RUN ||
		    query->statement->type != StatementType::SELECT_STATEMENT ||
		    insert->statement->type != StatementType::INSERT_STATEMENT) {
			return;
		}
		auto &target = *insert->statement->Cast<InsertStatement>().node;
		auto values = target.GetValuesList();
		if (!values || values->values.size() != 1 || target.on_conflict_info || !target.returning_list.empty() ||
		    target.table_ref || target.default_values || !target.cte_map.map.empty() ||
		    target.column_order != InsertColumnOrder::INSERT_BY_POSITION) {
			return;
		}
		auto columns = GetColumns(*query->statement->Cast<SelectStatement>().node);
		if (!columns || (loop->by_column && columns->size() != loop->targets.size()) || !CanMove(*op, *loop)) {
			return;
		}
		// nothing is changed before all of it is sure
		used_columns.clear();
		vector<unique_ptr<ParsedExpression>> row;
		for (auto &value : values->values[0]) {
			row.push_back(value->Copy());
			if (!Replace(*row.back(), *loop, *columns)) {
				return;
			}
		}
		if (used_columns.size() != columns->size()) {
			// DuckDB would not compute one that nobody reads, and its error would be lost
			return;
		}
		auto from = make_uniq<SubqueryRef>(unique_ptr_cast<SQLStatement, SelectStatement>(std::move(query->statement)),
		                                   Identifier(ROWS));
		for (idx_t i = 0; i < columns->size(); i++) {
			from->column_name_alias.push_back(ColumnName(i));
		}
		auto select = make_uniq<SelectNode>();
		select->select_list = std::move(row);
		select->from_table = std::move(from);
		target.select_statement->node = std::move(select);
		auto folded = std::move(op->children[1]);
		op = std::move(folded);
	}

	//! Whether the query and the INSERT do not see each other, and nobody sees how far the loop came
	bool CanMove(LogicalOperator &op, const PlPlanNode &loop) {
		auto read = GetPlEffects(context, root, *op.children[0]);
		auto written = GetPlEffects(context, root, *op.children[1]);
		if (!read.is_known || !written.is_known || !read.changed_tables.empty() || !written.tables.empty()) {
			return false;
		}
		auto outside = GetPlEffects(context, root, op);
		for (auto &variable : loop.targets) {
			if (Holds(outside.sets, variable)) {
				// a RECORD from outside keeps the last row
				return false;
			}
		}
		auto table =
		    GetTableVariable(GetNode(*op.children[1])->statement->Cast<InsertStatement>().node->qualified_name);
		if (table) {
			// that of this call: after an error nobody has it
			return shared.count(*table) == 0 && !Holds(read.reads, *table);
		}
		// a procedure, or the text of an EXECUTE, does not know whether a handler around its call waits for the error
		return root.GetName() == "PL_DO" && written.changed_tables.size() == 1 &&
		       std::none_of(read.tables.begin(), read.tables.end(),
		                    [&](const QualifiedName &name) { return name.Name() == written.changed_tables[0].Name(); });
	}

	//! Lets a value of the row read the query instead of the variables of the loop. False: it means something else in a
	//! SELECT, or its variable has no column that is known
	bool Replace(ParsedExpression &expression, const PlPlanNode &loop, const vector<Identifier> &columns) {
		switch (expression.GetExpressionClass()) {
		case ExpressionClass::CONSTANT:
		case ExpressionClass::CAST:
		case ExpressionClass::COMPARISON:
		case ExpressionClass::CONJUNCTION:
		case ExpressionClass::CASE:
		case ExpressionClass::BETWEEN:
		case ExpressionClass::COLLATE:
		case ExpressionClass::TYPE:
			break;
		case ExpressionClass::OPERATOR:
			if (expression.GetExpressionType() == ExpressionType::OPERATOR_UNPACK) {
				return false;
			}
			break;
		case ExpressionClass::FUNCTION:
			if (!IsScalar(expression.Cast<FunctionExpression>())) {
				return false;
			}
			break;
		case ExpressionClass::COLUMN_REF:
			return Column(expression.Cast<ColumnRefExpression>(), loop, columns);
		default:
			return false;
		}
		bool result = true;
		ParsedExpressionIterator::EnumerateChildren(expression, [&](unique_ptr<ParsedExpression> &child) {
			result = result && Replace(*child, loop, columns);
		});
		return result;
	}

	//! sum(1) is an error in VALUES
	bool IsScalar(const FunctionExpression &call) {
		if (call.Filter() || call.Distinct() || (call.OrderBy() && !call.OrderBy()->orders.empty())) {
			return false;
		}
		auto entry =
		    Catalog::GetEntry(context, EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, call.GetQualifiedName()),
		                      OnEntryNotFound::RETURN_NULL);
		if (!entry) {
			return false;
		}
		if (entry->type != CatalogType::MACRO_ENTRY) {
			return entry->type == CatalogType::SCALAR_FUNCTION_ENTRY;
		}
		if (!macros.insert(*entry).second) {
			// in itself
			return false;
		}
		auto &versions = entry->Cast<ScalarMacroCatalogEntry>().macros;
		auto result = std::all_of(versions.begin(), versions.end(), [&](const unique_ptr<MacroFunction> &macro) {
			return IsScalar(*macro->Cast<ScalarMacroFunction>().expression);
		});
		macros.erase(*entry);
		return result;
	}

	bool IsScalar(const ParsedExpression &expression) {
		auto type = expression.GetExpressionClass();
		if (type == ExpressionClass::SUBQUERY || type == ExpressionClass::WINDOW || type == ExpressionClass::STAR ||
		    (type == ExpressionClass::FUNCTION && !IsScalar(expression.Cast<FunctionExpression>()))) {
			return false;
		}
		bool result = true;
		ParsedExpressionIterator::EnumerateChildren(
		    expression, [&](const ParsedExpression &child) { result = result && IsScalar(child); });
		return result;
	}

	bool Column(ColumnRefExpression &column, const PlPlanNode &loop, const vector<Identifier> &columns) {
		auto names = GetVariableNames(column.ColumnNames());
		if (!names) {
			// current_date
			return true;
		}
		auto target = std::find(loop.targets.begin(), loop.targets.end(), (*names)[0]);
		if (target == loop.targets.end()) {
			// label.variable may be one of the loop
			return names->size() == 1 ||
			       std::find(loop.targets.begin(), loop.targets.end(), (*names)[1]) == loop.targets.end();
		}
		// of a single column the variable is the value itself
		idx_t index = loop.by_column ? NumericCast<idx_t>(target - loop.targets.begin()) : 0;
		idx_t taken = 1;
		if (!loop.by_column && columns.size() > 1) {
			if (names->size() < 2 || std::count(columns.begin(), columns.end(), (*names)[1]) != 1) {
				return false;
			}
			index = NumericCast<idx_t>(std::find(columns.begin(), columns.end(), (*names)[1]) - columns.begin());
			taken = 2;
		}
		used_columns.insert(index);
		vector<Identifier> result {Identifier(ROWS), ColumnName(index)};
		result.insert(result.end(), names->begin() + NumericCast<int64_t>(taken), names->end());
		column.ColumnNamesMutable() = std::move(result);
		return true;
	}

	ClientContext &context;
	LogicalPlRoot &root;
	//! The SHARED tables of the body
	identifier_set_t shared;
	//! Those that are being looked into
	reference_set_t<CatalogEntry> macros;
	//! Of the query of the loop: those that the row reads
	unordered_set<idx_t> used_columns;
};

void FoldLoops(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	auto root = FindPlRoot(*plan);
	if (root) {
		Folder(input, *root).Run();
	}
}

class LoopFinder : public PlVisitor {
public:
	bool is_found = false;

	void VisitNode(PlNode &node) override {
		if (node.type == PlNodeType::LOOP) {
			auto &loop = node.Cast<PlLoop>();
			is_found =
			    is_found || (loop.query && loop.statements.size() == 1 && loop.statements[0]->type == PlNodeType::SQL &&
			                 loop.statements[0]->Cast<PlSql>().statement->type == StatementType::INSERT_STATEMENT);
		}
		PlVisitor::VisitNode(node);
	}
};

} // namespace

bool IsPlFold(const OptimizerExtension &extension) {
	return extension.pre_optimize_function == FoldLoops;
}

bool HasInsertLoop(PlBlock &block) {
	LoopFinder finder;
	finder.VisitNode(block);
	return finder.is_found;
}

void RegisterPlFold(ExtensionLoader &loader) {
	OptimizerExtension extension;
	extension.pre_optimize_function = FoldLoops;
	OptimizerExtension::Register(DBConfig::GetConfig(loader.GetDatabaseInstance()), std::move(extension));
}

} // namespace plducksql
