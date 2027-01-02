// What the steps of a body read and change, by the names in them: nothing is bound before control reaches it
#include "pl_effects.hpp"

#include "pl_operators.hpp"
#include "pl_storage.hpp"
#include "pl_variables.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/planner/binder.hpp"

#include <algorithm>

namespace plducksql {

bool IsReadingTableFunction(const Identifier &name) {
	static const identifier_set_t NAMES {
	    Identifier("range"),     Identifier("generate_series"), Identifier("unnest"),       Identifier("repeat"),
	    Identifier("read_csv"),  Identifier("read_csv_auto"),   Identifier("read_parquet"), Identifier("parquet_scan"),
	    Identifier("read_json"), Identifier("read_json_auto"),  Identifier("read_text"),    Identifier("read_blob"),
	    Identifier("glob")};
	return NAMES.count(name) > 0;
}

namespace {

bool IsCallOfPl(const Identifier &name) {
	static const identifier_set_t NAMES {Identifier(PL_CALL_IMMUTABLE), Identifier(PL_CALL_STABLE),
	                                     Identifier(PL_CALL_VOLATILE),  Identifier(PL_ROWS_IMMUTABLE),
	                                     Identifier(PL_ROWS_STABLE),    Identifier(PL_ROWS_VOLATILE)};
	return NAMES.count(name) > 0;
}

//! Goes through a statement, and the views and macros that it names
class StatementReader {
public:
	explicit StatementReader(ClientContext &context) : context(context) {
	}

	//! Whether every table is known that the statement reads or changes
	bool is_known = true;
	//! Whether it, or a function that it calls, may write. The latter makes it unknown too
	bool may_write = false;
	vector<vector<Identifier>> variables;
	identifier_set_t table_variables;
	identifier_set_t changed_table_variables;
	vector<QualifiedName> tables;
	vector<QualifiedName> changed_tables;

	void Statement(SQLStatement &statement) {
		switch (statement.type) {
		case StatementType::SELECT_STATEMENT:
		case StatementType::INSERT_STATEMENT:
		case StatementType::UPDATE_STATEMENT:
		case StatementType::DELETE_STATEMENT:
		case StatementType::MERGE_INTO_STATEMENT:
			break;
		default:
			// DDL, COPY, SET: what they touch is not only tables
			is_known = false;
		}
		PlStatementNames names;
		auto marked = LookAtStatement(statement, names);
		may_write = may_write || marked.writes;
		table_variables.insert(marked.tables.begin(), marked.tables.end());
		changed_table_variables.insert(marked.changed_tables.begin(), marked.changed_tables.end());
		for (auto &name : names.variables) {
			variables.push_back(std::move(name));
		}
		for (auto &name : names.tables) {
			Table(name);
			tables.push_back(std::move(name));
		}
		for (auto &name : names.changed_tables) {
			ChangedTable(name);
			changed_tables.push_back(std::move(name));
		}
		for (auto &name : names.functions) {
			Function(name);
		}
	}

	void Expression(const ParsedExpression &expression) {
		auto node = make_uniq<SelectNode>();
		node->select_list.push_back(expression.Copy());
		node->from_table = make_uniq<EmptyTableRef>();
		SelectStatement select;
		select.node = std::move(node);
		Statement(select);
	}

private:
	void Unknown() {
		is_known = false;
		may_write = true;
	}

	optional_ptr<CatalogEntry> Find(CatalogType type, const QualifiedName &name) const {
		return Catalog::GetEntry(context, EntryLookupInfo(type, name), OnEntryNotFound::RETURN_NULL);
	}

	//! A name that is not there may be one of a WITH, a file, or a table that the block is going to create
	void Table(const QualifiedName &name) {
		auto entry = Find(CatalogType::TABLE_ENTRY, name);
		if (entry && entry->type == CatalogType::VIEW_ENTRY && visited.insert(*entry).second) {
			auto query = entry->Cast<ViewCatalogEntry>().GetQuery().Copy();
			Statement(*query);
		}
	}

	void ChangedTable(const QualifiedName &name) {
		auto entry = Find(CatalogType::TABLE_ENTRY, name);
		if (!entry) {
			return;
		}
		if (entry->type != CatalogType::TABLE_ENTRY) {
			return Unknown();
		}
		auto &table = entry->Cast<TableCatalogEntry>();
		for (auto &constraint : table.GetConstraints()) {
			// it reads another table, or is read by one
			is_known = is_known && constraint->type != ConstraintType::FOREIGN_KEY;
		}
		table.ScanTriggers(table.ParentCatalog().GetCatalogTransaction(context),
		                   [&](CatalogEntry &) { is_known = false; });
		if (!visited.insert(*entry).second) {
			return;
		}
		for (auto &column : table.GetColumns().Logical()) {
			if (!column.Generated() && column.HasDefaultValue()) {
				Expression(column.DefaultValue());
			}
		}
	}

