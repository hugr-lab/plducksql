// An extension that builds the language into itself and decides what the statements of its users may do, as duckdb-acl
// does. It is compiled from plducksql_sources.cmake alone. Exits with 1 on a failed check
#include "core_functions_extension.hpp"
#include "duckdb.hpp"
#include "pl_executor.hpp"
#include "pl_grammar.hpp"
#include "pl_marks.hpp"
#include "pl_platform.hpp"
#include "pl_procedure.hpp"
#include "pl_query_walk.hpp"
#include "pl_register.hpp"

#include "duckdb/common/enum_util.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"

#include <iostream>

using namespace plducksql;

static int failures = 0;

static void CheckEqual(const string &actual, const string &expected, const string &what) {
	if (actual != expected) {
		failures++;
		std::cerr << "FAILED: " << what << "\n  expected: " << expected << "\n  actual:   " << actual << "\n";
	}
}

//! The rows of "sales" of tenant 1 and nothing of "secret"
class HostRules : public PlQueryWalk {
public:
	void Expression(unique_ptr<ParsedExpression> &expression) override {
		if (expression->GetExpressionClass() == ExpressionClass::SUBQUERY) {
			Query(*expression->Cast<SubqueryExpression>().SubqueryMutable()->node);
		}
		ParsedExpressionIterator::EnumerateChildren(*expression,
		                                            [&](unique_ptr<ParsedExpression> &child) { Expression(child); });
	}

protected:
	void Query(QueryNode &node) override {
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [&](unique_ptr<ParsedExpression> &child) { Expression(child); },
		    [&](TableRef &ref) { Table(node, ref); });
	}
	void CopiedTable(QualifiedName &name) override {
		Name(name.Name());
	}

private:
	static void Name(const Identifier &name) {
		if (name == Identifier("secret")) {
			throw PermissionException("no right to read \"secret\"");
		}
	}
	static void Table(QueryNode &node, TableRef &ref) {
		if (ref.type != TableReferenceType::BASE_TABLE) {
			return;
		}
		auto &table = ref.Cast<BaseTableRef>().Table();
		Name(table);
		if (table != Identifier("sales") || node.type != QueryNodeType::SELECT_NODE) {
			return;
		}
		auto &select = node.Cast<SelectNode>();
		unique_ptr<ParsedExpression> condition = make_uniq<ComparisonExpression>(
		    ExpressionType::COMPARE_EQUAL, make_uniq<ColumnRefExpression>("tenant"), ConstantExpression::Integer(1));
		if (select.where_clause) {
			condition = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(condition),
			                                             std::move(select.where_clause));
		}
		select.where_clause = std::move(condition);
	}
};

class HostPlatform : public PlPlatform {
public:
	HostPlatform() {
		alive++;
	}
	~HostPlatform() override {
		alive--;
	}

	void CheckNode(PlNode &node) override {
		switch (node.type) {
		case PlNodeType::BLOCK:
			for (auto &variable : node.Cast<PlBlock>().variables) {
				if (variable.is_transaction && !variable.database.empty()) {
					throw PermissionException("no right to write to the database \"%s\"",
					                          variable.database.GetIdentifierName());
				}
			}
			return;
		case PlNodeType::CALL:
			if (node.Cast<PlCall>().name.Name() != Identifier("granted")) {
				throw PermissionException("no right to call \"%s\"",
				                          node.Cast<PlCall>().name.Name().GetIdentifierName());
			}
			return;
		case PlNodeType::ASSIGN:
		case PlNodeType::SQL:
		case PlNodeType::IF:
		case PlNodeType::LOOP:
		case PlNodeType::EXIT:
		case PlNodeType::RAISE:
		case PlNodeType::RETURN_ROWS:
		case PlNodeType::EXECUTE:
			return;
		default:
			throw PermissionException("this statement is not known here");
		}
	}
	void CheckStatement(unique_ptr<SQLStatement> &statement) override {
		seen.push_back(WithoutMarks(statement->ToString()));
		HostRules().Statement(*statement);
	}
	void CheckExpression(unique_ptr<ParsedExpression> &expression) override {
		HostRules().Expression(expression);
	}
	void CheckType(LogicalType &type) override {
		if (type.ToString() == "BLOB") {
			throw PermissionException("no BLOB here");
		}
	}
	void CheckText(const string &text) override {
		seen.push_back("text: " + text);
	}

	static vector<string> seen;
	static int alive;
};
vector<string> HostPlatform::seen;
int HostPlatform::alive = 0;

