#include "pl_grammar.hpp"

#include "pl_connection.hpp"
#include "pl_error.hpp"
#include "pl_executor.hpp"
#include "pl_function.hpp"
#include "pl_operators.hpp"
#include "pl_plan.hpp"
#include "pl_platform.hpp"
#include "pl_procedure.hpp"
#include "pl_program.hpp"
#include "pl_storage.hpp"

#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/peg/transformer/parse_result.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/extension_statement.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/planner/extension_callback.hpp"

namespace plducksql {

namespace {

constexpr const char *GRAMMAR = "plducksql";
constexpr const char *BODY_GRAMMAR = "plducksql_body";
constexpr const char *TEXT_GRAMMAR = "plducksql_text";

//===--------------------------------------------------------------------===//
// The statement
//===--------------------------------------------------------------------===//
struct BlockData : public ParserExtensionParseData {
	//! As it was written: only to show, the compiler reads the tree
	string body;
	unique_ptr<PlBlock> block;

	unique_ptr<ParserExtensionParseData> Copy() const override {
		auto result = make_uniq<BlockData>();
		result->body = body;
		result->block = block->CopyBlock();
		return std::move(result);
	}
	string ToString() const override {
		return "DO " + SQLString::ToString(body);
	}
};

struct RunOnceData : public TableFunctionData {
	explicit RunOnceData(shared_ptr<TableFunctionInfo> info) : info(std::move(info)) {
	}
	shared_ptr<TableFunctionInfo> info;
};

unique_ptr<FunctionData> BindRunOnce(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &return_types,
                                     vector<Identifier> &names) {
	// a statement has a column even when it returns nothing
	names = {Identifier("Success")};
	return_types = {LogicalType::BOOLEAN};
	return make_uniq<RunOnceData>(input.table_function.function_info);
}

ParserExtensionPlanResult PlanBlock(ParserExtensionInfo *, ClientContext &context,
                                    unique_ptr<ParserExtensionParseData> parse_data) {
	CheckDuckDBSource(DuckDB::SourceID());
	auto &data = parse_data->Cast<BlockData>();
	return PlanPlBlock(context, std::move(data.block), data.body);
}

unique_ptr<SQLStatement> MakeStatement(unique_ptr<BlockData> data) {
	ParserExtension extension;
	extension.plan_function = PlanBlock;
	return make_uniq<ExtensionStatement>(std::move(extension), std::move(data));
}

struct FunctionParseData : public ParserExtensionParseData {
	unique_ptr<PlFunctionDefinition> definition;

	unique_ptr<ParserExtensionParseData> Copy() const override {
		auto result = make_uniq<FunctionParseData>();
		result->definition = definition->Copy();
		return std::move(result);
	}
	string ToString() const override {
		return definition->ToString();
	}
};

struct CreateFunctionInfo : public TableFunctionInfo {
	unique_ptr<PlFunctionDefinition> definition;
};

void RunCreateFunction(ClientContext &context, TableFunctionInput &input, DataChunk &) {
	auto &info = input.bind_data->Cast<RunOnceData>().info->Cast<CreateFunctionInfo>();
	CreatePlFunction(context, *info.definition);
}

ParserExtensionPlanResult PlanCreateFunction(ParserExtensionInfo *, ClientContext &,
                                             unique_ptr<ParserExtensionParseData> parse_data) {
	CheckDuckDBSource(DuckDB::SourceID());
	auto info = make_shared_ptr<CreateFunctionInfo>();
	info->definition = std::move(parse_data->Cast<FunctionParseData>().definition);
	ParserExtensionPlanResult result;
	result.function = TableFunction("plducksql_create_function", {}, RunCreateFunction, BindRunOnce);
	result.function.function_info = std::move(info);
	return result;
}

struct DropData : public ParserExtensionParseData {
	QualifiedName name;
	bool if_exists = false;

	unique_ptr<ParserExtensionParseData> Copy() const override {
		auto result = make_uniq<DropData>();
		result->name = name;
		result->if_exists = if_exists;
		return std::move(result);
	}
	string ToString() const override {
		return string("DROP PROCEDURE ") + (if_exists ? "IF EXISTS " : "") + name.ToString();
	}
};

struct DropProcedureInfo : public TableFunctionInfo {
	QualifiedName name;
	bool if_exists;
};

void RunDrop(ClientContext &context, TableFunctionInput &input, DataChunk &) {
	auto &info = input.bind_data->Cast<RunOnceData>().info->Cast<DropProcedureInfo>();
	DropPlProcedure(context, info.name, info.if_exists);
}

ParserExtensionPlanResult PlanDrop(ParserExtensionInfo *, ClientContext &,
                                   unique_ptr<ParserExtensionParseData> parse_data) {
	CheckDuckDBSource(DuckDB::SourceID());
	auto &data = parse_data->Cast<DropData>();
	auto info = make_shared_ptr<DropProcedureInfo>();
	info->name = data.name;
	info->if_exists = data.if_exists;
	ParserExtensionPlanResult result;
	result.function = TableFunction("plducksql_drop_procedure", {}, RunDrop, BindRunOnce);
	result.function.function_info = std::move(info);
	return result;
}

optional_ptr<BlockData> GetBlockData(SQLStatement &statement) {
	if (statement.type == StatementType::EXPLAIN_STATEMENT) {
		// EXPLAIN ANALYZE runs it
		return GetBlockData(*statement.Cast<ExplainStatement>().stmt);
	}
	if (statement.type != StatementType::EXTENSION_STATEMENT) {
		return nullptr;
	}
	auto &extension_statement = statement.Cast<ExtensionStatement>();
	if (extension_statement.extension.plan_function != PlanBlock || !extension_statement.parse_data) {
		return nullptr;
	}
	return extension_statement.parse_data->Cast<BlockData>();
}

//===--------------------------------------------------------------------===//
// Parse results of the rules below -> the tree
//===--------------------------------------------------------------------===//
// PlReturnsTable <- 'TABLE' Parens(List(PlColumn)), and PlColumns in a body
child_list_t<LogicalType> ReadColumns(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &columns = PEGTransformerFactory::ExtractResultFromParens(parse_result.Cast<ListParseResult>().GetChild(1));
	child_list_t<LogicalType> result;
	identifier_set_t names;
	for (auto &column : PEGTransformerFactory::ExtractParseResultsFromList(columns)) {
		// PlColumn <- ColId Type
		auto &parts = column.get().Cast<ListParseResult>();
		auto name = transformer.Transform<Identifier>(parts.GetChild(0));
		if (!names.insert(name).second) {
			throw ParserException(parts.GetLocation(), "the column \"%s\" is there twice", name.GetIdentifierName());
		}
		result.emplace_back(std::move(name), transformer.Transform<LogicalType>(parts.GetChild(1)));
	}
	return result;
}

//! Lists what is allowed: a kind of statement DuckDB adds later is refused until someone looks at it
void CheckAllowed(const SQLStatement &statement, QueryLocation location) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
	case StatementType::INSERT_STATEMENT:
	case StatementType::UPDATE_STATEMENT:
	case StatementType::DELETE_STATEMENT:
	case StatementType::MERGE_INTO_STATEMENT:
	case StatementType::COPY_STATEMENT:
	case StatementType::CREATE_STATEMENT:
	case StatementType::ALTER_STATEMENT:
		return;
	case StatementType::DROP_STATEMENT:
		if (statement.Cast<DropStatement>().info->type == CatalogType::PREPARED_STATEMENT) {
			throw ParserException(location, "DEALLOCATE is not allowed in a block");
		}
		return;
	case StatementType::MULTI_STATEMENT:
		// DuckDB splits some statements, as ALTER TABLE .. ADD COLUMN with a computed default
		for (auto &part : statement.Cast<MultiStatement>().statements) {
			CheckAllowed(*part, location);
		}
		return;
	case StatementType::EXTENSION_STATEMENT:
		throw ParserException(location, "DO and statements of other extensions are not allowed in a block");
	default: {
		auto name = StringUtil::Replace(StatementTypeToString(statement.type), "_STATEMENT", "");
		throw ParserException(location, "%s is not allowed in a block", StringUtil::Replace(name, "_", " "));
	}
	}
}

