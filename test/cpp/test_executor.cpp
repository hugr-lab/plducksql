// The executor on many rows at once, as functions will run it, and its cancellation
#include "pl_connection.hpp"
#include "pl_error.hpp"
#include "pl_executor.hpp"
#include "pl_grammar.hpp"
#include "pl_marks.hpp"
#include "pl_variables.hpp"
#include "plducksql_extension.hpp"
#include "test.hpp"

#include "core_functions_extension.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

using namespace plducksql;

static unique_ptr<PlProgram> Compile(Connection &con, const string &body, const vector<PlParameter> &parameters) {
	return CompilePlBlock(*con.context, ParsePlBlock(*con.context, body), body, {Identifier(), parameters, {}});
}

//! Rows that turn a different number of times, go into different branches and leave at different places
static void TestManyRows(Connection &con) {
	const string body = R"(
DECLARE i INT := 0; s VARCHAR := ''; l INT[] := []; out_text VARCHAR := ''; out_number INT; BEGIN
  <<turns>> WHILE i < n % 7 LOOP
    i := i + 1;
    IF (n + i) % 3 = 0 THEN CONTINUE; ELSIF n % 5 = 1 THEN s := s || 'five '; ELSE l := l || [n * i]; END IF;
    LOOP s := s || i || ' padding that does not fit inline '; EXIT turns WHEN i = 4 AND n % 2 = 0; EXIT; END LOOP;
  END LOOP;
  IF n % 11 = 0 THEN out_text := NULL; RETURN; END IF;
  out_text := concat_ws('|', n, i, s, l);
  out_number := CASE WHEN n % 4 = 0 THEN NULL ELSE i END;
END)";
	con.BeginTransaction();
	auto program = Compile(con, body, {{Identifier("n"), LogicalType::INTEGER}});
	for (idx_t count : {idx_t(1), idx_t(3), idx_t(STANDARD_VECTOR_SIZE)}) {
		PlExecutor together(*con.context, *program, count);
		for (idx_t row = 0; row < count; row++) {
			together.frame.data[0].SetValue(row, Value::INTEGER(NumericCast<int32_t>(row)));
		}
		together.Run();
		idx_t different = 0;
		for (idx_t row = 0; row < count; row++) {
			PlExecutor alone(*con.context, *program, 1);
			alone.frame.data[0].SetValue(0, Value::INTEGER(NumericCast<int32_t>(row)));
			alone.Run();
			for (idx_t column = 0; column < program->slots.size(); column++) {
				auto expected = alone.frame.GetValue(column, 0).ToString();
				different += together.frame.GetValue(column, row).ToString() != expected;
			}
		}
		Check(different == 0, to_string(count) + " rows at once differ from the same rows one by one in " +
		                          to_string(different) + " values");
	}
	// the parameter, FOUND and ROW_COUNT, then the variables. By hand, so that both ways are not wrong together
	PlExecutor executor(*con.context, *program, 2);
	executor.frame.data[0].SetValue(0, Value::INTEGER(2));
	executor.frame.data[0].SetValue(1, Value::INTEGER(11));
	executor.Run();
	CheckEqual(executor.frame.GetValue(6, 0).ToString(), "2|2|2 padding that does not fit inline |4", "row of 2");
	CheckEqual(executor.frame.GetValue(6, 1).ToString(), "NULL", "row of 11");
	con.Rollback();
}

//! An error of one row stops all of them
static void TestErrorOfOneRow(Connection &con) {
	con.BeginTransaction();
	auto program = Compile(con, "BEGIN IF n = 1500 THEN RAISE EXCEPTION 'row %', n; END IF; END",
	                       {{Identifier("n"), LogicalType::INTEGER}});
	PlExecutor executor(*con.context, *program, STANDARD_VECTOR_SIZE);
	for (idx_t row = 0; row < STANDARD_VECTOR_SIZE; row++) {
		executor.frame.data[0].SetValue(row, Value::INTEGER(NumericCast<int32_t>(row)));
	}
	string error;
	try {
		executor.Run();
	} catch (std::exception &ex) {
		error = ErrorData(ex).RawMessage();
	}
	Check(StringUtil::StartsWith(error, "row 1500\n\nLINE 1: "), "the error of a row: " + error);
	con.Rollback();
}

//! A query runs once for each row that gets to it, with the variables of that row
static void TestQueryOfManyRows(Connection &con) {
	con.BeginTransaction();
	const string body = R"(DECLARE s VARCHAR; seen BIGINT; BEGIN
  IF n % 3 = 0 THEN RETURN; END IF;
  s := SELECT string_agg(i, '') FROM range(n) r(i);
  SELECT * FROM range(n); seen := row_count;
END)";
	auto program = Compile(con, body, {{Identifier("n"), LogicalType::INTEGER}});
	auto executor = make_uniq<PlExecutor>(*con.context, *program, 7);
	for (idx_t row = 0; row < 7; row++) {
		executor->frame.data[0].SetValue(row, Value::INTEGER(NumericCast<int32_t>(row)));
	}
	executor->Run();
	string result;
	for (idx_t row = 0; row < 7; row++) {
		result += executor->frame.GetValue(3, row).ToString() + ":" + executor->frame.GetValue(4, row).ToString() + " ";
	}
	CheckEqual(result, "NULL:NULL 0:1 01:2 NULL:NULL 0123:4 01234:5 NULL:NULL ", "a query for each row");
	executor.reset();
	con.Rollback();
}