//! Every statement of a connection goes through the platform
class HostGrammar : public GrammarExtension {
public:
	HostGrammar() : GrammarExtension("host", "What a user may do") {
	}
	static arena_ptr<TransformResultValue> Finalize(PEGTransformer &transformer, ParseResult &parse_result) {
		auto statement =
		    transformer.Transform<unique_ptr<SQLStatement>>(parse_result.Cast<ListParseResult>().GetChild(0));
		if (!CheckPlStatement(*statement, make_shared_ptr<HostPlatform>())) {
			throw PermissionException("this test sends nothing but DO");
		}
		return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statement));
	}
	static arena_ptr<TransformProcess> Start(PEGTransformer &transformer, ParseResult &parse_result) {
		return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, Finalize);
	}
	vector<GrammarChange> GetChanges() const override {
		return {GrammarChange::AddRule("HostStatement <- Statement", Start),
		        GrammarChange::ReplaceRule("TopLevelStatement <- HostStatement? (';'+ / EndOfInput)")};
	}
};

class HostExtension : public Extension {
public:
	void Load(ExtensionLoader &loader) override {
		RegisterPlducksql(loader, "inside host");
		GrammarExtension::Register(loader.GetDatabaseInstance(), make_shared_ptr<HostGrammar>());
	}
	std::string Name() override {
		return "host";
	}
};

//! What a second copy would do, as from a file of its own
class SecondExtension : public Extension {
public:
	void Load(ExtensionLoader &loader) override {
		RegisterPlducksql(loader, "again");
	}
	std::string Name() override {
		return "second";
	}
};

//! The error without the place
static string ErrorOf(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	auto error = result->HasError() ? result->GetError() : "";
	return error.substr(0, error.find('\n'));
}

static string ValueOf(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		return result->GetError();
	}
	auto chunk = result->Fetch();
	return chunk && chunk->size() > 0 ? chunk->GetValue(0, 0).ToString() : "no row";
}

static void TestBlocks(Connection &admin, Connection &user) {
	// a variable with the name of the column that a rule adds, a table variable, a query in an expression
	HostPlatform::seen.clear();
	CheckEqual(ErrorOf(user, "DO $$ DECLARE tenant INT := 2; t TABLE (v INT); n INT; m INT; BEGIN"
	                         " t := SELECT v FROM sales; n := SELECT sum(v) FROM t;"
	                         " FOR r IN SELECT v FROM sales LOOP m := (SELECT count(*) FROM sales) + r; END LOOP;"
	                         " IF n <> 30 OR m <> 22 OR tenant <> 2 THEN RAISE EXCEPTION '% %', n, m; END IF; END $$"),
	           "", "a block sees the rows of its user");
	CheckEqual(StringUtil::Join(HostPlatform::seen, " | "),
	           "SELECT v FROM sales | SELECT sum(v) FROM \"t\" AS t | SELECT v FROM sales",
	           "the statements of a block");

	CheckEqual(
	    ErrorOf(user, "DO $$ BEGIN INSERT INTO log SELECT 1; IF false THEN SELECT * FROM secret; END IF; END $$"),
	    "Permission Error: no right to read \"secret\"", "a branch that is never taken");
	CheckEqual(ValueOf(admin, "SELECT count(*) FROM log"), "0", "nothing ran before it");
	CheckEqual(ErrorOf(user, "DO $$ DECLARE n INT; BEGIN n := 1 + (SELECT count(*) FROM secret); END $$"),
	           "Permission Error: no right to read \"secret\"", "a query in an expression");
	CheckEqual(ErrorOf(user, "DO $$ DECLARE b BLOB; BEGIN END $$"), "Permission Error: no BLOB here", "a type");
	CheckEqual(ErrorOf(user, "DO $$ BEGIN CALL granted(); END $$"), "", "a procedure with a grant");
	CheckEqual(ErrorOf(user, "DO $$ BEGIN CALL other(); END $$"), "Permission Error: no right to call \"other\"",
	           "a procedure without one");
	CheckEqual(ErrorOf(user, "DO $$ DECLARE t TRANSACTION ON erp; BEGIN END $$"),
	           "Permission Error: no right to write to the database \"erp\"", "the database of a transaction");
	CheckEqual(ErrorOf(user, "DO $$ DECLARE t TRANSACTION; BEGIN BEGIN t; COMMIT t; END $$"),
	           "Permission Error: this statement is not known here", "a statement that the platform does not know");
	CheckEqual(ErrorOf(user, "CREATE FUNCTION f() RETURNS INT AS $$ BEGIN RETURN 1; END $$"),
	           "Permission Error: this test sends nothing but DO", "CREATE FUNCTION is no block");
}