//! A tree that the grammar did not make
class AllowedWalk : public PlVisitor {
public:
	void VisitNode(PlNode &node) override {
		location = node.location;
		PlVisitor::VisitNode(node);
	}
	void VisitStatement(unique_ptr<SQLStatement> &statement) override {
		CheckAllowed(*statement, location);
	}

private:
	QueryLocation location;
};

class TreeBuilder {
public:
	explicit TreeBuilder(PEGTransformer &transformer) : transformer(transformer) {
	}

	// PlBlock <- PlLabel? PlDeclare? 'BEGIN' PlStatement* PlException? 'END'
	unique_ptr<PlBlock> Block(ParseResult &parse_result) {
		auto &list = parse_result.Cast<ListParseResult>();
		auto result = make_uniq<PlBlock>(parse_result.GetLocation());
		result->label = Label(list.GetChild(0));
		auto &declare = list.Child<OptionalParseResult>(1);
		if (declare.HasResult()) {
			// PlDeclare <- 'DECLARE' PlVariable+
			auto &variables = declare.GetResult().Cast<ListParseResult>().Child<RepeatParseResult>(1);
			for (auto &variable : variables.GetChildren()) {
				result->variables.push_back(Variable(variable.get()));
			}
		}
		result->statements = Statements(list.GetChild(3));
		result->handlers = Handlers(list.GetChild(4));
		return result;
	}

	// PlText <- PlStatement+
	unique_ptr<PlBlock> Text(ParseResult &parse_result) {
		auto result = make_uniq<PlBlock>(parse_result.GetLocation());
		for (auto &statement : parse_result.Cast<ListParseResult>().Child<RepeatParseResult>(0).GetChildren()) {
			result->statements.push_back(Statement(statement.get()));
		}
		return result;
	}

private:
	// PlLabel <- '<<' ColId '>>'
	Identifier Label(ParseResult &parse_result) {
		auto &label = parse_result.Cast<OptionalParseResult>();
		return label.HasResult() ? Name(label.GetResult().Cast<ListParseResult>().GetChild(1)) : Identifier();
	}

	// PlLeavingBlock <- 'BEGIN' PlLeaving PlStatement* PlException? 'END' ';'
	unique_ptr<PlNode> LeavingBlock(ListParseResult &list, QueryLocation location) {
		auto stack = transformer.StackCheck();
		auto result = make_uniq<PlBlock>(location);
		result->statements.push_back(Statement(list.GetChild(1)));
		for (auto &statement : Statements(list.GetChild(2))) {
			result->statements.push_back(std::move(statement));
		}
		result->handlers = Handlers(list.GetChild(3));
		return std::move(result);
	}

	// PlException <- 'EXCEPTION' PlHandler+
	vector<PlHandler> Handlers(ParseResult &parse_result) {
		vector<PlHandler> result;
		auto &exception = parse_result.Cast<OptionalParseResult>();
		if (exception.HasResult()) {
			auto &handlers = exception.GetResult().Cast<ListParseResult>().Child<RepeatParseResult>(1);
			for (auto &handler : handlers.GetChildren()) {
				result.push_back(Handler(handler.get()));
			}
		}
		return result;
	}

	// PlHandler <- 'WHEN' PlCondition PlOrCondition* 'THEN' PlStatement*
	PlHandler Handler(ParseResult &parse_result) {
		auto &list = parse_result.Cast<ListParseResult>();
		PlHandler result;
		result.location = parse_result.GetLocation();
		result.conditions.push_back(Condition(list.GetChild(1)));
		auto &others = list.Child<OptionalParseResult>(2);
		if (others.HasResult()) {
			for (auto &other : others.GetResult().Cast<RepeatParseResult>().GetChildren()) {
				// PlOrCondition <- 'OR' PlCondition
				result.conditions.push_back(Condition(other.get().Cast<ListParseResult>().GetChild(1)));
			}
		}
		result.statements = Statements(list.GetChild(4));
		return result;
	}

	// PlCondition <- PlStateCondition / ColId
	string Condition(ParseResult &choice) {
		auto &condition = choice.Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult();
		string name;
		if (StringUtil::CIEquals(condition.Name(), "PlStateCondition")) {
			// PlStateCondition <- 'SQLSTATE' StringLiteral
			name = transformer.Transform<string>(condition.Cast<ListParseResult>().GetChild(1));
			if (name.size() != 5) {
				throw ParserException(condition.GetLocation(),
				                      "a SQLSTATE has five digits or capital letters, not '%s'", name);
			}
		} else {
			name = Name(condition).GetIdentifierName();
			if (StringUtil::CIEquals(name, PL_OTHERS)) {
				return PL_OTHERS;
			}
		}
		auto state = FindSqlState(name);
		if (state.empty()) {
			throw ParserException(condition.GetLocation(), "there is no kind of error \"%s\"", name);
		}
		return state;
	}

	// PlVariable <- PlSharedVariable / PlTableVariable / PlTransactionVariable / PlValueVariable
	PlVariable Variable(ParseResult &choice) {
		auto &parse_result = choice.Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult();
		auto &list = parse_result.Cast<ListParseResult>();
		PlVariable result;
		if (StringUtil::CIEquals(parse_result.Name(), "PlSharedVariable")) {
			// PlSharedVariable <- 'SHARED' PlTableVariable
			result = TableVariable(list.GetChild(1));
			result.is_shared = true;
			return result;
		}
		if (StringUtil::CIEquals(parse_result.Name(), "PlTableVariable")) {
			return TableVariable(parse_result);
		}
		if (StringUtil::CIEquals(parse_result.Name(), "PlTransactionVariable")) {
			// PlTransactionVariable <- ColId 'TRANSACTION' PlOn? ';'
			result.name = Name(list.GetChild(0));
			result.location = parse_result.GetLocation();
			result.is_transaction = true;
			auto &database = list.Child<OptionalParseResult>(2);
			if (database.HasResult()) {
				// PlOn <- 'ON' ColId
				result.database = Name(database.GetResult().Cast<ListParseResult>().GetChild(1));
			}
			return result;
		}
		// PlValueVariable <- ColId PlType PlValue? ';'
		result.name = Name(list.GetChild(0));
		result.location = parse_result.GetLocation();
		// PlType <- PlRecord / Type
		auto &type = list.Child<ListParseResult>(1).Child<ChoiceParseResult>(0).GetResult();
		result.type = StringUtil::CIEquals(type.Name(), "PlRecord") ? LogicalType(PlVariable::RECORD)
		                                                            : transformer.Transform<LogicalType>(type);
		auto &value = list.Child<OptionalParseResult>(2);
		if (value.HasResult()) {
			// PlValue <- ':=' Expression
			result.value = Expression(value.GetResult().Cast<ListParseResult>().GetChild(1));
		}
		return result;
	}

	// PlTableVariable <- ColId PlColumns PlInMemory? ';'
	PlVariable TableVariable(ParseResult &parse_result) {
		auto &list = parse_result.Cast<ListParseResult>();
		PlVariable result;
		result.name = Name(list.GetChild(0));
		result.location = parse_result.GetLocation();
		result.is_table = true;
		result.in_memory = list.Child<OptionalParseResult>(2).HasResult();
		result.type = LogicalType::STRUCT(ReadColumns(transformer, list.GetChild(1)));
		return result;
	}

