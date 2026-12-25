// The tree of a block: who may write DO, what a walk sees and what it may replace. Exits with 1 on a failed check
#include "pl_grammar.hpp"
#include "pl_plan.hpp"
#include "plducksql_extension.hpp"

#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/grammar_extension.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"

#include <iostream>

using namespace plducksql;

static int failures = 0;

static void Check(bool ok, const string &what) {
	if (!ok) {
		failures++;
		std::cerr << "FAILED: " << what << "\n";
	}
}

static void CheckEqual(const string &actual, const string &expected, const string &what) {
	Check(actual == expected, what + "\n  expected: " + expected + "\n  actual:   " + actual);
}

static string ErrorOf(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	return result->HasError() ? result->GetError() : "";
}

static bool ReadsDo(Connection &con) {
	return StringUtil::Contains(ErrorOf(con, "DO 'BEGIN END'"), "not implemented yet");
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
	                  " FOR r IN SELECT 11 LOOP RAISE EXCEPTION 'x', 12, 13; END LOOP;"
	                  " LOOP CONTINUE; RETURN; END LOOP; END $$");
	Check(!GetPlBlock(*parser.statements[0]), "SELECT is not a block");
	auto copy = parser.statements[1]->Copy();
	auto block = GetPlBlock(*parser.statements[1]);
	Check(block.get() != nullptr, "DO is a block");

	Replace replace(*con.context);
	replace.VisitNode(*block);
	CheckEqual(StringUtil::Join(replace.seen, " | "),
	           "INTEGER | 1 | VARCHAR | 2 | SELECT 3, 4 | (a = 5) | SELECT 6 | (a = 7) | DELETE FROM t | SELECT 8 | "
	           "(a < 9) | (a = 10) | SELECT 11 | 12 | 13",
	           "a walk sees every leaf in order");
	Check(replace.nodes == 15, "a walk sees every node: " + to_string(replace.nodes));
	CheckEqual(PlanToString(*BuildPlPlan(block->CopyBlock())),
	           "BLOCK[ ASSIGN[a BLOB := 7] ASSIGN[b BLOB := NULL] ASSIGN[a := 7] ASSIGN[(a, b) RUN[SELECT 'replaced']]"
	           " IF[ BLOCK[WHEN 7 RUN[SELECT 'replaced']] BLOCK[WHEN 7 RUN[SELECT 'replaced']]"
	           " BLOCK[ELSE BLOCK[ RUN[SELECT 'replaced']]]]"
	           " LOOP[WHILE 7 EXIT[EXIT WHEN 7]] LOOP[FOR r RUN[SELECT 'replaced'] RAISE['x', 7, 7]]"
	           " LOOP[ EXIT[CONTINUE] EXIT[RETURN]]]",
	           "the plan is made of what the walk put in");

	Replace untouched(*con.context);
	untouched.VisitNode(*GetPlBlock(*copy));
	Check(untouched.seen == replace.seen, "a copy made before the walk keeps its own leaves");
	con.Rollback();
}

int main() {
	try {
		TestConnections();
		TestOtherGrammar();
		TestWalk();
	} catch (std::exception &ex) {
		Check(false, string("exception: ") + ex.what());
	}
	if (failures == 0) {
		std::cout << "test_tree: ok\n";
	}
	return failures ? 1 : 0;
}