static string FirstValue(unique_ptr<QueryResult> result) {
	if (result->HasError()) {
		return result->GetError();
	}
	auto chunk = result->Fetch();
	return chunk ? chunk->GetValue(0, 0).ToString() : "no rows";
}

//! One query serves all rows, but not when it has to run for each of them
static void TestQueryCount(Connection &con, const string &query, idx_t expected) {
	con.BeginTransaction();
	{
		auto program =
		    Compile(con, "DECLARE s VARCHAR; BEGIN s := " + query + "; END", {{Identifier("n"), LogicalType::INTEGER}});
		PlExecutor executor(*con.context, *program, 100);
		for (idx_t row = 0; row < 100; row++) {
			executor.frame.data[0].SetValue(row, Value::INTEGER(NumericCast<int32_t>(row)));
		}
		executor.Run();
		Check(executor.query_count == expected, query + ": " + to_string(executor.query_count) + " queries");
	}
	con.Rollback();
}

//! A loop of its own for each row, with a different number of turns
static void TestLoopOfManyRows(Connection &con) {
	con.BeginTransaction();
	const string body = R"(DECLARE s VARCHAR := ''; turns BIGINT; BEGIN
  <<l>> FOR i IN FROM range(n) LOOP
    CONTINUE WHEN i = 1;
    FOR r IN SELECT q AS a, q * n AS b FROM (VALUES (1), (2)) v(q) LOOP s := s || r.b; EXIT l WHEN i = 3; END LOOP;
  END LOOP;
  turns := row_count;
END)";
	auto program = Compile(con, body, {{Identifier("n"), LogicalType::INTEGER}});
	auto executor = make_uniq<PlExecutor>(*con.context, *program, 6);
	for (idx_t row = 0; row < 6; row++) {
		executor->frame.data[0].SetValue(row, Value::INTEGER(NumericCast<int32_t>(row)));
	}
	executor->Run();
	string result;
	for (idx_t row = 0; row < 6; row++) {
		result += executor->frame.GetValue(3, row).ToString() + ":" + executor->frame.GetValue(4, row).ToString() + " ";
	}
	CheckEqual(result, ":0 12:1 24:2 3636:3 48484:4 5105105:4 ", "a loop for each row");
	executor.reset();
	con.Rollback();
}

//! The rows of range are read while the body writes in the same transaction
//! The errors of writes, which no handler sees yet: names in the text must not lead to another kind
static void TestSqlStates(DuckDB &db) {
	Connection con(db);
	Connection other(db);
	auto state_of = [](Connection &connection, const string &query) {
		auto result = connection.Query(query);
		return result->HasError() ? GetSqlState(result->GetErrorObject()) : string("no error");
	};
	for (string query :
	     {"CREATE TABLE \"check duplicate key\" (\"foreign key\" INT PRIMARY KEY)",
	      "INSERT INTO \"check duplicate key\" VALUES (1)",
	      "CREATE TABLE \"duplicate key\" (\"check\" INT NOT NULL, c INT CHECK (c > 0), u VARCHAR UNIQUE, "
	      "r INT REFERENCES \"check duplicate key\" (\"foreign key\"))",
	      "INSERT INTO \"duplicate key\" VALUES (1, 1, 'not null check foreign key', 1)"}) {
		CheckEqual(state_of(con, query), "no error", query);
	}
	const string insert = "INSERT INTO \"duplicate key\" VALUES ";
	CheckEqual(state_of(con, "INSERT INTO \"check duplicate key\" VALUES (1)"), "23505", "a primary key");
	CheckEqual(state_of(con, "INSERT INTO \"check duplicate key\" VALUES (2), (2)"), "23505", "a key in one insert");
	CheckEqual(state_of(con, insert + "(1, 1, 'not null check foreign key', 1)"), "23505", "a unique column");
	CheckEqual(state_of(con, insert + "(NULL, 1, 'a', 1)"), "23502", "not null");
	CheckEqual(state_of(con, insert + "(1, -1, 'a', 1)"), "23514", "a check");
	CheckEqual(state_of(con, insert + "(1, 1, 'a', 5)"), "23503", "a foreign key");
	CheckEqual(state_of(con, "DELETE FROM \"check duplicate key\""), "23503", "a key that is referenced");
	CheckEqual(state_of(con, "CREATE TABLE \"duplicate key\" (i INT)"), "42P07", "a table that exists");
	CheckEqual(state_of(con, "CREATE SCHEMA main"), "42710", "a schema that exists");
	con.Query("CREATE TABLE conflict AS SELECT 1 AS i");
	con.BeginTransaction();
	other.BeginTransaction();
	CheckEqual(state_of(con, "UPDATE conflict SET i = 2"), "no error", "the first update");
	CheckEqual(state_of(other, "UPDATE conflict SET i = 3"), "40001", "a conflict");
	con.Rollback();
	other.Rollback();
	con.Query("DROP TABLE conflict");
}