	pl_statements_t Statements(ParseResult &parse_result) {
		// a statement may hold statements: the limit is that of nested expressions
		auto stack = transformer.StackCheck();
		pl_statements_t result;
		auto &statements = parse_result.Cast<OptionalParseResult>();
		if (statements.HasResult()) {
			for (auto &statement : statements.GetResult().Cast<RepeatParseResult>().GetChildren()) {
				result.push_back(Statement(statement.get()));
			}
		}
		return result;
	}

	unique_ptr<PlNode> Statement(ParseResult &choice) {
		auto &parse_result = choice.Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult();
		auto &list = parse_result.Cast<ListParseResult>();
		auto location = parse_result.GetLocation();
		auto rule = [&](const char *name) {
			return StringUtil::CIEquals(parse_result.Name(), name);
		};
		if (rule("PlInnerBlock")) {
			return Block(list.GetChild(0));
		}
		if (rule("PlLeavingBlock")) {
			return LeavingBlock(list, location);
		}
		if (rule("PlTransaction")) {
			throw ParserException(location,
			                      "a block runs in the transaction of its caller, it cannot begin or end that one: "
			                      "DECLARE t TRANSACTION, then BEGIN t and COMMIT t");
		}
		if (rule("PlWhole")) {
			return WholeTransaction(list, location);
		}
		if (rule("PlBegin") || rule("PlAt") || rule("PlAtStatement") || rule("PlCommitNamed") ||
		    rule("PlRollbackNamed")) {
			return Transaction(list, location);
		}
		if (rule("PlIf")) {
			return If(list, location);
		}
		if (rule("PlLoop") || rule("PlWhile") || rule("PlFor") || rule("PlForRow")) {
			return Loop(list, location);
		}
		if (rule("PlExit") || rule("PlContinue") || rule("PlReturn")) {
			return Exit(list, location);
		}
		if (rule("PlReturnNext") || rule("PlReturnQuery")) {
			return Rows(list, location);
		}
		if (rule("PlExecute")) {
			// PlExecute <- PlDynamic ';'
			auto result = make_uniq<PlExecute>(location);
			result->dynamic = Dynamic(list.GetChild(0));
			return std::move(result);
		}
		if (rule("PlAssignCall")) {
			// PlAssignCall <- ColId ':=' CallStatement ';'
			auto statement = transformer.Transform<unique_ptr<SQLStatement>>(list.GetChild(2));
			transformer.PivotEntryCheck("block");
			auto call = Call(statement->Cast<CallStatement>(), location);
			call->Cast<PlCall>().target = Name(list.GetChild(0));
			return call;
		}
		if (rule("PlReturnCall")) {
			// PlReturnCall <- 'RETURN' 'QUERY' CallStatement ';'
			auto statement = transformer.Transform<unique_ptr<SQLStatement>>(list.GetChild(2));
			transformer.PivotEntryCheck("block");
			auto call = Call(statement->Cast<CallStatement>(), location);
			call->Cast<PlCall>().returns_rows = true;
			return call;
		}
		if (rule("PlRaiseAgain")) {
			// PlRaiseAgain <- 'RAISE' ';'
			auto result = make_uniq<PlRaise>(location);
			result->is_again = true;
			return std::move(result);
		}
		if (rule("PlRaise")) {
			return Raise(list, location);
		}
		if (rule("PlAssignQuery") || rule("PlAssignRow") || rule("PlAssignExpression")) {
			return Assign(list, location);
		}
		// PlSql <- Statement ';'
		auto result = make_uniq<PlSql>(location);
		result->statement = transformer.Transform<unique_ptr<SQLStatement>>(list.GetChild(0));
		transformer.PivotEntryCheck("block");
		if (result->statement->type == StatementType::CALL_STATEMENT) {
			return Call(result->statement->Cast<CallStatement>(), location);
		}
		CheckAllowed(*result->statement, location);
		return std::move(result);
	}

	// PlCommitNamed <- 'COMMIT' ColId ';'
	// PlRollbackNamed <- 'ROLLBACK' ColId ';'
	// PlBegin <- 'BEGIN' ColId PlUsing? ';'
	// PlAt <- 'AT' ColId PlUsing? PlInto? 'DO' PlStatement* 'END' 'AT' ';'
	// PlAtStatement <- 'AT' ColId PlUsing? PlInto? PlStatement
	unique_ptr<PlNode> Transaction(ListParseResult &list, QueryLocation location) {
		auto is = [&](const char *name) {
			return StringUtil::CIEquals(list.Name(), name);
		};
		auto kind = is("PlBegin")           ? PlTransactionKind::BEGIN
		            : is("PlCommitNamed")   ? PlTransactionKind::COMMIT
		            : is("PlRollbackNamed") ? PlTransactionKind::ROLLBACK
		                                    : PlTransactionKind::AT;
		auto result = make_uniq<PlTransaction>(location, kind);
		result->name = Name(list.GetChild(1));
		if (kind == PlTransactionKind::BEGIN || kind == PlTransactionKind::AT) {
			result->inputs = CrossingNames(list.GetChild(2));
		}
		if (kind == PlTransactionKind::AT) {
			result->outputs = CrossingNames(list.GetChild(3));
			if (is("PlAt")) {
				result->statements = Statements(list.GetChild(5));
			} else {
				auto stack = transformer.StackCheck();
				result->statements.push_back(Statement(list.GetChild(4)));
			}
		}
		return std::move(result);
	}

	// PlWhole <- 'TRANSACTION' ColId PlUsing? PlInto? PlRetry? 'DO' PlStatement* PlException? 'END' 'TRANSACTION' ';'
	unique_ptr<PlNode> WholeTransaction(ListParseResult &list, QueryLocation location) {
		auto result = make_uniq<PlTransaction>(location, PlTransactionKind::WHOLE);
		result->name = Name(list.GetChild(1));
		result->inputs = CrossingNames(list.GetChild(2));
		result->outputs = CrossingNames(list.GetChild(3));
		auto &retry = list.Child<OptionalParseResult>(4);
		if (retry.HasResult()) {
			// PlRetry <- 'RETRY' NumberLiteral
			auto &number = retry.GetResult().Cast<ListParseResult>().GetChild(1);
			auto text = number.Cast<NumberParseResult>().number;
			uint32_t retries;
			if (!TryCast::Operation<string_t, uint32_t>(string_t(text), retries, true) ||
			    !StringUtil::CharacterIsDigit(text.back()) || StringUtil::Contains(text, ".")) {
				throw ParserException(number.GetLocation(), "RETRY needs a whole number, not %s", text);
			}
			result->retries = retries;
		}
		result->statements = Statements(list.GetChild(6));
		auto handlers = Handlers(list.GetChild(7));
		if (handlers.empty()) {
			return std::move(result);
		}
		// they run in the transaction of the caller when this one is undone: as those of a block around it
		auto block = make_uniq<PlBlock>(location);
		block->statements.push_back(std::move(result));
		block->handlers = std::move(handlers);
		return std::move(block);
	}

	// PlUsing <- 'USING' List(ColId)
	// PlInto <- 'INTO' List(ColId)
	vector<Identifier> CrossingNames(ParseResult &parse_result) {
		vector<Identifier> result;
		auto &names = parse_result.Cast<OptionalParseResult>();
		if (names.HasResult()) {
			auto &list = names.GetResult().Cast<ListParseResult>().GetChild(1);
			for (auto &name : PEGTransformerFactory::ExtractParseResultsFromList(list)) {
				result.push_back(Name(name.get()));
			}
		}
		return result;
	}

	static unique_ptr<PlNode> Call(CallStatement &statement, QueryLocation location) {
		auto result = make_uniq<PlCall>(location);
		auto &function = statement.function->Cast<FunctionExpression>();
		result->name = function.GetQualifiedName();
		result->arguments = std::move(function.GetArgumentsMutable());
		return std::move(result);
	}