	void Function(const QualifiedName &name) {
		if (IsCallOfPl(name.Name())) {
			// its body is not looked at, but it only reads
			is_known = false;
			return;
		}
		auto in_from = Find(CatalogType::TABLE_MACRO_ENTRY, name);
		if (in_from && (in_from->type == CatalogType::TABLE_MACRO_ENTRY || !IsReadingTableFunction(name.Name()))) {
			// the catalog gives table functions here too, as range
			return Unknown();
		}
		if (name.Name() == Identifier("error")) {
			// volatile only to keep DuckDB from calling it too early. Any step may fail
			return;
		}
		auto entry = Find(CatalogType::SCALAR_FUNCTION_ENTRY, name);
		if (!entry) {
			if (!IsReadingTableFunction(name.Name())) {
				Unknown();
			}
			return;
		}
		if (entry->type == CatalogType::SCALAR_FUNCTION_ENTRY) {
			auto &functions = entry->Cast<ScalarFunctionCatalogEntry>().functions;
			for (idx_t i = 0; i < functions.Size(); i++) {
				if (functions.GetFunctionByOffset(i)->GetStability() == FunctionStability::VOLATILE) {
					// nextval is one. random() too, whose numbers depend on the order of the calls
					return Unknown();
				}
			}
		} else if (entry->type == CatalogType::MACRO_ENTRY && visited.insert(*entry).second) {
			for (auto &macro : entry->Cast<ScalarMacroCatalogEntry>().macros) {
				Expression(*macro->Cast<ScalarMacroFunction>().expression);
			}
		}
	}

	ClientContext &context;
	reference_set_t<CatalogEntry> visited;
};

//! Goes through the nodes. No variable has the name of one that is visible around it, so a name is enough
class NodeReader {
public:
	explicit NodeReader(ClientContext &context) : context(context), statements(context) {
	}

	//! The parameters are visible everywhere
	void AddParameters(const PlSignature &signature) {
		for (auto &parameter : signature.parameters) {
			scope.push_back({parameter.name, parameter.type});
		}
	}

	//! Takes the variables that are visible at the node. False: it is not below this one
	bool FindScope(const LogicalOperator &op, const LogicalOperator &node) {
		if (&op == &node) {
			return true;
		}
		auto outer = scope.size();
		Enter(op);
		for (auto &child : op.children) {
			if (FindScope(*child, node)) {
				return true;
			}
			Declare(*child);
		}
		scope.resize(outer);
		return false;
	}

	PlNodeEffects Read(const LogicalOperator &op) {
		Node(op);
		result.is_known = result.is_known && statements.is_known;
		result.may_leave = result.may_leave || !exits.empty();
		result.tables = std::move(statements.tables);
		result.changed_tables = std::move(statements.changed_tables);
		result.reads = ListNames(reads);
		result.sets = ListNames(sets);
		return std::move(result);
	}

private:
	static optional_ptr<const PlPlanNode> GetNode(const LogicalOperator &op) {
		auto pl = GetPl(op);
		if (!pl || pl->kind != PlNodeKind::STEP) {
			return nullptr;
		}
		return pl->Cast<LogicalPlNode>().node.get();
	}

	//! In the order of the names: that of the set is another one on each platform
	vector<PlUsedName> ListNames(const identifier_set_t &names) const {
		vector<PlUsedName> list;
		for (auto &name : names) {
			list.push_back({name, TypeOf(name)});
		}
		std::sort(list.begin(), list.end(), [](const PlUsedName &left, const PlUsedName &right) {
			return StringUtil::CILessThan(left.name.GetIdentifierName(), right.name.GetIdentifierName());
		});
		return list;
	}

	//! What is visible in all children
	void Enter(const LogicalOperator &op) {
		auto node = GetNode(op);
		if (!node) {
			return;
		}
		if (node->type == PlPlanType::LOOP) {
			for (auto &target : node->targets) {
				if (!IsVisible(target)) {
					scope.push_back({target, LogicalType(LogicalTypeId::UNKNOWN)});
				}
			}
		} else if (node->type == PlPlanType::TRY && !IsVisible(Identifier("sqlstate"))) {
			scope.push_back({Identifier("sqlstate"), LogicalType::VARCHAR});
			scope.push_back({Identifier("sqlerrm"), LogicalType::VARCHAR});
		}
	}

	//! What is visible after the child
	void Declare(const LogicalOperator &child) {
		auto node = GetNode(child);
		if (node && node->declared_type) {
			scope.push_back({node->targets[0], *node->declared_type});
		}
	}

