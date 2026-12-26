// The tree of a block: who may write DO, what a walk sees and what it may replace.
#include "pl_grammar.hpp"
#include "pl_plan.hpp"
#include "plducksql_extension.hpp"
#include "test.hpp"

#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"

using namespace plducksql;

static string ErrorOf(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	return result->HasError() ? result->GetError() : "";
}

static bool ReadsDo(Connection &con) {
	return ErrorOf(con, "DO 'BEGIN END'").empty();
}

static string PlanToString(const PlPlanNode &node) {
	auto result = node.TypeName() + "[" + node.ToString();
	for (auto &child : node.children) {
		result += " " + PlanToString(*child);
	}
	return result + "]";
}

//! ANSWER, an expression of another extension
class ToyGrammar : public GrammarExtension {
public:
	ToyGrammar() : GrammarExtension("toy", "ANSWER") {
	}
	static arena_ptr<TransformResultValue> Finalize(PEGTransformer &transformer, ParseResult &) {
		return transformer.MakeResult<unique_ptr<ParsedExpression>>(ConstantExpression::Integer(42));
	}
	static arena_ptr<TransformProcess> Start(PEGTransformer &transformer, ParseResult &parse_result) {
		return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, Finalize);
	}
	vector<GrammarChange> GetChanges() const override {
		return {GrammarChange::AddRule("ToyAnswer <- 'ANSWER' 'PLEASE'", Start),
		        GrammarChange::PrependChoice("SingleExpression", "ToyAnswer")};
	}
};

//! Reads each statement of a connection through a rule of its own, as duckdb-acl does on a connection of a user
class WrapGrammar : public GrammarExtension {
public:
	WrapGrammar() : GrammarExtension("wrap", "Every top-level statement") {
	}
	static arena_ptr<TransformResultValue> Finalize(PEGTransformer &transformer, ParseResult &parse_result) {
		wrapped++;
		auto statement =
		    transformer.Transform<unique_ptr<SQLStatement>>(parse_result.Cast<ListParseResult>().GetChild(0));
		return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statement));
	}
	static arena_ptr<TransformProcess> Start(PEGTransformer &transformer, ParseResult &parse_result) {
		return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, Finalize);
	}
	vector<GrammarChange> GetChanges() const override {
		return {GrammarChange::AddRule("WrapStatement <- Statement", Start),
		        GrammarChange::ReplaceRule("TopLevelStatement <- WrapStatement? (';'+ / EndOfInput)")};
	}
	static idx_t wrapped;
};
idx_t WrapGrammar::wrapped = 0;

//! Writes down what it meets and puts its own in place of every leaf
class Replace : public PlVisitor {
public:
	explicit Replace(ClientContext &context) : context(context) {
	}
	void VisitNode(PlNode &node) override {
		nodes++;
		PlVisitor::VisitNode(node);
	}
	void VisitStatement(unique_ptr<SQLStatement> &statement) override {
		seen.push_back(statement->ToString());
		Parser parser(context);
		parser.ParseQuery("SELECT 'replaced'");
		statement = std::move(parser.statements[0]);
	}
	void VisitExpression(unique_ptr<ParsedExpression> &expression) override {
		seen.push_back(expression->ToString());
		expression = ConstantExpression::Integer(7);
	}
	void VisitType(LogicalType &type) override {
		seen.push_back(type.ToString());
		type = LogicalType::BLOB;
	}

	ClientContext &context;
	idx_t nodes = 0;
	vector<string> seen;
};

static void TestConnections() {
	DuckDB db;
	Connection before(db);
	Check(!ReadsDo(before), "DO without the extension");
	db.LoadStaticExtension<PlducksqlExtension>();
	Connection after(db);
	Check(ReadsDo(before), "DO in a connection opened before the load");
	Check(ReadsDo(after), "DO in a connection opened after the load");
}

static void TestOtherGrammar() {
	DuckDB db;
	GrammarExtension::Register(*db.instance, make_shared_ptr<ToyGrammar>());
	Connection con(db);
	CheckEqual(ErrorOf(con, "CALL add_grammar_extension('toy')"), "", "the toy grammar is switched on");
	db.LoadStaticExtension<PlducksqlExtension>();
	Check(ErrorOf(con, "SELECT ANSWER PLEASE").empty(), "the grammar of another extension stays");
	Check(ReadsDo(con), "DO next to another grammar");
	con.BeginTransaction();
	auto block = ParsePlBlock(*con.context, "DECLARE a INT; BEGIN a := ANSWER PLEASE; SELECT ANSWER PLEASE; END");
	con.Rollback();
	CheckEqual(PlanToString(*BuildPlPlan(std::move(block))),
	           "BLOCK[ ASSIGN[a INTEGER := NULL] ASSIGN[a := 42] RUN[SELECT 42]]", "another grammar in a body");

	// switched on by a user after the load
	Connection late(db);
	Check(ErrorOf(late, "CALL add_grammar_extension('toy')").empty(), "the toy grammar is added");
	Check(ErrorOf(late, "SELECT * FROM plducksql_plan('BEGIN SELECT ANSWER PLEASE; END')").empty(),
	      "a grammar added after the load works in a body");
}