	// PlIf <- 'IF' Expression 'THEN' PlStatement* PlElsif* PlElse? 'END' 'IF' ';'
	unique_ptr<PlNode> If(ListParseResult &list, QueryLocation location) {
		auto result = make_uniq<PlIf>(location);
		result->branches.push_back({Expression(list.GetChild(1)), Statements(list.GetChild(3))});
		auto &elsifs = list.Child<OptionalParseResult>(4);
		if (elsifs.HasResult()) {
			for (auto &elsif : elsifs.GetResult().Cast<RepeatParseResult>().GetChildren()) {
				// PlElsif <- 'ELSIF' Expression 'THEN' PlStatement*
				auto &parts = elsif.get().Cast<ListParseResult>();
				result->branches.push_back({Expression(parts.GetChild(1)), Statements(parts.GetChild(3))});
			}
		}
		auto &otherwise = list.Child<OptionalParseResult>(5);
		if (otherwise.HasResult()) {
			// PlElse <- 'ELSE' PlStatement*
			result->branches.push_back(
			    {nullptr, Statements(otherwise.GetResult().Cast<ListParseResult>().GetChild(1))});
		}
		return std::move(result);
	}

	unique_ptr<PlNode> Loop(ListParseResult &list, QueryLocation location) {
		auto result = make_uniq<PlLoop>(location);
		result->label = Label(list.GetChild(0));
		idx_t body = 2;
		if (StringUtil::CIEquals(list.Name(), "PlWhile")) {
			// PlWhile <- PlLabel? 'WHILE' Expression 'LOOP' PlStatement* 'END' 'LOOP' ';'
			result->condition = Expression(list.GetChild(2));
			body = 4;
		} else if (!StringUtil::CIEquals(list.Name(), "PlLoop")) {
			// PlFor <- PlLabel? 'FOR' ColId 'IN' PlMaterialize? PlQuery 'LOOP' PlStatement* 'END' 'LOOP' ';'
			result->by_column = StringUtil::CIEquals(list.Name(), "PlForRow");
			result->targets = Names(list.GetChild(2), result->by_column);
			result->materialize = list.Child<OptionalParseResult>(4).HasResult();
			Query(list.GetChild(5), result->query, result->dynamic);
			body = 7;
		}
		result->statements = Statements(list.GetChild(body));
		return std::move(result);
	}

	unique_ptr<PlNode> Exit(ListParseResult &list, QueryLocation location) {
		if (StringUtil::CIEquals(list.Name(), "PlReturn")) {
			// PlReturn <- 'RETURN' Expression? ';'
			auto result = make_uniq<PlExit>(location, PlExitKind::RETURN);
			auto &value = list.Child<OptionalParseResult>(1);
			if (value.HasResult()) {
				result->value = Expression(value.GetResult());
			}
			return std::move(result);
		}
		// PlExit <- 'EXIT' ColId? PlWhen? ';'
		auto kind = StringUtil::CIEquals(list.Name(), "PlExit") ? PlExitKind::EXIT : PlExitKind::CONTINUE;
		auto result = make_uniq<PlExit>(location, kind);
		auto &label = list.Child<OptionalParseResult>(1);
		if (label.HasResult()) {
			result->label = Name(label.GetResult());
		}
		auto &when = list.Child<OptionalParseResult>(2);
		if (when.HasResult()) {
			// PlWhen <- 'WHEN' Expression
			result->condition = Expression(when.GetResult().Cast<ListParseResult>().GetChild(1));
		}
		return std::move(result);
	}

	// PlReturnNext <- 'RETURN' 'NEXT' List(Expression) ';'
	// PlReturnQuery <- 'RETURN' 'QUERY' PlQuery ';'
	unique_ptr<PlNode> Rows(ListParseResult &list, QueryLocation location) {
		auto result = make_uniq<PlReturnRows>(location);
		if (StringUtil::CIEquals(list.Name(), "PlReturnQuery")) {
			Query(list.GetChild(2), result->query, result->dynamic);
		} else {
			for (auto &value : PEGTransformerFactory::ExtractParseResultsFromList(list.GetChild(2))) {
				result->values.push_back(Expression(value.get()));
			}
		}
		return std::move(result);
	}

	// PlRaise <- 'RAISE' 'EXCEPTION' StringLiteral PlRaiseValue* PlRaiseCode? ';'
	unique_ptr<PlNode> Raise(ListParseResult &list, QueryLocation location) {
		auto result = make_uniq<PlRaise>(location);
		result->format = transformer.Transform<string>(list.GetChild(2));
		auto &values = list.Child<OptionalParseResult>(3);
		if (values.HasResult()) {
			for (auto &value : values.GetResult().Cast<RepeatParseResult>().GetChildren()) {
				// PlRaiseValue <- ',' Expression
				result->values.push_back(Expression(value.get().Cast<ListParseResult>().GetChild(1)));
			}
		}
		auto &code = list.Child<OptionalParseResult>(4);
		if (code.HasResult()) {
			// PlRaiseCode <- 'USING' 'ERRCODE' '=' Expression
			result->code = Expression(code.GetResult().Cast<ListParseResult>().GetChild(3));
		}
		return std::move(result);
	}

	unique_ptr<PlNode> Assign(ListParseResult &list, QueryLocation location) {
		auto result = make_uniq<PlAssign>(location);
		result->targets = Names(list.GetChild(0), StringUtil::CIEquals(list.Name(), "PlAssignRow"));
		if (StringUtil::CIEquals(list.Name(), "PlAssignExpression")) {
			result->expression = Expression(list.GetChild(2));
		} else {
			Query(list.GetChild(2), result->query, result->dynamic);
		}
		return std::move(result);
	}

	Identifier Name(ParseResult &parse_result) {
		return transformer.Transform<Identifier>(parse_result);
	}

	vector<Identifier> Names(ParseResult &parse_result, bool brackets) {
		vector<Identifier> result;
		if (!brackets) {
			result.push_back(Name(parse_result));
			return result;
		}
		auto &names = PEGTransformerFactory::ExtractResultFromParens(parse_result);
		for (auto &name : PEGTransformerFactory::ExtractParseResultsFromList(names)) {
			result.push_back(Name(name.get()));
		}
		return result;
	}

	unique_ptr<ParsedExpression> Expression(ParseResult &parse_result) {
		auto result = transformer.Transform<unique_ptr<ParsedExpression>>(parse_result);
		transformer.PivotEntryCheck("block");
		return result;
	}

	// PlQuery <- PlDynamic / SelectStatement
	void Query(ParseResult &choice, unique_ptr<SQLStatement> &query, unique_ptr<PlDynamicSql> &dynamic) {
		auto &parse_result = choice.Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult();
		if (StringUtil::CIEquals(parse_result.Name(), "PlDynamic")) {
			dynamic = Dynamic(parse_result);
			if (!dynamic->outputs.empty()) {
				throw ParserException(parse_result.GetLocation(),
				                      "a query sets no variable: OUT needs EXECUTE as a statement of its own");
			}
			return;
		}
		query = transformer.Transform<unique_ptr<SQLStatement>>(parse_result);
		transformer.PivotEntryCheck("block");
	}