static void TestCounterBesideWrites(Connection &con) {
	con.Query("CREATE TABLE written(i BIGINT)");
	auto block = con.Query("DO $$ BEGIN FOR i IN SELECT i FROM range(3000000) r(i) LOOP EXIT WHEN i = 400000; "
	                       "IF i % 1000 = 0 THEN INSERT INTO written VALUES (i); END IF; END LOOP; END $$");
	Check(!block->HasError(), "a counter beside writes" + (block->HasError() ? block->GetError() : ""));
	CheckEqual(FirstValue(con.Query("SELECT count(*) || ' ' || max(i) FROM written")), "400 399000",
	           "the rows written");
}

//! Replaces every query a block holds, those inside of expressions too
class ReplaceQueries : public PlVisitor {
public:
	explicit ReplaceQueries(ClientContext &context) : context(context) {
	}
	void VisitStatement(unique_ptr<SQLStatement> &statement) override {
		Parser parser(context);
		parser.ParseQuery("SELECT 7");
		statement = std::move(parser.statements[0]);
	}
	void VisitExpression(unique_ptr<ParsedExpression> &expression) override {
		if (expression->HasSubquery()) {
			expression = ConstantExpression::Boolean(false);
		}
	}

	ClientContext &context;
};

//! What a platform puts in place of a query is what runs: no original is taken from anywhere else
static void TestReplacedQueries(Connection &con) {
	con.BeginTransaction();
	const string body = R"(DECLARE a INT; b INT; c BOOLEAN := (SELECT error('c')); BEGIN
  a := SELECT error('a');
  (b) := (SELECT error('b'));
  SELECT error('select');
  INSERT INTO missing VALUES (1);
  CREATE TABLE made (i INT);
  IF (SELECT error('if')) THEN a := 0; ELSIF EXISTS (SELECT error('elsif')) THEN a := 1; END IF;
  WHILE (SELECT error('while')) LOOP a := 2; END LOOP;
  LOOP EXIT WHEN NOT coalesce(c, false); END LOOP;
END)";
	auto block = ParsePlBlock(*con.context, body);
	ReplaceQueries replace(*con.context);
	replace.VisitNode(*block);
	auto program = CompilePlBlock(*con.context, std::move(block), body);
	auto executor = make_uniq<PlExecutor>(*con.context, *program, 1);
	executor->Run();
	CheckEqual(executor->frame.GetValue(2, 0).ToString() + executor->frame.GetValue(3, 0).ToString(), "77",
	           "the variables after replaced queries");
	executor.reset();
	Check(con.Query("FROM made")->HasError(), "an original statement ran");
	con.Rollback();
}

//! Puts a text of its own in the place of each one
class ReplaceTexts : public PlVisitor {
public:
	void VisitDynamicSql(PlDynamicSql &dynamic) override {
		PlVisitor::VisitDynamicSql(dynamic);
		seen.push_back(dynamic.ToString());
		dynamic.text = ConstantExpression::String(dynamic.outputs.empty() ? "SELECT $1 + 1" : "b := $1 + 1");
	}
	void VisitExpression(unique_ptr<ParsedExpression> &) override {
		expressions++;
	}

	vector<string> seen;
	idx_t expressions = 0;
};

//! A walk meets every EXECUTE, whatever it stands in, and its replacement is what runs
static void TestReplacedTexts(Connection &con) {
	con.BeginTransaction();
	const string body = R"(DECLARE a INT; b INT; c INT := 0; BEGIN
  a := EXECUTE 'a' USING 1;
  EXECUTE 'b' USING x => a, OUT b;
  FOR r IN EXECUTE 'c' USING b LOOP c := c + r; END LOOP;
END)";
	auto original = ParsePlBlock(*con.context, body);
	auto block = original->CopyBlock();
	original.reset();
	ReplaceTexts replace;
	replace.VisitNode(*block);
	CheckEqual(StringUtil::Join(replace.seen, "; "), "'a' USING 1; 'b' USING x => a, OUT b; 'c' USING b",
	           "the EXECUTE of a body");
	// that of the DECLARE, three texts, three values and the assignment in the loop
	CheckEqual(to_string(replace.expressions), "8", "the expressions beside them");
	auto program = CompilePlBlock(*con.context, std::move(block), body);
	auto executor = make_uniq<PlExecutor>(*con.context, *program, 1);
	executor->Run();
	CheckEqual(executor->frame.GetValue(2, 0).ToString() + executor->frame.GetValue(3, 0).ToString() +
	               executor->frame.GetValue(4, 0).ToString(),
	           "234", "the variables after replaced texts");
	executor.reset();
	con.Rollback();
}