static void TestWrappedStatements() {
	// before the language on the connection, and after it
	for (auto is_first : {true, false}) {
		DuckDB db;
		Connection con(db);
		if (!is_first) {
			db.LoadStaticExtension<PlducksqlExtension>();
		}
		GrammarExtension::Register(*db.instance, make_shared_ptr<WrapGrammar>());
		CheckEqual(ErrorOf(con, "CALL add_grammar_extension('wrap')"), "", "the wrapping grammar is switched on");
		if (is_first) {
			db.LoadStaticExtension<PlducksqlExtension>();
		}
		WrapGrammar::wrapped = 0;
		CheckEqual(ErrorOf(con, "DO $$ DECLARE a INT; b INT; BEGIN IF true THEN a := SELECT 1; END IF; SELECT a;"
		                        " EXECUTE 'b := $1; SELECT 2; IF b = 1 THEN SELECT 3; END IF' USING a, OUT b;"
		                        " a := EXECUTE 'SELECT 4'; END $$"),
		           "", "a body under a rule around statements");
		Check(WrapGrammar::wrapped == 1, "a rule around statements sees the DO and nothing of its body");
	}
}

static void TestWalk() {
	DuckDB db;
	db.LoadStaticExtension<PlducksqlExtension>();
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT 1; DO $$ DECLARE a INT := 1; b VARCHAR; BEGIN"
	                  " a := 2; (a, b) := (SELECT 3, 4);"
	                  " IF a = 5 THEN SELECT 6; ELSIF a = 7 THEN DELETE FROM t; ELSE BEGIN SELECT 8; END; END IF;"
	                  " WHILE a < 9 LOOP EXIT WHEN a = 10; END LOOP;"
	                  " FOR r IN SELECT 11 LOOP RAISE EXCEPTION '% %', 12, 13; END LOOP;"
	                  " LOOP CONTINUE; RETURN; END LOOP; CALL s.p(14, n => a); END $$");
	Check(!GetPlBlock(*parser.statements[0]), "SELECT is not a block");
	auto copy = parser.statements[1]->Copy();
	auto block = GetPlBlock(*parser.statements[1]);
	Check(block.get() != nullptr, "DO is a block");

	Replace replace(*con.context);
	replace.VisitNode(*block);
	CheckEqual(StringUtil::Join(replace.seen, " | "),
	           "INTEGER | 1 | VARCHAR | 2 | SELECT 3, 4 | (a = 5) | SELECT 6 | (a = 7) | DELETE FROM t | SELECT 8 | "
	           "(a < 9) | (a = 10) | SELECT 11 | 12 | 13 | 14 | a",
	           "a walk sees every leaf in order");
	Check(replace.nodes == 16, "a walk sees every node: " + to_string(replace.nodes));
	CheckEqual(PlanToString(*BuildPlPlan(block->CopyBlock())),
	           "BLOCK[ ASSIGN[a BLOB := 7] ASSIGN[b BLOB := NULL] ASSIGN[a := 7] ASSIGN[(a, b) RUN[SELECT 'replaced']]"
	           " IF[ BLOCK[WHEN 7 RUN[SELECT 'replaced']] BLOCK[WHEN 7 RUN[SELECT 'replaced']]"
	           " BLOCK[ELSE BLOCK[ RUN[SELECT 'replaced']]]]"
	           " LOOP[WHILE 7 EXIT[EXIT WHEN 7]] LOOP[FOR r RUN[SELECT 'replaced'] RAISE['% %', 7, 7]]"
	           " LOOP[ EXIT[CONTINUE] EXIT[RETURN]] CALL[s.p(7, n => 7)]]",
	           "the plan is made of what the walk put in");

	Replace untouched(*con.context);
	untouched.VisitNode(*GetPlBlock(*copy));
	Check(untouched.seen == replace.seen, "a copy made before the walk keeps its own leaves");
	con.Rollback();
}