	// PlDynamic <- 'EXECUTE' Expression PlValues?
	unique_ptr<PlDynamicSql> Dynamic(ParseResult &parse_result) {
		auto &list = parse_result.Cast<ListParseResult>();
		auto result = make_uniq<PlDynamicSql>();
		result->location = parse_result.GetLocation();
		result->text = Expression(list.GetChild(1));
		auto &values = list.Child<OptionalParseResult>(2);
		if (!values.HasResult()) {
			return result;
		}
		// PlValues <- 'USING' List(PlUsedValue)
		auto &items = values.GetResult().Cast<ListParseResult>().GetChild(1);
		for (auto &item : PEGTransformerFactory::ExtractParseResultsFromList(items)) {
			// PlUsedValue <- PlOutVariable / PlNamedValue / Expression
			auto &value = item.get().Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult();
			if (StringUtil::CIEquals(value.Name(), "PlOutVariable")) {
				// PlOutVariable <- 'OUT' ColId
				result->outputs.push_back(Name(value.Cast<ListParseResult>().GetChild(1)));
			} else if (StringUtil::CIEquals(value.Name(), "PlNamedValue")) {
				// PlNamedValue <- ColId '=>' Expression
				auto &parts = value.Cast<ListParseResult>();
				result->inputs.push_back({Name(parts.GetChild(0)), Expression(parts.GetChild(2))});
			} else {
				result->inputs.push_back({Identifier(), Expression(value)});
			}
		}
		return result;
	}

	PEGTransformer &transformer;
};

arena_ptr<TransformResultValue> FinalizeBlock(PEGTransformer &transformer, ParseResult &parse_result) {
	auto data = make_uniq<BlockData>();
	data->block = TreeBuilder(transformer).Block(parse_result);
	if (!transformer.named_parameter_map.empty()) {
		throw ParserException("a block takes no parameters: declare a variable instead of $%s",
		                      transformer.named_parameter_map.begin()->first.GetIdentifierName());
	}
	return transformer.MakeResult<unique_ptr<SQLStatement>>(MakeStatement(std::move(data)));
}

arena_ptr<TransformProcess> StartBlock(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FinalizeBlock);
}

// PlText <- PlStatement+
arena_ptr<TransformResultValue> FinalizeText(PEGTransformer &transformer, ParseResult &parse_result) {
	auto data = make_uniq<BlockData>();
	data->block = TreeBuilder(transformer).Text(parse_result);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(MakeStatement(std::move(data)));
}

arena_ptr<TransformProcess> StartText(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FinalizeText);
}

//! Reads the text of a body: DuckDB's parser with the rules of the language on top. An error names the line of the body
unique_ptr<PlBlock> ParsePlBody(ClientContext &context, const ParserOptions &options, const string &body,
                                const PlSignature &signature = PlSignature()) {
	auto body_options = options;
	// other parser extensions get whole statements, never a body
	body_options.extensions = nullptr;
	body_options.context = context;
	// the grammars of the connection hold in the body too; DuckDB compiles each list of names once
	auto names = ClientConfig::GetConfig(context).active_grammar_extensions;
	names.push_back(BODY_GRAMMAR);
	if (signature.is_text) {
		names.push_back(TEXT_GRAMMAR);
	}
	body_options.compiled_grammar = CompiledGrammar::Create(context, names);
	try {
		Parser parser(body_options);
		// the last statement of a text may come without its semicolon
		parser.ParseQuery(signature.is_text ? body + "\n;" : body);
		if (signature.is_text) {
			// a second semicolon begins another part
			auto result = make_uniq<PlBlock>(QueryLocation());
			for (auto &part : parser.statements) {
				for (auto &statement : GetBlockData(*part)->block->statements) {
					result->statements.push_back(std::move(statement));
				}
			}
			CheckPlTree(*result, signature);
			return result;
		}
		if (parser.statements.size() != 1) {
			throw ParserException("expected one block: [DECLARE ..] BEGIN .. END");
		}
		auto data = GetBlockData(*parser.statements[0]);
		if (!data) {
			throw InternalException("plducksql: the body is not a block");
		}
		CheckPlTree(*data->block, signature);
		return std::move(data->block);
	} catch (std::exception &ex) {
		// the place is in the text of the body, not in that of the statement around it
		ErrorData error(ex);
		if (signature.is_text) {
			auto position = error.ExtraInfo().find("position");
			if (position != error.ExtraInfo().end() && std::stoull(position->second) >= body.size()) {
				auto end = QueryLocation(body.empty() ? 0 : body.size() - 1, 1);
				error = ErrorData(ParserException(end, "syntax error at the end of the text"));
			}
			// the body that runs it is not to show another one
			ErrorAtPlace(error, QueryLocation(0, 0), body, signature.name).Throw();
		}
		error.AddErrorLocation(body);
		error.Throw();
	}
}

// PlDo <- 'DO' StringLiteral
arena_ptr<TransformResultValue> FinalizeDo(PEGTransformer &transformer, ParseResult &parse_result) {
	if (!transformer.options.context) {
		throw ParserException("DO is read only on a connection");
	}
	auto &literal = parse_result.Cast<ListParseResult>().GetChild(1);
	if (literal.Cast<StringLiteralParseResult>().string_type != SpecialStringCharacter::STANDARD) {
		throw ParserException("DO takes a plain string: $$ .. $$ or ' .. '");
	}
	auto data = make_uniq<BlockData>();
	data->body = transformer.Transform<string>(literal);
	data->block = ParsePlBody(*transformer.options.context, transformer.options, data->body);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(MakeStatement(std::move(data)));
}

// PlParameterType <- PlAnyList / PlAny / Type
LogicalType ReadParameterType(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &type = parse_result.Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult();
	if (StringUtil::CIEquals(type.Name(), "PlAny")) {
		return LogicalType::ANY;
	}
	if (StringUtil::CIEquals(type.Name(), "PlAnyList")) {
		return LogicalType::LIST(LogicalType::ANY);
	}
	return transformer.Transform<LogicalType>(type);
}

// PlParameter <- TypeFuncName PlParameterType PlDefault?
void AddParameter(PEGTransformer &transformer, PlFunctionDefinition &definition, ListParseResult &parts,
                  PlParameterMode mode) {
	definition.parameters.push_back({transformer.Transform<Identifier>(parts.GetChild(0)),
	                                 ReadParameterType(transformer, parts.GetChild(1)), mode});
	if (mode == PlParameterMode::OUT && definition.parameters.back().IsAny()) {
		throw ParserException(parts.GetLocation(), "an OUT parameter needs a type: no argument gives one for ANY");
	}
	definition.defaults.emplace_back();
	auto &value = parts.Child<OptionalParseResult>(2);
	if (value.HasResult()) {
		if (mode == PlParameterMode::OUT) {
			throw ParserException(parts.GetLocation(), "an OUT parameter starts as NULL, it has no default");
		}
		// PlDefault <- 'DEFAULT' Expression
		definition.defaults.back() =
		    transformer.Transform<unique_ptr<ParsedExpression>>(value.GetResult().Cast<ListParseResult>().GetChild(1));
	}
}

// PlVariadicParameter <- 'VARIADIC' TypeFuncName PlParameterType
void AddVariadic(PEGTransformer &transformer, PlFunctionDefinition &definition, ListParseResult &parts) {
	definition.parameters.push_back({transformer.Transform<Identifier>(parts.GetChild(1)),
	                                 ReadParameterType(transformer, parts.GetChild(2)), PlParameterMode::VARIADIC});
	definition.defaults.emplace_back();
}