	bool IsVisible(const Identifier &name) const {
		return std::any_of(scope.begin(), scope.end(),
		                   [&](const PlUsedName &variable) { return variable.name == name; });
	}

	LogicalType TypeOf(const Identifier &name) const {
		if (name == Identifier("found")) {
			return LogicalType::BOOLEAN;
		}
		if (name == Identifier("row_count")) {
			return LogicalType::BIGINT;
		}
		for (auto &variable : scope) {
			if (variable.name == name && variable.type.id() != PlVariable::RECORD &&
			    variable.type.id() != LogicalTypeId::UNKNOWN) {
				auto type = variable.type;
				Binder::CreateBinder(context)->BindLogicalType(type);
				return type;
			}
		}
		return LogicalType(LogicalTypeId::UNKNOWN);
	}

	void Node(const LogicalOperator &op) {
		auto node = GetNode(op);
		auto outer = scope.size();
		if (node) {
			Step(*node);
			if (node->declared_type) {
				// the node itself: nobody else declares what it sets
				Declare(op);
				outer = scope.size();
			}
		} else {
			result.is_known = false;
		}
		Enter(op);
		for (idx_t i = 0; i < op.children.size(); i++) {
			Node(*op.children[i]);
			Declare(*op.children[i]);
		}
		for (idx_t i = outer; i < scope.size(); i++) {
			reads.erase(scope[i].name);
			sets.erase(scope[i].name);
		}
		scope.resize(outer);
		if (node) {
			Leave(*node);
		}
	}

	void Step(const PlPlanNode &node) {
		switch (node.type) {
		case PlPlanType::BLOCK:
		case PlPlanType::ASSIGN:
		case PlPlanType::IF:
		case PlPlanType::LOOP:
		case PlPlanType::TABLE:
		case PlPlanType::TRY:
			break;
		case PlPlanType::RUN:
			sets.insert(Identifier("found"));
			sets.insert(Identifier("row_count"));
			break;
		case PlPlanType::EXIT:
			if (node.exit_kind == PlExitKind::RETURN) {
				result.may_leave = true;
			} else {
				exits.push_back(node.label);
			}
			break;
		case PlPlanType::RAISE:
			result.may_leave = true;
			break;
		default:
			// CALL, EXECUTE, named transactions
			result.is_known = false;
		}
		if (node.type != PlPlanType::LOOP || !node.by_column) {
			for (auto &target : node.targets) {
				sets.insert(target);
			}
		}
		if (node.expression) {
			statements.Expression(*node.expression);
		}
		for (auto &value : node.values) {
			statements.Expression(*value);
		}
		for (auto &argument : node.arguments) {
			statements.Expression(argument.GetExpression());
		}
		if (node.statement) {
			auto copy = node.statement->Copy();
			statements.Statement(*copy);
		}
		reads.insert(statements.table_variables.begin(), statements.table_variables.end());
		sets.insert(statements.changed_table_variables.begin(), statements.changed_table_variables.end());
		for (auto &names : statements.variables) {
			// label.name when the first one is no variable
			auto has_label = names.size() > 1 && !IsVisible(names[0]) && IsVisible(names[1]);
			reads.insert(names[has_label ? 1 : 0]);
		}
		statements.table_variables.clear();
		statements.changed_table_variables.clear();
		statements.variables.clear();
	}

	//! An EXIT of a loop or a block that is inside of the node does not leave it
	void Leave(const PlPlanNode &node) {
		auto is_loop = node.type == PlPlanType::LOOP;
		if (!is_loop && (node.type != PlPlanType::BLOCK || node.label.empty())) {
			return;
		}
		exits.erase(
		    std::remove_if(exits.begin(), exits.end(),
		                   [&](const Identifier &label) { return label.empty() ? is_loop : label == node.label; }),
		    exits.end());
	}

	ClientContext &context;
	StatementReader statements;
	PlNodeEffects result;
	vector<PlUsedName> scope;
	identifier_set_t reads;
	identifier_set_t sets;
	//! The labels of the EXIT and CONTINUE whose target was not met yet
	vector<Identifier> exits;
};

} // namespace

bool OnlyReads(ClientContext &context, SQLStatement &statement) {
	StatementReader reader(context);
	reader.Statement(statement);
	return statement.type == StatementType::SELECT_STATEMENT && !reader.may_write;
}

PlNodeEffects GetPlEffects(ClientContext &context, const LogicalPlRoot &root, const LogicalOperator &node) {
	NodeReader reader(context);
	reader.AddParameters(root.signature);
	if (!reader.FindScope(root, node)) {
		throw InvalidInputException("plducksql: the node is not in this plan");
	}
	return reader.Read(node);
}

} // namespace plducksql