static void TestTexts(Connection &user) {
	HostPlatform::seen.clear();
	CheckEqual(ErrorOf(user, "DO $$ DECLARE n INT; m INT; k INT := 0; s TEXT := 'sales'; BEGIN"
	                         " n := EXECUTE 'SELECT sum(v) FROM ' || quote_ident(s);"
	                         " EXECUTE 'EXECUTE ''m := SELECT sum(v) + $1 FROM sales'' USING $1, OUT m' USING 1, OUT m;"
	                         " FOR r IN EXECUTE 'SELECT v FROM sales' LOOP k := k + r; END LOOP;"
	                         " IF n <> 30 OR m <> 31 OR k <> 30 THEN RAISE EXCEPTION '% % %', n, m, k; END IF; END $$"),
	           "", "a text sees the rows of its user, also a text in a text");
	CheckEqual(StringUtil::Join(HostPlatform::seen, " | "),
	           "text: SELECT sum(v) FROM \"sales\" | SELECT sum(v) FROM sales | "
	           "text: EXECUTE 'm := SELECT sum(v) + $1 FROM sales' USING $1, OUT m | "
	           "text: m := SELECT sum(v) + $1 FROM sales | SELECT (sum(v) + \"$1\") AS \"(sum(v) + $1)\" FROM sales | "
	           "text: SELECT v FROM sales | SELECT v FROM sales",
	           "the texts and their statements");

	for (auto statement :
	     {"EXECUTE 'SELECT * FROM secret'", "n := EXECUTE 'SELECT count(*) FROM secret'",
	      "FOR r IN EXECUTE 'SELECT * FROM secret' LOOP END LOOP", "EXECUTE 'EXECUTE ''SELECT * FROM secret'''",
	      "EXECUTE 'SELECT $1' USING (SELECT v FROM secret)", "EXECUTE (SELECT v::TEXT FROM secret)",
	      "EXECUTE 'IF false THEN SELECT * FROM secret; END IF'"}) {
		CheckEqual(ErrorOf(user, string("DO $$ DECLARE n INT; BEGIN ") + statement + "; END $$"),
		           "Permission Error: no right to read \"secret\"", statement);
	}
	auto error = user.Query("DO $$ BEGIN EXECUTE 'SELECT 1; CALL other()'; END $$")->GetError();
	CheckEqual(StringUtil::Contains(error, "no right to call \"other\"") &&
	                   StringUtil::Contains(error, "LINE 1: SELECT 1; CALL other()")
	               ? "both"
	               : error,
	           "both", "the error shows its place in the text");
	CheckEqual(ErrorOf(user, "DO $$ DECLARE s TEXT; BEGIN BEGIN EXECUTE 'SELECT * FROM secret';"
	                         " EXCEPTION WHEN insufficient_privilege THEN s := sqlstate; END;"
	                         " IF s <> '42501' OR s IS NULL THEN RAISE EXCEPTION '%', s; END IF; END $$"),
	           "", "a handler sees a refused text as what it is");
}

//! A procedure that the platform keeps itself
static void TestOwnBody(Connection &admin) {
	const string body = "DECLARE r INT; BEGIN r := EXECUTE 'SELECT sum(v) FROM sales WHERE v > $1' USING low;"
	                    " RETURN r + (SELECT count(*) FROM sales); END";
	PlSignature signature;
	signature.name = Identifier("p");
	signature.is_procedure = true;
	signature.parameters.push_back({Identifier("low"), LogicalType::INTEGER, PlParameterMode::IN});
	admin.BeginTransaction();
	{
		auto block = ParsePlFunctionBody(*admin.context, body, signature);
		CheckPlBlock(*block, body, make_shared_ptr<HostPlatform>(), signature);
		// kept as a tree, compiled for each call
		auto program = CompilePlBlock(*admin.context, block->CopyBlock(), body, signature);
		PlExecutor executor(*admin.context, *program, 1);
		executor.frame.data[0].SetValue(0, Value::INTEGER(10));
		executor.Run();
		CheckEqual(executor.frame.data[program->result_slot].GetValue(0).ToString(), "22",
		           "a body of the platform's own");
	}
	admin.Rollback();
}

int main() {
	try {
		DuckDB db;
		db.LoadStaticExtension<CoreFunctionsExtension>();
		db.LoadStaticExtension<HostExtension>();
		Connection admin(db);
		CheckEqual(ValueOf(admin, "SELECT plducksql_version()"), "inside host", "the version");
		for (auto sql : {"CREATE TABLE sales AS SELECT * FROM (VALUES (1, 10), (1, 20), (2, 400)) t(tenant, v)",
		                 "CREATE TABLE secret AS SELECT 1 AS v", "CREATE TABLE log (v INT)",
		                 "CREATE PROCEDURE granted() AS $$ BEGIN SELECT v FROM secret; END $$"}) {
			CheckEqual(ErrorOf(admin, sql), "", sql);
		}
		Connection user(db);
		CheckEqual(ErrorOf(user, "CALL add_grammar_extension('host')"), "", "the platform takes the connection");
		TestBlocks(admin, user);
		TestTexts(user);
		TestOwnBody(admin);
		CheckEqual(to_string(HostPlatform::alive), "0", "no platform outlives its statement");

		string error;
		try {
			db.LoadStaticExtension<SecondExtension>();
		} catch (std::exception &ex) {
			error = ErrorData(ex).RawMessage();
		}
		CheckEqual(error, "this database has plducksql already: another extension brought it", "a second copy");
	} catch (std::exception &ex) {
		CheckEqual(ex.what(), "", "exception");
	}
	std::cout << (failures ? "host: FAILED\n" : "host: ok\n");
	return failures ? 1 : 0;
}