// Parens(List(PlFunctionParameter)?), PlFunctionParameter <- PlVariadicParameter / PlParameter, or a list of
// PlProcedureParameter <- PlVariadicParameter / PlModeParameter / PlParameter
void AddParameters(PEGTransformer &transformer, PlFunctionDefinition &definition, ParseResult &parens) {
	auto &parameters = PEGTransformerFactory::ExtractResultFromParens(parens).Cast<OptionalParseResult>();
	if (!parameters.HasResult()) {
		return;
	}
	for (auto &item : PEGTransformerFactory::ExtractParseResultsFromList(parameters.GetResult())) {
		reference<ParseResult> parameter = item.get().Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult();
		if (!definition.parameters.empty() && definition.parameters.back().mode == PlParameterMode::VARIADIC) {
			throw ParserException(parameter.get().GetLocation(), "VARIADIC is the last parameter");
		}
		if (StringUtil::CIEquals(parameter.get().Name(), "PlVariadicParameter")) {
			AddVariadic(transformer, definition, parameter.get().Cast<ListParseResult>());
			continue;
		}
		auto mode = PlParameterMode::IN;
		if (StringUtil::CIEquals(parameter.get().Name(), "PlModeParameter")) {
			// PlModeParameter <- PlMode PlParameter
			auto &parts = parameter.get().Cast<ListParseResult>();
			// PlMode <- PlIn / PlOut / PlInOut
			auto word = parts.Child<ListParseResult>(0).Child<ChoiceParseResult>(0).GetResult().Name();
			mode = StringUtil::CIEquals(word, "PlIn")    ? PlParameterMode::IN
			       : StringUtil::CIEquals(word, "PlOut") ? PlParameterMode::OUT
			                                             : PlParameterMode::INOUT;
			parameter = parts.GetChild(1);
		}
		AddParameter(transformer, definition, parameter.get().Cast<ListParseResult>(), mode);
	}
}

// WithOptionList <- 'WITH' RelOptionList, RelOptionList <- Parens(List(RelOption)): rules of DuckDB
void ReadProperties(PEGTransformer &transformer, PlFunctionDefinition &definition, OptionalParseResult &with) {
	if (!with.HasResult()) {
		return;
	}
	auto &parens = with.GetResult().Cast<ListParseResult>().Child<ListParseResult>(1).GetChild(0);
	for (auto &item :
	     PEGTransformerFactory::ExtractParseResultsFromList(PEGTransformerFactory::ExtractResultFromParens(parens))) {
		// RelOption <- RelOptionName RelOptionArgumentOpt?
		auto &property = item.get().Cast<ListParseResult>();
		auto name = transformer.Transform<Identifier>(property.GetChild(0));
		if (name != Identifier(PL_NO_PARALLEL)) {
			throw ParserException(property.GetLocation(), "there is no property \"%s\", only %s",
			                      name.GetIdentifierName(), PL_NO_PARALLEL);
		}
		if (property.Child<OptionalParseResult>(1).HasResult()) {
			throw ParserException(property.GetLocation(), "%s has no value", PL_NO_PARALLEL);
		}
		if (definition.no_parallel) {
			throw ParserException(property.GetLocation(), "%s stands twice", PL_NO_PARALLEL);
		}
		definition.no_parallel = true;
	}
}

//! Reads the body, the last part of both statements
arena_ptr<TransformResultValue> FinishDefinition(PEGTransformer &transformer,
                                                 unique_ptr<PlFunctionDefinition> definition, ParseResult &literal) {
	if (!transformer.options.context) {
		throw ParserException("CREATE FUNCTION .. RETURNS and CREATE PROCEDURE are read only on a connection");
	}
	if (literal.Cast<StringLiteralParseResult>().string_type != SpecialStringCharacter::STANDARD) {
		throw ParserException("the body of a function is a plain string: $$ .. $$ or ' .. '");
	}
	definition->body = transformer.Transform<string>(literal);
	PlSignature signature {definition->name.Name(), definition->parameters, {}, {}, definition->is_procedure};
	if (!definition->columns.empty()) {
		signature.returns_rows = LogicalType::STRUCT(definition->columns);
	} else if (!definition->is_procedure) {
		signature.returns = definition->returns;
	}
	definition->block = ParsePlBody(*transformer.options.context, transformer.options, definition->body, signature);

	ParserExtension extension;
	extension.plan_function = PlanCreateFunction;
	auto data = make_uniq<FunctionParseData>();
	data->definition = std::move(definition);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(
	    make_uniq<ExtensionStatement>(std::move(extension), std::move(data)));
}

// PlCreateFunction <- 'CREATE' OrReplace? 'FUNCTION' QualifiedName Parens(List(PlFunctionParameter)?)
//                     'RETURNS' PlReturns PlVolatility? WithOptionList? 'AS' StringLiteral
arena_ptr<TransformResultValue> FinalizeCreateFunction(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto result = make_uniq<PlFunctionDefinition>();
	result->or_replace = list.Child<OptionalParseResult>(1).HasResult();
	result->name = transformer.Transform<QualifiedName>(list.GetChild(3));
	AddParameters(transformer, *result, list.GetChild(4));
	// PlReturns <- PlReturnsTable / Type
	auto &returns = list.Child<ListParseResult>(6).Child<ChoiceParseResult>(0).GetResult();
	if (StringUtil::CIEquals(returns.Name(), "PlReturnsTable")) {
		result->columns = ReadColumns(transformer, returns);
	} else {
		result->returns = transformer.Transform<LogicalType>(returns);
	}
	auto &volatility = list.Child<OptionalParseResult>(7);
	if (volatility.HasResult()) {
		// PlVolatility <- PlImmutable / PlStable / PlVolatile
		auto word = volatility.GetResult().Cast<ListParseResult>().Child<ChoiceParseResult>(0).GetResult().Name();
		result->stability = StringUtil::CIEquals(word, "PlImmutable") ? FunctionStability::CONSISTENT
		                    : StringUtil::CIEquals(word, "PlStable")  ? FunctionStability::CONSISTENT_WITHIN_QUERY
		                                                              : FunctionStability::VOLATILE;
	}
	ReadProperties(transformer, *result, list.Child<OptionalParseResult>(8));
	return FinishDefinition(transformer, std::move(result), list.GetChild(10));
}

// PlCreateProcedure <- 'CREATE' OrReplace? 'PROCEDURE' QualifiedName Parens(List(PlProcedureParameter)?)
//                      PlProcedureReturns? WithOptionList? 'AS' StringLiteral
arena_ptr<TransformResultValue> FinalizeCreateProcedure(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto result = make_uniq<PlFunctionDefinition>();
	result->is_procedure = true;
	result->or_replace = list.Child<OptionalParseResult>(1).HasResult();
	result->name = transformer.Transform<QualifiedName>(list.GetChild(3));
	AddParameters(transformer, *result, list.GetChild(4));
	auto &returns = list.Child<OptionalParseResult>(5);
	if (returns.HasResult()) {
		// PlProcedureReturns <- 'RETURNS' PlReturnsTable
		result->columns = ReadColumns(transformer, returns.GetResult().Cast<ListParseResult>().GetChild(1));
	}
	ReadProperties(transformer, *result, list.Child<OptionalParseResult>(6));
	return FinishDefinition(transformer, std::move(result), list.GetChild(8));
}

arena_ptr<TransformProcess> StartCreateProcedure(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FinalizeCreateProcedure);
}

// PlDropProcedure <- 'DROP' 'PROCEDURE' IfExists? QualifiedName
arena_ptr<TransformResultValue> FinalizeDropProcedure(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list = parse_result.Cast<ListParseResult>();
	auto data = make_uniq<DropData>();
	data->if_exists = list.Child<OptionalParseResult>(2).HasResult();
	data->name = transformer.Transform<QualifiedName>(list.GetChild(3));
	ParserExtension extension;
	extension.plan_function = PlanDrop;
	return transformer.MakeResult<unique_ptr<SQLStatement>>(
	    make_uniq<ExtensionStatement>(std::move(extension), std::move(data)));
}

arena_ptr<TransformProcess> StartDropProcedure(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FinalizeDropProcedure);
}

arena_ptr<TransformProcess> StartCreateFunction(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FinalizeCreateFunction);
}

arena_ptr<TransformProcess> StartDo(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FinalizeDo);
}

//===--------------------------------------------------------------------===//
// The grammars
//===--------------------------------------------------------------------===//
class DoGrammar : public GrammarExtension {
public:
	DoGrammar()
	    : GrammarExtension(GRAMMAR, "DO, CREATE FUNCTION .. RETURNS and CREATE PROCEDURE: bodies of statements") {
	}