//! Adds a condition to every query that reads the table "sales", as a platform with rules for rows does
class AddCondition : public PlVisitor {
public:
	void VisitStatement(unique_ptr<SQLStatement> &statement) override {
		if (statement->type == StatementType::SELECT_STATEMENT) {
			Query(*statement->Cast<SelectStatement>().node);
		} else if (statement->type == StatementType::INSERT_STATEMENT) {
			Query(*statement->Cast<InsertStatement>().node->select_statement->node);
		}
	}
	void VisitExpression(unique_ptr<ParsedExpression> &expression) override {
		if (expression->GetExpressionClass() == ExpressionClass::SUBQUERY) {
			Query(*expression->Cast<SubqueryExpression>().SubqueryMutable()->node);
		}
	}

private:
	static void Query(QueryNode &node) {
		auto &select = node.Cast<SelectNode>();
		if (select.from_table->type != TableReferenceType::BASE_TABLE ||
		    select.from_table->Cast<BaseTableRef>().Table() != Identifier("sales")) {
			return;
		}
		unique_ptr<ParsedExpression> condition = make_uniq<ComparisonExpression>(
		    ExpressionType::COMPARE_EQUAL, make_uniq<ColumnRefExpression>("tenant"), ConstantExpression::Integer(1));
		if (select.where_clause) {
			condition = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(condition),
			                                             std::move(select.where_clause));
		}
		select.where_clause = std::move(condition);
	}
};

//! A column that comes in after the names are marked is a column, whatever variables there are
static void TestAddedColumns(Connection &con) {
	con.Query("CREATE TABLE sales AS FROM (VALUES (1, 10), (1, 5), (2, 20)) v(tenant, v)");
	const vector<pair<string, string>> bodies = {
	    {"BEGIN n := SELECT sum(v) FROM sales; END", "a query"},
	    {"BEGIN n := (SELECT sum(v) FROM sales WHERE v > 0); END", "an expression"},
	    {"BEGIN FOR i IN SELECT v FROM sales LOOP n := coalesce(n, 0) + i; END LOOP; END", "a loop"},
	    {"BEGIN INSERT INTO sold SELECT v FROM sales; n := SELECT sum(v) FROM sold; END", "a table variable"},
	    {"BEGIN BEGIN t; AT t INTO n DO n := SELECT sum(v) FROM sales; END AT; COMMIT t; END", "a transaction"},
	};
	for (auto &entry : bodies) {
		// the variable has the name of the column, with another value
		auto body = "DECLARE n INT; tenant INT := 2; sales INT; sold TABLE (v INT); t TRANSACTION; " + entry.first;
		auto run = [&](bool is_marked) {
			con.BeginTransaction();
			string result;
			try {
				auto block = ParsePlBlock(*con.context, body);
				if (is_marked) {
					MarkPlNames(*block, body);
				}
				AddCondition platform;
				platform.VisitNode(*block);
				auto program = CompilePlBlock(*con.context, std::move(block), body);
				PlExecutor executor(*con.context, *program, 1);
				executor.Run();
				result = executor.frame.GetValue(2, 0).ToString();
			} catch (std::exception &ex) {
				result = ErrorData(ex).RawMessage();
			}
			con.Rollback();
			return result;
		};
		CheckEqual(run(true), "15", "a column added to " + entry.second);
		Check(StringUtil::Contains(run(false), "tenant"), "without marks the names meet in " + entry.second);
	}
	con.Query("DROP TABLE sales");
}

//! Blocks that fail beside a big join of another connection, and one that is always right
static void TestFailingBlocks(DuckDB &db) {
	std::atomic<bool> done {false};
	std::atomic<idx_t> wrong {0};
	std::thread join([&]() {
		Connection con(db);
		while (!done) {
			wrong += FirstValue(con.Query("SELECT count(*) FROM range(300000) a(i) JOIN range(300000) b(j) "
			                              "ON i = j")) != "300000";
		}
	});
	vector<std::thread> blocks;
	for (idx_t t = 0; t < 3; t++) {
		blocks.emplace_back([&, t]() {
			Connection con(db);
			con.Query("CREATE TEMP TABLE own(i BIGINT)");
			for (idx_t i = 0; i < 700; i++) {
				auto failed = con.Query("DO $$ DECLARE n BIGINT; BEGIN INSERT INTO own FROM range(10); "
				                        "n := SELECT count(*) FROM own a JOIN own b ON a.i = b.i; "
				                        "SELECT error('stop ' || n) FROM own; END $$");
				wrong += !failed->HasError() || !StringUtil::Contains(failed->GetError(), "stop 10");
			}
			wrong += FirstValue(con.Query("SELECT count(*) FROM own")) != "0";
		});
	}
	for (auto &thread : blocks) {
		thread.join();
	}
	done = true;
	join.join();
	Check(wrong == 0, "failing blocks beside a join: " + to_string(wrong.load()) + " wrong answers");
}