static void TestRows() {
	DuckDB db;
	db.LoadStaticExtension<PlducksqlExtension>();
	Connection con(db);
	con.BeginTransaction();
	PlSignature signature;
	signature.returns_rows = LogicalType::STRUCT({{Identifier("a"), LogicalType::INTEGER}});
	auto block = ParsePlFunctionBody(*con.context,
	                                 "DECLARE c INT; t TABLE (x INT); BEGIN RETURN NEXT 1, 2; RETURN QUERY SELECT 3; c "
	                                 ":= CALL p(4); RETURN QUERY CALL p(5); END",
	                                 signature);
	auto copy = block->CopyBlock();
	CheckEqual(PlanToString(*BuildPlPlan(std::move(copy))),
	           "BLOCK[ ASSIGN[c INTEGER := NULL] TABLE[t (x INTEGER)] ROWS[1, 2] ROWS[ RUN[SELECT 3]] CALL[c := p(4)] "
	           "CALL[RETURN QUERY p(5)]]",
	           "rows in a plan");
	Replace replace(*con.context);
	replace.VisitNode(*block);
	CheckEqual(StringUtil::Join(replace.seen, " | "), "INTEGER | STRUCT(x INTEGER) | 1 | 2 | SELECT 3 | 4 | 5",
	           "a walk sees returned rows");
	con.Rollback();
}

static void TestHandlers() {
	DuckDB db;
	db.LoadStaticExtension<PlducksqlExtension>();
	Connection con(db);
	con.BeginTransaction();
	auto block = ParsePlBlock(*con.context, "BEGIN SELECT 1; EXCEPTION WHEN unique_violation THEN SELECT 2; RAISE; "
	                                        "WHEN OTHERS THEN RAISE EXCEPTION '%', 3 USING ERRCODE = '50001'; END");
	Replace replace(*con.context);
	replace.VisitNode(*block);
	CheckEqual(StringUtil::Join(replace.seen, " | "), "SELECT 1 | SELECT 2 | 3 | '50001'", "a walk sees handlers");
	CheckEqual(PlanToString(*BuildPlPlan(block->CopyBlock())),
	           "BLOCK[ TRY[ BLOCK[ RUN[SELECT 'replaced']] BLOCK[EXCEPTION WHEN SQLSTATE '23505' RUN[SELECT "
	           "'replaced'] RAISE[]] BLOCK[EXCEPTION WHEN OTHERS RAISE['%', 7 USING ERRCODE = 7]]]]",
	           "handlers in a plan");
	con.Rollback();
}

static void TestTransactions() {
	DuckDB db;
	db.LoadStaticExtension<PlducksqlExtension>();
	Connection con(db);
	con.BeginTransaction();
	auto block = ParsePlBlock(
	    *con.context,
	    "DECLARE t TRANSACTION ON erp; a INT; b INT; BEGIN BEGIN t USING a; "
	    "AT t INTO b DO SELECT 1; IF a = 2 THEN CALL p(3); END IF; END AT; "
	    "AT t DELETE FROM x; COMMIT t; ROLLBACK t; TRANSACTION t USING a INTO b RETRY 3 DO SELECT 4; EXCEPTION "
	    "WHEN OTHERS THEN SELECT 5; END TRANSACTION; END");
	auto copy = block->CopyBlock();
	Replace replace(*con.context);
	replace.VisitNode(*block);
	CheckEqual(StringUtil::Join(replace.seen, " | "),
	           "INTEGER | INTEGER | SELECT 1 | (a = 2) | 3 | DELETE FROM x | SELECT 4 | SELECT 5",
	           "a walk sees what a transaction runs");
	CheckEqual(PlanToString(*BuildPlPlan(std::move(copy))),
	           "BLOCK[ TRANSACTION[t ON erp] ASSIGN[a INTEGER := NULL] ASSIGN[b INTEGER := NULL] BEGIN[t USING a] "
	           "AT[t INTO b RUN[SELECT 1] IF[ BLOCK[WHEN (a = 2) CALL[p(3)]]]] AT[t RUN[DELETE FROM x]] COMMIT[t] "
	           "ROLLBACK[t] BLOCK[ TRY[ BLOCK[ WHOLE TRANSACTION[t USING a INTO b RETRY 3 RUN[SELECT 4]]] "
	           "BLOCK[EXCEPTION WHEN OTHERS RUN[SELECT 5]]]]]",
	           "transactions in the plan of a copy");
	con.Rollback();
}

void TestTree() {
	TestConnections();
	TestOtherGrammar();
	TestWrappedStatements();
	TestWalk();
	TestRows();
	TestHandlers();
	TestTransactions();
}