	vector<GrammarChange> GetChanges() const override {
		return {
		    GrammarChange::AddRule("PlDo <- 'DO' StringLiteral", StartDo),
		    GrammarChange::PrependChoice("Statement", "PlDo"),
		    GrammarChange::AddChoice("ExplainableStatements", "PlDo"),
		    GrammarChange::AddRule(
		        "PlCreateFunction <- 'CREATE' OrReplace? 'FUNCTION' QualifiedName "
		        "Parens(List(PlFunctionParameter)?) 'RETURNS' PlReturns PlVolatility? WithOptionList? 'AS' "
		        "StringLiteral",
		        StartCreateFunction),
		    GrammarChange::AddRule("PlCreateProcedure <- 'CREATE' OrReplace? 'PROCEDURE' QualifiedName "
		                           "Parens(List(PlProcedureParameter)?) PlProcedureReturns? WithOptionList? 'AS' "
		                           "StringLiteral",
		                           StartCreateProcedure),
		    GrammarChange::AddRule("PlDropProcedure <- 'DROP' 'PROCEDURE' IfExists? QualifiedName", StartDropProcedure),
		    GrammarChange::AddRule("PlFunctionParameter <- PlVariadicParameter / PlParameter"),
		    GrammarChange::AddRule("PlParameter <- TypeFuncName PlParameterType PlDefault?"),
		    GrammarChange::AddRule("PlVariadicParameter <- 'VARIADIC' TypeFuncName PlParameterType"),
		    // DuckDB has no such type: ANY is a reserved word
		    GrammarChange::AddRule("PlParameterType <- PlAnyList / PlAny / Type"),
		    GrammarChange::AddRule("PlAnyList <- 'ANY' '[' ']'"), GrammarChange::AddRule("PlAny <- 'ANY'"),
		    GrammarChange::AddRule("PlDefault <- 'DEFAULT' Expression"),
		    GrammarChange::AddRule("PlReturns <- PlReturnsTable / Type"),
		    GrammarChange::AddRule("PlReturnsTable <- 'TABLE' Parens(List(PlColumn))"),
		    GrammarChange::AddRule("PlColumn <- ColId Type"),
		    GrammarChange::AddRule("PlProcedureReturns <- 'RETURNS' PlReturnsTable"),
		    // a parameter may be called out: then the rest does not fit the first form
		    GrammarChange::AddRule("PlProcedureParameter <- PlVariadicParameter / PlModeParameter / PlParameter"),
		    GrammarChange::AddRule("PlModeParameter <- PlMode PlParameter"),
		    GrammarChange::AddRule("PlMode <- PlIn / PlOut / PlInOut"), GrammarChange::AddRule("PlIn <- 'IN'"),
		    GrammarChange::AddRule("PlOut <- 'OUT'"), GrammarChange::AddRule("PlInOut <- 'INOUT'"),
		    GrammarChange::AddRule("PlVolatility <- PlImmutable / PlStable / PlVolatile"),
		    GrammarChange::AddRule("PlImmutable <- 'IMMUTABLE'"), GrammarChange::AddRule("PlStable <- 'STABLE'"),
		    GrammarChange::AddRule("PlVolatile <- 'VOLATILE'"),
		    GrammarChange::PrependChoice("Statement", "PlCreateFunction"),
		    GrammarChange::PrependChoice("Statement", "PlCreateProcedure"),
		    GrammarChange::PrependChoice("Statement", "PlDropProcedure")};
	}
};

//! The end of each statement is in its rule: a rule that stops halfway gives way to the next one
constexpr const char *STATEMENT_RULE =
    "PlStatement <- PlTransaction / PlLeavingBlock / PlBegin / PlInnerBlock / PlAt / PlAtStatement / PlCommitNamed / "
    "PlRollbackNamed / PlWhole / "
    "PlIf / PlLoop / PlWhile / PlFor / PlForRow / PlExit / PlContinue / "
    "PlReturnNext / PlReturnCall / PlReturnQuery / PlReturn / PlRaiseAgain / PlRaise / PlExecute / PlAssignCall / "
    "PlAssignQuery / "
    "PlAssignRow / "
    "PlAssignExpression / PlSql";

//! The rules of the language. Names, types, expressions, queries and statements are DuckDB's own rules
constexpr const char *BODY_RULES[] = {
    "PlLabel <- '<<' ColId '>>'",
    "PlDeclare <- 'DECLARE' PlVariable+",
    "PlVariable <- PlSharedVariable / PlTableVariable / PlTransactionVariable / PlValueVariable",
    "PlTransactionVariable <- ColId 'TRANSACTION' PlOn? ';'",
    "PlOn <- 'ON' ColId",
    "PlSharedVariable <- 'SHARED' PlTableVariable",
    "PlTableVariable <- ColId PlColumns PlInMemory? ';'",
    "PlInMemory <- 'IN' 'MEMORY'",
    "PlColumns <- 'TABLE' Parens(List(PlVariableColumn))",
    "PlVariableColumn <- ColId Type",
    "PlValueVariable <- ColId PlType PlValue? ';'",
    "PlType <- PlRecord / Type",
    "PlRecord <- 'RECORD'",
    "PlValue <- ':=' Expression",
    "PlInnerBlock <- PlBlock ';'",
    "PlException <- 'EXCEPTION' PlHandler+",
    "PlHandler <- 'WHEN' PlCondition PlOrCondition* 'THEN' PlStatement*",
    "PlOrCondition <- 'OR' PlCondition",
    "PlCondition <- PlStateCondition / ColId",
    "PlStateCondition <- 'SQLSTATE' StringLiteral",
    "PlTransaction <- PlTransactionWords ';'",
    "PlTransactionWords <- BeginTransaction / RollbackTransaction / PlCommit",
    "PlCommit <- 'COMMIT' Transaction?",
    // BEGIN t; COMMIT t; END; would be a block: t; is a query for DuckDB. So a BEGIN with a name is tried before a
    // block, and before that the block BEGIN EXIT; END;
    "PlLeavingBlock <- 'BEGIN' PlLeaving PlStatement* PlException? 'END' ';'",
    "PlLeaving <- PlExit / PlContinue / PlReturn / PlRaiseAgain",
    "PlBegin <- 'BEGIN' ColId PlUsing? ';'",
    "PlAt <- 'AT' ColId PlUsing? PlInto? 'DO' PlStatement* 'END' 'AT' ';'",
    "PlAtStatement <- 'AT' ColId PlUsing? PlInto? PlStatement",
    "PlCommitNamed <- 'COMMIT' ColId ';'",
    "PlRollbackNamed <- 'ROLLBACK' ColId ';'",
    "PlWhole <- 'TRANSACTION' ColId PlUsing? PlInto? PlRetry? 'DO' PlStatement* PlException? 'END' 'TRANSACTION' ';'",
    "PlRetry <- 'RETRY' NumberLiteral",
    "PlUsing <- 'USING' List(ColId)",
    "PlInto <- 'INTO' List(ColId)",
    "PlIf <- 'IF' Expression 'THEN' PlStatement* PlElsif* PlElse? 'END' 'IF' ';'",
    "PlElsif <- 'ELSIF' Expression 'THEN' PlStatement*",
    "PlElse <- 'ELSE' PlStatement*",
    "PlLoop <- PlLabel? 'LOOP' PlStatement* 'END' 'LOOP' ';'",
    "PlWhile <- PlLabel? 'WHILE' Expression 'LOOP' PlStatement* 'END' 'LOOP' ';'",
    "PlFor <- PlLabel? 'FOR' ColId 'IN' PlMaterialize? PlQuery 'LOOP' PlStatement* 'END' 'LOOP' ';'",
    ("PlForRow <- PlLabel? 'FOR' Parens(List(ColId)) 'IN' PlMaterialize? PlQuery 'LOOP' PlStatement* 'END' "
     "'LOOP' ';'"),
    "PlMaterialize <- 'MATERIALIZE'",
    "PlExit <- 'EXIT' ColId? PlWhen? ';'",
    "PlContinue <- 'CONTINUE' ColId? PlWhen? ';'",
    "PlWhen <- 'WHEN' Expression",
    "PlReturn <- 'RETURN' Expression? ';'",
    "PlReturnNext <- 'RETURN' 'NEXT' List(Expression) ';'",
    "PlReturnQuery <- 'RETURN' 'QUERY' PlQuery ';'",
    "PlQuery <- PlDynamic / SelectStatement",
    "PlDynamic <- 'EXECUTE' Expression PlValues?",
    "PlValues <- 'USING' List(PlUsedValue)",
    "PlUsedValue <- PlOutVariable / PlNamedValue / Expression",
    "PlOutVariable <- 'OUT' ColId",
    "PlNamedValue <- ColId '=>' Expression",
    "PlExecute <- PlDynamic ';'",
    "PlReturnCall <- 'RETURN' 'QUERY' CallStatement ';'",
    "PlAssignCall <- ColId ':=' CallStatement ';'",
    "PlRaise <- 'RAISE' 'EXCEPTION' StringLiteral PlRaiseValue* PlRaiseCode? ';'",
    "PlRaiseCode <- 'USING' 'ERRCODE' '=' Expression",
    "PlRaiseAgain <- 'RAISE' ';'",
    "PlRaiseValue <- ',' Expression",
    "PlAssignQuery <- ColId ':=' PlQuery ';'",
    "PlAssignRow <- Parens(List(ColId)) ':=' PlQuery ';'",
    "PlAssignExpression <- ColId ':=' Expression ';'",
    "PlSql <- Statement ';'",
};