//! What an attached database gets: the values in place of the variables, of the same types
static void TestInsertedValues(Connection &con) {
	auto made = con.Query("SELECT 7::BIGINT AS a, 'it''s' AS b, DATE '2026-01-03' AS c, 1.50::DECIMAL(9, 2) AS d, "
	                      "NULL::INT AS e, [1, NULL] AS f, {'x': 1, 'y': 'z'} AS g, 'ab'::BLOB AS h, "
	                      "TIMESTAMPTZ '2026-01-03 10:00:00+01' AS i, INTERVAL 3 DAY AS j, 'nan'::DOUBLE AS k, "
	                      "MAP {'m': 1.5} AS l, uuid() AS m");
	Check(!made->HasError(), "the values to insert" + (made->HasError() ? made->GetError() : ""));
	auto row = made->Fetch();
	vector<PlQueryVariable> variables;
	vector<Value> values;
	for (idx_t i = 0; i < made->ColumnCount(); i++) {
		variables.push_back({made->GetNames()[i], made->GetTypes()[i], Identifier("lab")});
		values.push_back(row->GetValue(i, 0));
	}
	for (idx_t i = 0; i < values.size(); i++) {
		auto name = SQLIdentifier::ToString(MarkVariableName(variables[i].name));
		auto labelled =
		    SQLIdentifier::ToString(MarkVariableName(Identifier("lab"))) + "." + variables[i].name.GetIdentifierName();
		for (auto &text : {"SELECT " + name,
		                   "SELECT " + labelled + " AS other WHERE " + labelled + " IS NOT DISTINCT FROM " + name}) {
			Parser parser(*con.context);
			parser.ParseQuery(text);
			auto marked = MarkVariables(*parser.statements[0], variables, values);
			Check(marked.used.empty() && parser.statements[0]->named_param_map.empty(), text + ": a parameter is left");
			auto result = con.Query(std::move(parser.statements[0]));
			if (result->HasError()) {
				Check(false, text + ": " + result->GetError());
				continue;
			}
			auto chunk = result->Fetch();
			Check(result->GetTypes()[0] == values[i].type() && chunk && chunk->size() == 1 &&
			          Value::NotDistinctFrom(chunk->GetValue(0, 0), values[i]),
			      text + ": another value or type, " + result->GetTypes()[0].ToString());
		}
	}
}

static void TestSource() {
	CheckDuckDBSource(DuckDB::SourceID());
	string error;
	try {
		CheckDuckDBSource("0123456789");
	} catch (std::exception &ex) {
		error = ex.what();
	}
	Check(StringUtil::Contains(error, "DO is switched off"), "another DuckDB: " + error);
}