class BodyGrammar : public GrammarExtension {
public:
	BodyGrammar() : GrammarExtension(BODY_GRAMMAR, "The body of a block. Internal: not for a connection") {
	}

	vector<GrammarChange> GetChanges() const override {
		vector<GrammarChange> changes;
		changes.push_back(GrammarChange::AddRule(STATEMENT_RULE));
		for (auto &rule : BODY_RULES) {
			changes.push_back(GrammarChange::AddRule(rule));
		}
		changes.push_back(GrammarChange::AddRule(
		    "PlBlock <- PlLabel? PlDeclare? 'BEGIN' PlStatement* PlException? 'END'", StartBlock));
		changes.push_back(GrammarChange::ReplaceRule("TopLevelStatement <- PlBlock? (';'+ / EndOfInput)"));
		// END closes a block here, DuckDB reads it as COMMIT
		changes.push_back(GrammarChange::RemoveChoice("Statement", [](const PEGExpression &choice) {
			return choice.type == PEGExpression::Type::REFERENCE && choice.text == "TransactionStatement";
		}));
		// a column or an alias of these names would swallow the word that follows a query or an expression
		for (auto &keyword_list : {"UnreservedKeyword", "BareLabelKeyword"}) {
			changes.push_back(GrammarChange::RemoveChoice(keyword_list, [](const PEGExpression &choice) {
				return choice.type == PEGExpression::Type::LITERAL &&
				       StringUtil::CIEquals(choice.text.GetString(), "BEGIN");
			}));
		}
		changes.push_back(GrammarChange::AddChoice("ReservedKeyword", "'BEGIN'"));
		changes.push_back(GrammarChange::AddChoice("ReservedKeyword", "'LOOP'"));
		return changes;
	}
};

//! On top of that of a body: the text of an EXECUTE is a list of statements
class TextGrammar : public GrammarExtension {
public:
	TextGrammar() : GrammarExtension(TEXT_GRAMMAR, "The text of an EXECUTE. Internal: not for a connection") {
	}

	vector<GrammarChange> GetChanges() const override {
		return {GrammarChange::AddRule("PlText <- PlStatement+", StartText),
		        GrammarChange::ReplaceRule("TopLevelStatement <- PlText? (';'+ / EndOfInput)")};
	}
};

bool IsGrammarActive(ClientContext &context) {
	for (auto &name : ClientConfig::GetConfig(context).active_grammar_extensions) {
		if (StringUtil::CIEquals(name, GRAMMAR)) {
			return true;
		}
	}
	return false;
}

//! DuckDB keeps the list of grammars in use for each connection. Those of others stay
void ActivateGrammar(ClientContext &context) {
	if (IsGrammarActive(context)) {
		return;
	}
	auto &config = ClientConfig::GetConfig(context);
	auto names = config.active_grammar_extensions;
	names.push_back(GRAMMAR);
	config.cached_grammar = CompiledGrammar::Create(context, names);
	config.active_grammar_extensions = std::move(names);
}

class GrammarCallback : public ExtensionCallback {
public:
	void OnConnectionOpened(ClientContext &context) override {
		ActivateGrammar(context);
	}
};

} // namespace

optional_ptr<PlBlock> GetPlBlock(SQLStatement &statement) {
	auto data = GetBlockData(statement);
	return data ? data->block.get() : nullptr;
}

unique_ptr<SQLStatement> MakePlStatement(unique_ptr<PlBlock> block, const string &text) {
	CheckPlTree(*block);
	AllowedWalk().VisitNode(*block);
	auto data = make_uniq<BlockData>();
	data->body = text;
	data->block = std::move(block);
	return MakeStatement(std::move(data));
}

bool CheckPlStatement(SQLStatement &statement, const shared_ptr<PlPlatform> &platform) {
	auto data = GetBlockData(statement);
	if (!data) {
		return false;
	}
	CheckPlBlock(*data->block, data->body, platform);
	return true;
}

unique_ptr<PlBlock> ParsePlBlock(ClientContext &context, const string &body) {
	if (!IsGrammarActive(context)) {
		throw BinderException("the grammar of plducksql is switched off on this connection: CALL "
		                      "add_grammar_extension('%s')",
		                      GRAMMAR);
	}
	// the parser takes the settings and the grammars of the connection
	Parser parser(context);
	parser.ParseQuery("DO " + SQLString::ToString(body));
	auto data = parser.statements.size() == 1 ? GetBlockData(*parser.statements[0]) : nullptr;
	if (!data) {
		throw InternalException("plducksql: DO did not give a block");
	}
	return std::move(data->block);
}

unique_ptr<PlBlock> ParsePlFunctionBody(ClientContext &context, const string &body, const PlSignature &signature) {
	// what DuckDB gives a parser of its own
	auto options = ParserOptions::Builtin();
	options.identifier_case_mode = Settings::Get<PreserveIdentifierCaseSetting>(context);
	options.integer_division = Settings::Get<IntegerDivisionSetting>(context);
	options.regex_match_operator_semantics = Settings::Get<RegexMatchOperatorSemanticsSetting>(context);
	options.max_expression_depth = Settings::Get<MaxExpressionDepthSetting>(context);
	return ParsePlBody(context, options, body, signature);
}

void RegisterPlGrammar(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	GrammarExtension::Register(db, make_shared_ptr<DoGrammar>());
	GrammarExtension::Register(db, make_shared_ptr<BodyGrammar>());
	GrammarExtension::Register(db, make_shared_ptr<TextGrammar>());
	ExtensionCallback::Register(DBConfig::GetConfig(db), make_shared_ptr<GrammarCallback>());
	// a connection that parses on another thread at this very moment is not guarded: DuckDB has no lock for its
	// settings that an extension can take
	for (auto &context : ConnectionManager::Get(db).GetConnectionList()) {
		ActivateGrammar(*context);
	}
}

} // namespace plducksql