//! Threads of one query call a function with queries, and some calls fail: the answer is right, or the error is that of
//! the call and not that the transaction was aborted by another thread
static void TestFailingFunctions(DuckDB &db) {
	Connection made(db);
	made.Query("CREATE TABLE calls AS SELECT i, i % 50000 = 49999 AS wrong FROM range(400000) r(i)");
	auto created =
	    made.Query("CREATE FUNCTION fails(i BIGINT, wrong BOOLEAN) RETURNS BIGINT AS $$ DECLARE n BIGINT := i; "
	               "BEGIN IF i % 2000 = 0 OR wrong THEN "
	               "n := SELECT CASE WHEN wrong THEN CAST('stop' AS BIGINT) ELSE i END; END IF; "
	               "RETURN n; END $$");
	Check(!created->HasError(), "a function that fails" + (created->HasError() ? created->GetError() : ""));
	std::atomic<idx_t> wrong {0};
	vector<std::thread> threads;
	for (idx_t t = 0; t < 2; t++) {
		threads.emplace_back([&]() {
			Connection con(db);
			for (idx_t i = 0; i < 5; i++) {
				wrong += FirstValue(con.Query("SELECT count(TRY(fails(c.i, c.wrong))) FROM calls c")) != "399992";
				wrong += FirstValue(con.Query("SELECT sum(fails(c.i, false)) FROM calls c")) != "79999800000";
				auto failed = con.Query("SELECT sum(fails(c.i, c.wrong)) FROM calls c");
				wrong += !failed->HasError() || !StringUtil::Contains(failed->GetError(), "Could not convert");
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	Check(wrong == 0, "failing functions on many threads: " + to_string(wrong.load()) + " wrong answers");
}

//! What a query leaves in the transaction may outlive the connection that ran it
static void TestBuffers(Connection &con) {
	con.BeginTransaction();
	unique_ptr<ColumnDataCollection> kept;
	{
		PlConnection outer(*con.context);
		PlConnection inner(outer.GetContext(), PlConnection::GetPath(outer.GetContext()));
		auto &context = inner.GetContext();
		kept = make_uniq<ColumnDataCollection>(context, vector<LogicalType> {LogicalType::VARCHAR});
		DataChunk chunk;
		chunk.Initialize(context, kept->Types(), 1);
		chunk.data[0].SetValue(0, Value("a text that does not fit into the vector"));
		chunk.SetChildCardinality(1);
		kept->Append(chunk);
	}
	for (auto &chunk : kept->Chunks()) {
		CheckEqual(chunk.GetValue(0, 0).ToString(), "a text that does not fit into the vector", "rows kept");
	}
	kept.reset();
	con.Rollback();
}

//! What a procedure leaves in its frame: the results, and the return code that CALL does not show
static void TestProcedure(DuckDB &db) {
	Connection con(db);
	con.Query("CREATE TABLE changes(i BIGINT)");
	const string body = "BEGIN IF n < 0 THEN RETURN; END IF; d := n * 2; RETURN n + 1; END";
	con.BeginTransaction();
	PlSignature signature {
	    Identifier("p"),
	    {{Identifier("n"), LogicalType::INTEGER}, {Identifier("d"), LogicalType::INTEGER, PlParameterMode::OUT}},
	    {},
	    {},
	    true};
	auto program = CompilePlBlock(*con.context, ParsePlFunctionBody(*con.context, body, signature), body, signature);
	for (int32_t n : {-1, 5}) {
		PlExecutor executor(*con.context, *program, 1);
		executor.frame.data[0].SetValue(0, Value::INTEGER(n));
		executor.Run();
		auto result = executor.frame.GetValue(1, 0).ToString() + " " +
		              executor.frame.GetValue(program->result_slot, 0).ToString();
		CheckEqual(result, n < 0 ? "NULL 0" : "10 6", "the result and the return code");
	}
	con.Rollback();

	// a prepared CALL runs again with other values, and its rows may be read one chunk at a time
	auto created = con.Query("CREATE PROCEDURE change(n BIGINT, OUT total BIGINT) AS $$ BEGIN "
	                         "INSERT INTO changes VALUES (n); total := SELECT sum(i) FROM changes; END $$");
	Check(!created->HasError(), "a procedure" + (created->HasError() ? created->GetError() : ""));
	auto prepared = con.Prepare("CALL change($1)");
	Check(!prepared->HasError(), "a prepared CALL" + (prepared->HasError() ? prepared->GetError() : ""));
	CheckEqual(FirstValue(prepared->Execute(1)), "1", "a prepared CALL");
	CheckEqual(FirstValue(prepared->Execute(5)), "6", "a prepared CALL again");
	CheckEqual(FirstValue(con.Query("CALL change(10)")), "16", "a CALL after them");

	// each connection has its own calls
	std::atomic<idx_t> wrong {0};
	con.Query("CREATE PROCEDURE fib(n INT, OUT f BIGINT) AS $$ DECLARE a BIGINT; b BIGINT; BEGIN "
	          "IF n < 2 THEN f := n; RETURN; END IF; CALL fib(n - 1, a); CALL fib((SELECT n - 2), b); f := a + b; "
	          "END $$");
	vector<std::thread> threads;
	for (idx_t t = 0; t < 4; t++) {
		threads.emplace_back([&]() {
			Connection own(db);
			wrong += FirstValue(own.Query("CALL fib(12)")) != "144";
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	Check(wrong == 0, "procedures on many threads");
}

//! A block hears the cancellation, in a loop and in a query, and the connection lives on
//! The rows of a function leave while it runs: what is left of it goes with the query, at any moment
static void TestAbandonedRows(DuckDB &db) {
	Connection con(db);
	for (string give :
	     {"RETURN NEXT 1;", "RETURN QUERY FROM range(1000000);", "FOR i IN FROM t LOOP RETURN NEXT i; END LOOP;"}) {
		con.Query("CREATE OR REPLACE TABLE t AS FROM range(100000)");
		auto created = con.Query("CREATE OR REPLACE FUNCTION endless() RETURNS TABLE (i BIGINT) AS $$ BEGIN LOOP " +
		                         give + " END LOOP; END $$");
		Check(!created->HasError(), "endless: " + (created->HasError() ? created->GetError() : give));
		for (idx_t chunks : {0, 1, 3}) {
			QueryResultStream<> stream(con.Submit("FROM endless()"));
			for (idx_t i = 0; i < chunks; i++) {
				auto chunk = stream.Fetch();
				Check(chunk && chunk->size() > 0, "a chunk of endless rows");
			}
		}
		// the next statement ends the query before it
		Check(!con.Query("SELECT 1")->HasError(), "a query after an abandoned one");
		Connection other(db);
		QueryResultStream<> stream(other.Submit("FROM endless()"));
		Check(stream.Fetch() != nullptr, "a chunk on another connection");
		// here the connection goes with the query
	}
}

static void TestCancel(Connection &con, const string &block) {
	std::atomic<bool> done {false};
	string error;
	std::thread runner([&]() {
		auto result = con.Query(block);
		error = result->HasError() ? result->GetError() : "no error";
		done = true;
	});
	// an interrupt sent before the query starts is lost, so it is repeated
	for (idx_t i = 0; i < 1000 && !done; i++) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		con.Interrupt();
	}
	if (!done) {
		// the thread cannot be joined
		std::cerr << "FAILED: not cancelled: " << block << "\n";
		std::exit(1);
	}
	runner.join();
	Check(StringUtil::Contains(error, "INTERRUPT"), "a cancelled block: " + error);
	Check(!con.Query("DO 'BEGIN END'")->HasError(), "a block after a cancelled one");
}

//! Transactions of many connections at once, half of them fail after a write: what they had written is gone
static void TestManyTransactions(DuckDB &db) {
	constexpr idx_t THREADS = 4;
	constexpr idx_t RUNS = 100;
	Connection setup(db);
	setup.Query("CREATE TABLE done (thread INT, run INT, state VARCHAR)");
	std::atomic<idx_t> wrong {0};
	vector<std::thread> threads;
	for (idx_t t = 0; t < THREADS; t++) {
		threads.emplace_back([&, t]() {
			Connection con(db);
			for (idx_t i = 0; i < RUNS; i++) {
				auto result = con.Query(StringUtil::Format(
				    "DO $$ DECLARE t TRANSACTION; rows TABLE (thread INT, run INT); n INT := %d; BEGIN "
				    "rows := SELECT %d, i FROM range(3000) r(i); BEGIN t USING rows; "
				    "AT t USING n INSERT INTO done SELECT thread, n, 'whole' FROM rows WHERE run < 10; "
				    "AT t USING n INSERT INTO done SELECT thread, n, CASE WHEN run = 2999 AND n %% 2 = 1 "
				    "THEN error('stop') ELSE 'whole' END FROM rows WHERE run >= 10; COMMIT t; "
				    "EXCEPTION WHEN OTHERS THEN ROLLBACK t; INSERT INTO done VALUES (0, 0, sqlerrm); END $$",
				    NumericCast<int32_t>(i), NumericCast<int32_t>(t)));
				wrong += result->HasError();
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	Check(wrong == 0, "blocks with transactions: " + to_string(wrong.load()) + " failed");
	CheckEqual(FirstValue(setup.Query("SELECT string_agg(state || ' ' || n, ', ' ORDER BY state) FROM "
	                                  "(SELECT state, count(*) AS n FROM done GROUP BY state)")),
	           "stop 200, whole 600000", "the rows of transactions");
}

//! Many connections that change one row: with RETRY each of them gets through in the end
static void TestRetry(DuckDB &db) {
	constexpr idx_t THREADS = 4;
	constexpr idx_t RUNS = 100;
	Connection setup(db);
	setup.Query("CREATE TABLE account (i BIGINT)");
	setup.Query("INSERT INTO account VALUES (0)");
	std::atomic<idx_t> wrong {0};
	vector<std::thread> threads;
	for (idx_t t = 0; t < THREADS; t++) {
		threads.emplace_back([&]() {
			Connection con(db);
			for (idx_t i = 0; i < RUNS; i++) {
				wrong += con.Query("DO $$ DECLARE t TRANSACTION; BEGIN TRANSACTION t RETRY 1000 DO "
				                   "UPDATE account SET i = i + 1; END TRANSACTION; END $$")
				             ->HasError();
			}
		});
	}
	for (auto &thread : threads) {
		thread.join();
	}
	Check(wrong == 0, "transactions with RETRY: " + to_string(wrong.load()) + " failed");
	CheckEqual(FirstValue(setup.Query("SELECT i FROM account")), "400", "one row changed by all of them");
}

//! A cancelled transaction leaves nothing and holds nothing
static void TestCancelledTransactions(Connection &con) {
	con.Query("CREATE TABLE held (i BIGINT PRIMARY KEY)");
	TestCancel(con, "DO $$ DECLARE t TRANSACTION; BEGIN BEGIN t; AT t DO INSERT INTO held VALUES (1); LOOP END LOOP; "
	                "END AT; EXCEPTION WHEN OTHERS THEN ROLLBACK t; END $$");
	TestCancel(con, "DO $$ DECLARE t TRANSACTION; BEGIN BEGIN t; AT t DO INSERT INTO held VALUES (1); "
	                "SELECT sum(sin(i)) FROM range(100000000000) r(i); END AT; COMMIT t; END $$");
	TestCancel(con, "DO $$ DECLARE t TRANSACTION; BEGIN LOOP BEGIN t; AT t DO INSERT INTO held VALUES (1); "
	                "DELETE FROM held; END AT; COMMIT t; END LOOP; END $$");
	// between the tries
	TestCancel(con, "DO $$ DECLARE t TRANSACTION; BEGIN TRANSACTION t RETRY 1000000 DO INSERT INTO held VALUES (1); "
	                "RAISE EXCEPTION 'again' USING ERRCODE = '40001'; EXCEPTION WHEN OTHERS THEN END TRANSACTION; "
	                "END $$");
	auto result = con.Query("INSERT INTO held VALUES (1)");
	Check(!result->HasError(), "a key after cancelled transactions");
}

void TestExecutor() {
	DuckDB db(nullptr);
	db.LoadStaticExtension<CoreFunctionsExtension>();
	db.LoadStaticExtension<PlducksqlExtension>();
	Connection con(db);
	TestManyRows(con);
	TestErrorOfOneRow(con);
	TestQueryOfManyRows(con);
	TestQueryCount(con, "SELECT max(i) FROM range(200) r(i) WHERE i <= n", 1);
	TestQueryCount(con, "(SELECT max(i) FROM range(200) r(i) WHERE i <= n)", 1);
	TestQueryCount(con, "SELECT 1", 1);
	TestQueryCount(con, "SELECT error('no') WHERE n < 0", 1);
	TestQueryCount(con, "SELECT random()", 100);
	TestQueryCount(con, "SELECT list_transform([n], lambda x: x + random())", 100);
	TestQueryCount(con, "SELECT max(i) FROM (FROM range(9) r(i) USING SAMPLE 3 ROWS)", 100);
	// tried once, then row by row
	TestQueryCount(con, "SELECT string_agg(i, ',') FROM (FROM range(9) r(i) LIMIT n)", 101);
	con.Query("SET plducksql_batch_rows = 101");
	TestQueryCount(con, "SELECT 1", 100);
	con.Query("SET plducksql_batch_rows = 0");
	TestQueryCount(con, "SELECT 1", 100);
	con.Query("RESET plducksql_batch_rows");
	TestLoopOfManyRows(con);
	TestSqlStates(db);
	TestCounterBesideWrites(con);
	TestReplacedQueries(con);
	TestReplacedTexts(con);
	TestAddedColumns(con);
	TestInsertedValues(con);
	TestSource();
	TestCancel(con, "DO $$ DECLARE i BIGINT := 0; BEGIN LOOP i := i + 1; END LOOP; END $$");
	TestCancel(con, "DO $$ BEGIN SELECT sum(sin(i)) FROM range(100000000000) r(i); END $$");
	TestCancel(con, "DO $$ DECLARE n INT; BEGIN LOOP n := SELECT 1; END LOOP; END $$");
	// no handler takes a cancellation
	TestCancel(con, "DO $$ DECLARE i BIGINT := 0; BEGIN LOOP BEGIN i := i + 1; RAISE EXCEPTION 'x'; "
	                "EXCEPTION WHEN OTHERS THEN END; END LOOP; END $$");
	TestCancel(con, "DO $$ BEGIN LOOP BEGIN SELECT sum(sin(i)) FROM range(100000000000) r(i); "
	                "EXCEPTION WHEN OTHERS THEN END; END LOOP; END $$");
	con.Query("CREATE FUNCTION forever(n BIGINT) RETURNS BIGINT AS $$ BEGIN LOOP n := n + 1; END LOOP; END $$");
	con.Query("CREATE FUNCTION long(n BIGINT) RETURNS DOUBLE AS "
	          "$$ BEGIN RETURN (SELECT sum(sin(i + n)) FROM range(100000000000) r(i)); END $$");
	TestCancel(con, "SELECT sum(forever(i)) FROM range(5000) r(i)");
	TestCancel(con, "SELECT long(i) FROM range(3) r(i)");
	// computed by the planner
	TestCancel(con, "SELECT forever(1)");
	TestCancelledTransactions(con);
	TestManyTransactions(db);
	TestRetry(db);
	TestFailingBlocks(db);
	TestFailingFunctions(db);
	TestProcedure(db);
	TestBuffers(con);
	TestAbandonedRows(db);
	// no loop and not deep, but it would never end
	con.Query("CREATE PROCEDURE tree(n INT) AS $$ BEGIN IF n > 0 THEN CALL tree(n - 1); CALL tree(n - 1); END IF; "
	          "END $$");
	TestCancel(con, "CALL tree(60)");
	con.Query("CREATE FUNCTION rows_forever() RETURNS TABLE (i INT) AS $$ BEGIN LOOP RETURN NEXT 1; END LOOP; END $$");
	con.Query(
	    "CREATE FUNCTION no_rows(n INT) RETURNS TABLE (i INT) AS $$ BEGIN LOOP n := n + 1; n := 0; END LOOP; END $$");
	TestCancel(con, "SELECT count(*) FROM rows_forever()");
	TestCancel(con, "FROM no_rows(1)");
	TestCancel(con, "SELECT count(*) FROM range(100) r(x), no_rows(x::INT)");
}
