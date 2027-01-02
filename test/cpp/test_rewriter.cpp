// Another extension that rewrites the plan of a DO and puts in steps of its own (test/rewriter), and the limits of
// cores. scripts/ci/test_with_rewriter.sh loads the same one as a file
#include "plducksql_extension.hpp"
#include "test.hpp"

#include "core_functions_extension.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"

#include <atomic>
#include <chrono>
#include <thread>

using namespace duckdb; // NOLINT: a test

//! test/rewriter
extern "C" void plducksql_test_rewriter_duckdb_cpp_init(ExtensionLoader &loader);

struct RewriterExtension : public Extension {
	void Load(ExtensionLoader &loader) override {
		plducksql_test_rewriter_duckdb_cpp_init(loader);
	}
	std::string Name() override {
		return "plducksql_test_rewriter";
	}
};

static string ErrorOf(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	return result->HasError() ? result->GetError() : "";
}

static string ValueOf(Connection &con, const string &sql) {
	auto result = con.Query(sql);
	if (result->HasError()) {
		return result->GetError();
	}
	auto chunk = result->Fetch();
	return chunk && chunk->size() > 0 ? chunk->GetValue(0, 0).ToString() : "nothing";
}

//! The plan that EXPLAIN shows, in lower case
static string PlanOf(Connection &con, const string &block) {
	auto chunk = con.Query("EXPLAIN " + block)->Fetch();
	return chunk ? StringUtil::Lower(chunk->GetValue(1, 0).ToString()) : "nothing";
}

static void Do(Connection &con, const string &sql) {
	CheckEqual(ErrorOf(con, sql), "", sql);
}

//! Runs the block with each way of the rewriter: the same rows in res, and the same error
static void CheckSame(Connection &con, const string &block, const string &rows, const string &error = "") {
	for (string what : {"", "together", "all"}) {
		for (string steps : {"1", "2", "8"}) {
			Do(con, "SET rewriter = '" + what + "'");
			Do(con, "SET plducksql_parallel_steps = " + steps);
			auto name = "'" + what + "' with " + steps + " steps: " + block;
			con.Query("DELETE FROM res");
			auto found = ErrorOf(con, block);
			Check(error.empty() ? found.empty() : StringUtil::Contains(found, error), name + "\n  error: " + found);
			CheckEqual(ValueOf(con, "SELECT string_agg(v, ' ' ORDER BY rowid) FROM res"), rows, name);
		}
	}
	Do(con, "RESET rewriter");
	Do(con, "RESET plducksql_parallel_steps");
}

static void TestTogether(Connection &con) {
	// two reads, one that needs the first, and a write between reads
	CheckSame(con,
	          "DO $$ DECLARE a BIGINT; b BIGINT; c BIGINT; d BIGINT; BEGIN a := SELECT sum(i) FROM big; "
	          "b := SELECT count(*) FROM big WHERE i % 3 = 0; c := SELECT count(*) + a FROM big; "
	          "INSERT INTO res VALUES (a), (b), (c); d := SELECT count(*) FROM res; "
	          "INSERT INTO res VALUES (d); END $$",
	          "4999950000 33334 5000050000 3");
	// what each leaves in FOUND and ROW_COUNT
	CheckSame(con,
	          "DO $$ DECLARE a BIGINT; b BIGINT; n BIGINT; BEGIN a := SELECT i FROM big WHERE i = 5; "
	          "b := SELECT i FROM big WHERE i < 0; n := ROW_COUNT; INSERT INTO res VALUES (n), (a), (b); END $$",
	          "0 5");
	CheckSame(con,
	          "DO $$ DECLARE a BIGINT; b BIGINT; BEGIN a := SELECT i FROM big WHERE i = 5; b := (SELECT count(*) "
	          "FROM big) + ROW_COUNT; INSERT INTO res VALUES (a), (b); END $$",
	          "5 100001");
	// records, several targets, table variables
	CheckSame(con,
	          "DO $$ DECLARE r RECORD; a BIGINT; b BIGINT; t TABLE (v BIGINT); u TABLE (v BIGINT); BEGIN "
	          "r := SELECT min(i) AS low, max(i) AS high FROM big; (a, b) := SELECT 1, count(*) FROM big; "
	          "t := SELECT i FROM big WHERE i < 4; u := SELECT v * 10 FROM t; "
	          "INSERT INTO res VALUES (r.low + r.high), (a + b); INSERT INTO res SELECT sum(v) FROM u; END $$",
	          "99999 100001 60");
	// a record that gets its row, and then another one, from the query before
	CheckSame(con,
	          "DO $$ DECLARE r RECORD; a BIGINT; BEGIN r := SELECT 5 AS x; a := SELECT r.x + v FROM small WHERE v = 1; "
	          "INSERT INTO res VALUES (a); r := SELECT 7 AS x, 8 AS y; a := SELECT r.x + r.y; "
	          "INSERT INTO res VALUES (a); END $$",
	          "6 15");
	// a function that is not deterministic, and one that writes
	Do(con, "CREATE OR REPLACE SEQUENCE numbers");
	CheckSame(con,
	          "DO $$ DECLARE a BIGINT; b BIGINT; c BIGINT; BEGIN a := SELECT nextval('numbers'); "
	          "b := SELECT nextval('numbers'); c := SELECT currval('numbers'); "
	          "INSERT INTO res VALUES (b - a), (c - b); END $$",
	          "1 0");
	// a macro that begins to write while the block runs
	CheckSame(con,
	          "DO $$ DECLARE a BIGINT; b BIGINT; BEGIN CREATE OR REPLACE MACRO step() AS 1; "
	          "FOR k IN FROM range(2) LOOP a := SELECT step(); b := SELECT step(); INSERT INTO res VALUES (b - a); "
	          "CREATE OR REPLACE MACRO step() AS nextval('numbers'); END LOOP; END $$",
	          "0 1");
	// one that the language has made
	Do(con, "CREATE OR REPLACE FUNCTION many(low INT) RETURNS BIGINT AS $$ BEGIN "
	        "RETURN (SELECT count(*) FROM big WHERE i >= low); END $$");
	CheckSame(con,
	          "DO $$ DECLARE a BIGINT; b BIGINT; BEGIN a := SELECT many(10); b := SELECT sum(many(k::INT)) "
	          "FROM range(3) r(k); INSERT INTO res VALUES (a), (b); END $$",
	          "99990 299997");
	// in a loop, with streaming rows around
	CheckSame(con,
	          "DO $$ DECLARE a BIGINT; b BIGINT; s BIGINT := 0; BEGIN FOR k IN SELECT i FROM big LIMIT 5000 LOOP "
	          "EXIT WHEN k > 20; a := SELECT count(*) FROM small WHERE v < k; b := SELECT max(v) FROM small; "
	          "s := s + a * b; END LOOP; INSERT INTO res VALUES (s); END $$",
	          "1395");
}

static void TestErrors(Connection &con) {
	// the first in the text, however long it takes
	const string slow = "a := SELECT CASE WHEN max(i) > 0 THEN error('slow') ELSE 0 END FROM big; ";
	const string fast = "b := SELECT error('fast')::INT; ";
	const string good = "c := SELECT sum(i) FROM big; ";
	const string begin = "DO $$ DECLARE a BIGINT := 7; b BIGINT := 8; c BIGINT := 9; BEGIN ";
	CheckSame(con, begin + slow + fast + good + "END $$", "NULL", "slow");
	CheckSame(con, begin + good + fast + slow + "END $$", "NULL", "fast");
	// with its place
	CheckSame(con, begin + "\n" + good + "\n" + fast + "END $$", "NULL", "LINE 3");
	// a record gets its type while others run, and the next one fails
	CheckSame(
	    con,
	    "DO $$ DECLARE r RECORD; b INT; c BIGINT; BEGIN r := SELECT 5 AS x; "
	    "b := SELECT CASE WHEN max(x.i + y.v + z.v) > 0 THEN error('slow') ELSE 0 END FROM big x, small y, small z; " +
	        good + "END $$",
	    "NULL", "slow");
	// what was set before the error stays, and the transaction goes on
	for (auto &steps : {good + slow + fast, good + fast + slow}) {
		CheckSame(con,
		          begin + "BEGIN " + steps + "EXCEPTION WHEN OTHERS THEN INSERT INTO res VALUES (c), (a), (b); END; " +
		              "INSERT INTO res SELECT count(*) FROM big; END $$",
		          "4999950000 7 8 100000");
	}
	// a query that starts when another one has failed already. It depends on the moment: so many times
	CheckSame(con,
	          begin + "b := 0; FOR k IN FROM range(300) LOOP BEGIN c := SELECT count(*) FROM small; " +
	              "a := SELECT error('fast')::INT; c := SELECT max(v) FROM small; EXCEPTION WHEN OTHERS THEN " +
	              "IF SQLERRM = 'fast' THEN b := b + c; END IF; END; END LOOP; INSERT INTO res VALUES (b); END $$",
	          "3000");
	// one that fails before anybody reads it: the handler gets its own message
	CheckSame(con,
	          begin + "b := 0; FOR k IN FROM range(300) LOOP BEGIN a := SELECT error('fast')::INT; "
	                  "EXCEPTION WHEN OTHERS THEN IF SQLERRM = 'fast' THEN b := b + 1; END IF; END; END LOOP; "
	                  "INSERT INTO res VALUES (b); END $$",
	          "300");
	// more than one row, which the step finds and not DuckDB
	CheckSame(con, begin + "a := SELECT i FROM big; " + good + "END $$", "NULL", "more than one row");
	CheckSame(con,
	          begin + "BEGIN a := SELECT i FROM big; " + good +
	              "EXCEPTION WHEN OTHERS THEN INSERT INTO res VALUES (a), (c); END; END $$",
	          "7 9");
	CheckSame(con, begin + good + "a := SELECT nobody FROM big; END $$", "NULL", "nobody");

	Do(con, "SET rewriter = 'wrong'");
	auto error = ErrorOf(con, begin + "\na := 1; END $$");
	Check(StringUtil::Contains(error, "\"nobody\", which is no variable here") && StringUtil::Contains(error, "LINE 2"),
	      "an error of the step itself: " + error);
	Do(con, "RESET rewriter");
}

static void TestTransaction(Connection &con) {
	Do(con, "ATTACH ':memory:' AS other");
	Do(con, "CREATE TABLE other.far AS SELECT range AS i FROM range(1000)");
	for (idx_t i = 0; i < 10; i++) {
		Do(con, "BEGIN");
		Do(con, "CREATE TEMP TABLE mine AS SELECT range AS x FROM range(100)");
		Do(con, "INSERT INTO small VALUES (5000)");
		CheckSame(con,
		          "DO $$ DECLARE a BIGINT; b BIGINT; c BIGINT; BEGIN a := SELECT sum(x) FROM mine; "
		          "b := SELECT max(v) FROM small; c := SELECT sum(i) FROM other.far; "
		          "INSERT INTO res VALUES (a), (b), (c); END $$",
		          "4950 5000 499500");
		Do(con, "ROLLBACK");
	}
	CheckEqual(ValueOf(con, "SELECT max(v) FROM small"), "9", "nothing is left of the transaction");

	// cancelled while both run
	Do(con, "SET rewriter = 'together'");
	Do(con, "SET plducksql_parallel_steps = 2");
	std::thread canceller([&]() {
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		con.Interrupt();
	});
	auto error = ErrorOf(con, "DO $$ DECLARE a BIGINT; b BIGINT; BEGIN BEGIN "
	                          "a := SELECT count(*) FROM big x, big y WHERE x.i + y.i = 7; "
	                          "b := SELECT count(*) FROM big x, big y WHERE x.i + y.i = 8; "
	                          "EXCEPTION WHEN OTHERS THEN a := 1; END; END $$");
	canceller.join();
	Check(StringUtil::Contains(error, "Interrupt"), "cancelled: " + error);
	Do(con, "RESET rewriter");
	Do(con, "RESET plducksql_parallel_steps");
	CheckEqual(ValueOf(con, "SELECT count(*) FROM small"), "10", "the connection goes on");
}

static void TestOthers(Connection &con) {
	// a loop that became one query
	const string loop = "DO $$ DECLARE k INT := 5; BEGIN FOR r IN SELECT v FROM small LOOP "
	                    "INSERT INTO res VALUES (r * 2 + k); END LOOP; END $$";
	for (string what : {"", "fold"}) {
		Do(con, "SET rewriter = '" + what + "'");
		Do(con, "DELETE FROM res");
		Do(con, loop);
		CheckEqual(ValueOf(con, "SELECT string_agg(v, ' ' ORDER BY v::INT) FROM res"), "5 7 9 11 13 15 17 19 21 23",
		           "'" + what + "' " + loop);
	}
	auto plan = PlanOf(con, loop);
	Check(!StringUtil::Contains(plan, "pl loop"), "the plan has no loop: " + plan);

	// a step that runs its leaf and sets a variable
	Do(con, "SET rewriter = 'double'");
	Do(con, "DELETE FROM res");
	Do(con, "DO $$ DECLARE a INT; BEGIN a := 21; INSERT INTO res VALUES (a); a := SELECT max(v) FROM small; "
	        "INSERT INTO res VALUES (a); END $$");
	CheckEqual(ValueOf(con, "SELECT string_agg(v, ' ' ORDER BY rowid) FROM res"), "42 18", "a step that doubles");
	plan = PlanOf(con, "DO $$ DECLARE a INT; BEGIN a := 21; END $$");
	Check(StringUtil::Contains(plan, "rewriter step"), "the plan shows the step: " + plan);
	auto error = ErrorOf(con, "DO $$ DECLARE a TINYINT; BEGIN a := 100; END $$");
	Check(StringUtil::Contains(error, "out of range"), "a value that does not fit: " + error);

	// what the nodes say
	Do(con, "CREATE OR REPLACE VIEW seen AS SELECT v FROM small");
	Do(con, "CREATE OR REPLACE MACRO next() AS nextval('numbers')");
	Do(con, "CREATE OR REPLACE TABLE numbered (n BIGINT DEFAULT nextval('numbers'), v INT)");
	Do(con, "CREATE TABLE parent (v INT PRIMARY KEY)");
	Do(con, "CREATE TABLE child (v INT REFERENCES parent (v))");
	Do(con, "CREATE OR REPLACE PROCEDURE nothing() AS $$ BEGIN RETURN; END $$");
	Do(con, "SET rewriter = 'tell'");
	auto told = ErrorOf(
	    con, "DO $$ <<b>> DECLARE a INT := 1; r RECORD; t TABLE (v INT); BEGIN "
	         "a := b.a + 1; "
	         "r := SELECT v, a FROM small; "
	         "t := SELECT v FROM seen; "
	         "INSERT INTO res SELECT v FROM t WHERE v > a; "
	         "FOR k IN SELECT v FROM main.small LOOP EXIT WHEN k > a; INSERT INTO res VALUES (k); END LOOP; "
	         "IF FOUND THEN RETURN; END IF; "
	         "BEGIN DECLARE x INT := a; BEGIN x := x + 1; END; EXCEPTION WHEN OTHERS THEN a := length(SQLERRM); END; "
	         "a := (SELECT next()); "
	         "INSERT INTO numbered (v) VALUES (1); "
	         "INSERT INTO child VALUES (1); "
	         "CREATE TABLE made (v INT); "
	         "CALL nothing(); "
	         "EXECUTE 'SELECT 1'; "
	         "RAISE EXCEPTION '%', r.v; "
	         "END $$");
	const string state = "found:BOOLEAN row_count:BIGINT";
	auto expected = StringUtil::Join(
	    vector<string> {
	        "PL_ASSIGN reads[] sets[a:INTEGER] tables[] changes[]",
	        "PL_ASSIGN reads[] sets[r:UNKNOWN] tables[] changes[]",
	        "PL_TABLE reads[] sets[t:STRUCT(v INTEGER)] tables[] changes[]",
	        "PL_ASSIGN reads[a:INTEGER] sets[a:INTEGER] tables[] changes[]",
	        "PL_ASSIGN reads[a:INTEGER] sets[found:BOOLEAN r:UNKNOWN row_count:BIGINT] tables[small] changes[]",
	        "PL_ASSIGN reads[] sets[" + state + " t:STRUCT(v INTEGER)] tables[small seen] changes[]",
	        "PL_RUN reads[a:INTEGER t:STRUCT(v INTEGER)] sets[" + state + "] tables[] changes[res]",
	        "PL_LOOP reads[a:INTEGER] sets[" + state + "] tables[main.small] changes[res]",
	        "PL_IF reads[FOUND:BOOLEAN] sets[] tables[] changes[] leaves",
	        "PL_BLOCK reads[a:INTEGER] sets[a:INTEGER] tables[] changes[]",
	        "PL_ASSIGN reads[] sets[a:INTEGER " + state + "] tables[] changes[] unknown",
	        "PL_RUN reads[] sets[" + state + "] tables[] changes[numbered] unknown",
	        "PL_RUN reads[] sets[" + state + "] tables[] changes[child] unknown",
	        "PL_RUN reads[] sets[" + state + "] tables[] changes[] unknown",
	        "PL_CALL reads[] sets[] tables[] changes[] unknown",
	        "PL_EXECUTE reads[] sets[] tables[] changes[] unknown",
	        "PL_RAISE reads[r:UNKNOWN] sets[] tables[] changes[] leaves",
	    },
	    "\n");
	auto begin = told.find("PL_ASSIGN");
	CheckEqual(begin == string::npos ? told : told.substr(begin, expected.size()), expected, "what the nodes say");
	Do(con, "RESET rewriter");
}

//! Procedures, functions and the text of an EXECUTE. Each has names of its own: a body is compiled once for a plan
static void TestRoutines(Connection &con) {
	Do(con, "CREATE TABLE args AS SELECT range::INT AS x FROM range(5000)");
	Do(con, "CREATE FUNCTION plus(x INT) RETURNS BIGINT VOLATILE AS $$ DECLARE y BIGINT := 0; BEGIN "
	        "IF x % 3 = 0 THEN y := x + 1; ELSE y := x; END IF; RETURN y; END $$");
	Do(con, "CREATE FUNCTION guarded(x INT) RETURNS BIGINT VOLATILE AS $$ DECLARE y BIGINT := 0; BEGIN "
	        "BEGIN y := CASE WHEN x % 5 = 0 THEN error('five')::INT ELSE x END; "
	        "EXCEPTION WHEN OTHERS THEN RETURN CASE WHEN SQLERRM = 'five' THEN -1 END; END; RETURN y; END $$");
	Do(con, "CREATE FUNCTION pairs(x INT) RETURNS TABLE (v BIGINT) VOLATILE AS $$ DECLARE y BIGINT := 0; BEGIN "
	        "y := x; RETURN NEXT y; y := x + 1; RETURN NEXT y; END $$");
	const string plus = "SELECT sum(plus(x)) FROM args";
	const string guarded = "SELECT sum(guarded(x)) FROM args";
	const string pairs = "SELECT sum(v) FROM args, pairs(x)";
	// 1667 of 5000 get one more; 1000 raise the error
	CheckEqual(ValueOf(con, plus), "12499167", plus);
	CheckEqual(ValueOf(con, guarded), "9999000", guarded);
	CheckEqual(ValueOf(con, pairs), "25000000", pairs);
	for (string what : {"double", "batch"}) {
		Do(con, "SET rewriter = '" + what + "'");
		CheckEqual(ValueOf(con, plus), "24998334", what + " " + plus);
		CheckEqual(ValueOf(con, guarded), "19999000", what + " " + guarded);
		CheckEqual(ValueOf(con, pairs), "50000000", what + " " + pairs);
		CheckEqual(ValueOf(con, "SELECT sum(v) FROM pairs(4)"), "18", what + " a single call with rows");
		// nothing was written in a handler's way, and the connection goes on
		CheckEqual(ErrorOf(con, "SELECT 1"), "", what);
	}
	// the rows that are at the step: those of one branch. One by one where a handler is
	Do(con, "SET rewriter = 'rows'");
	Do(con, "SET threads = 1");
	CheckEqual(ValueOf(con, "SELECT list(plus(x) ORDER BY x) FROM args WHERE x < 6"), "[2, 4, 4, 2, 4, 4]",
	           "rows of a step");
	CheckEqual(ValueOf(con, "SELECT list(guarded(x) ORDER BY x) FROM args WHERE x < 6"), "[-1, 1, 1, 1, 1, -1]",
	           "rows of a step with a handler");
	// as TestRewriter has set it: RESET gives as many as there are cores
	Do(con, "SET threads = 8");
	// an error of the step itself, in a function
	Do(con, "SET rewriter = 'wrong'");
	auto error = ErrorOf(con, plus);
	Check(StringUtil::Contains(error, "\"nobody\", which is no variable here"), "a wrong step in a function: " + error);

	// a procedure, called by a client and by a block, and a loop that became a query
	Do(con, "CREATE PROCEDURE fill(low INT, OUT last BIGINT) AS $$ BEGIN last := low; "
	        "FOR r IN SELECT v FROM small LOOP INSERT INTO res VALUES (r + low); END LOOP; last := last + 1; END $$");
	for (string what : {"", "fold", "all", "double"}) {
		Do(con, "SET rewriter = '" + what + "'");
		auto last = what == "double" ? "22" : "6";
		Do(con, "DELETE FROM res");
		CheckEqual(ValueOf(con, "CALL fill(5)"), last, "'" + what + "' CALL");
		Do(con, "DO $$ DECLARE n BIGINT; BEGIN CALL fill(5, n); INSERT INTO res VALUES (n); END $$");
		CheckEqual(ValueOf(con, "SELECT sum(v::INT) FROM res"), what == "double" ? "212" : "196",
		           "'" + what + "' rows");
		// the text of an EXECUTE
		Do(con, "DELETE FROM res");
		Do(con, "DO $$ BEGIN EXECUTE 'DECLARE a INT; BEGIN a := 4; INSERT INTO res VALUES (a); END'; END $$");
		CheckEqual(ValueOf(con, "SELECT v FROM res"), what == "double" ? "8" : "4", "'" + what + "' EXECUTE");
	}

	// what the nodes say: the parameters are variables of the types that the call gave
	Do(con, "SET rewriter = ''");
	Do(con, "CREATE FUNCTION any_plus(x ANY) RETURNS BIGINT VOLATILE AS $$ DECLARE y BIGINT; BEGIN y := x + 1; "
	        "RETURN y; END $$");
	Do(con, "SET rewriter = 'tell'");
	error = ErrorOf(con, "SELECT any_plus(x::SMALLINT) FROM args");
	Check(StringUtil::Contains(error, "PL_ASSIGN reads[x:SMALLINT] sets[y:BIGINT] tables[] changes[]"),
	      "a parameter: " + error);
	// a body is only checked when it is created
	Do(con, "CREATE FUNCTION told() RETURNS INT VOLATILE AS $$ BEGIN RETURN 1; END $$");
	Check(!ErrorOf(con, "SELECT told()").empty(), "the rewriter sees a function");
	// out of sight
	for (string off :
	     {"SET plducksql_optimizer = false", "SET disabled_optimizers = 'extension'", "PRAGMA disable_optimizer"}) {
		Do(con, off);
		CheckEqual(ValueOf(con, "SELECT told()"), "1", off);
		Do(con, "RESET plducksql_optimizer");
		Do(con, "RESET disabled_optimizers");
		Do(con, "PRAGMA enable_optimizer");
	}
	Do(con, "RESET rewriter");
}

//! How many threads are in the function at the same time, and the most that were
static atomic<int64_t> inside {0};
static atomic<int64_t> most {0};

static void Enter() {
	auto now = ++inside;
	auto before = most.load();
	while (before < now && !most.compare_exchange_weak(before, now)) {
	}
}

//! busy(i): i. Stays for a moment, so that others can come
static void Busy(DataChunk &args, ExpressionState &, Vector &result) {
	Enter();
	std::this_thread::sleep_for(std::chrono::microseconds(200));
	--inside;
	result.Reference(args.data[0]);
}

//! meet(i): how many were there after all have come, or after some time
static void Meet(DataChunk &args, ExpressionState &, Vector &result) {
	Enter();
	for (idx_t i = 0; i < 1000 && most < 2; i++) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	--inside;
	result.Reference(Value::BIGINT(most), count_t(args.size()));
}

//! beside(i): the most that were there while it was
static void Beside(DataChunk &args, ExpressionState &, Vector &result) {
	Enter();
	int64_t seen = 1;
	for (idx_t i = 0; i < 1000 && seen < 2; i++) {
		seen = inside;
		std::this_thread::sleep_for(std::chrono::microseconds(50));
	}
	--inside;
	result.Reference(Value::BIGINT(seen), count_t(args.size()));
}

static void TestSteps(Connection &con) {
	const string block = "DO $$ DECLARE a BIGINT; b BIGINT; BEGIN a := SELECT max(meet(v)) FROM small; "
	                     "b := SELECT max(meet(v)) FROM small; INSERT INTO res VALUES (greatest(a, b)); END $$";
	for (string steps : {"1", "2"}) {
		Do(con, "SET plducksql_parallel_steps = " + steps);
		Do(con, "SET rewriter = 'together'");
		Do(con, "DELETE FROM res");
		most = 0;
		Do(con, block);
		CheckEqual(ValueOf(con, "SELECT max(v) FROM res"), steps, "queries at the same time");
	}
	Do(con, "RESET rewriter");
	Do(con, "RESET plducksql_parallel_steps");
}

static void TestThreads(Connection &con, Connection &other) {
	auto run = [](Connection &where, const string &query) {
		most = 0;
		Do(where, "DO $$ DECLARE a BIGINT; BEGIN a := " + query + "; INSERT INTO res VALUES (a); END $$");
		return most.load();
	};
	// above a scan, an aggregate, a window function, DISTINCT, a join and a CTE
	for (string query :
	     {"SELECT sum(busy(i)) FROM wide",
	      "SELECT sum(busy(g)) FROM (SELECT i % 300000 AS g, count(*) AS c FROM wide GROUP BY g)",
	      "SELECT sum(busy(n)) FROM (SELECT row_number() OVER (PARTITION BY i % 100 ORDER BY hash(i)) AS n FROM wide)",
	      "SELECT sum(busy(i)) FROM (SELECT DISTINCT i // 2 AS i FROM wide)",
	      "SELECT sum(busy(x.i + y.i)) FROM wide x JOIN wide y ON x.i = y.i",
	      "WITH c AS MATERIALIZED (SELECT i FROM wide) SELECT sum(busy(i)) FROM c"}) {
		Do(con, "DELETE FROM res");
		auto free = run(con, query);
		Check(free > 2, "without a limit " + to_string(free) + ": " + query);
		for (int64_t limit : {1, 2}) {
			Do(con, "SET SESSION plducksql_threads = " + to_string(limit));
			auto seen = run(con, query);
			Check(seen <= limit, "a limit of " + to_string(limit) + ", seen " + to_string(seen) + ": " + query);
		}
		free = run(other, query);
		Check(free > 2, "another connection " + to_string(free) + ": " + query);
		Do(con, "RESET plducksql_threads");
		CheckEqual(ValueOf(con, "SELECT count(DISTINCT v) || ' ' || count(v) FROM res"), "1 4", "the same: " + query);
	}
	// each query of a function, and for all connections
	Do(con, "CREATE FUNCTION busy_sum(k INT) RETURNS BIGINT AS $$ BEGIN "
	        "RETURN (SELECT sum(busy(i)) FROM wide WHERE i % 2 = k); END $$");
	Do(con, "SET GLOBAL plducksql_threads = 2");
	Check(run(other, "SELECT busy_sum(1)") <= 2, "a function, with the limit of all connections");
	Do(con, "RESET GLOBAL plducksql_threads");
	// two steps with two threads each
	Do(con, "SET rewriter = 'together'");
	Do(con, "SET plducksql_parallel_steps = 2");
	Do(con, "SET plducksql_threads = 2");
	most = 0;
	Do(con, "DO $$ DECLARE a BIGINT; b BIGINT; BEGIN a := SELECT sum(busy(i)) FROM wide; "
	        "b := SELECT sum(busy(i)) FROM wide WHERE i > 5; END $$");
	Check(most > 2 && most <= 4, "two steps with two threads each: " + to_string(most));
	for (string setting : {"rewriter", "plducksql_parallel_steps", "plducksql_threads"}) {
		Do(con, "RESET " + setting);
	}
}

static void TestNoParallel(Connection &con, Connection &other) {
	Do(con, "CREATE TABLE less AS FROM wide WHERE i < 400000");
	auto run = [](Connection &where, const string &query) {
		most = 0;
		ValueOf(where, query);
		return most.load();
	};
	const vector<string> queries {
	    "SELECT sum(one(i)) FROM less",
	    "SELECT count(*) FROM less WHERE one(i) % 2 = 0",
	    "SELECT sum(one(x.i + y.i)) FROM less x JOIN less y ON x.i = y.i",
	    "SELECT sum(one(g)) FROM (SELECT i % 200000 AS g FROM less GROUP BY g)",
	    "SELECT sum(one(n)) FROM (SELECT row_number() OVER (PARTITION BY i % 100 ORDER BY hash(i)) AS n FROM less)",
	    "WITH c AS MATERIALIZED (SELECT i FROM less) SELECT sum(one(i)) FROM c",
	    "SELECT sum(a) FROM (SELECT one(i) AS a FROM less UNION ALL SELECT one(i + 1) FROM less)",
	    "SELECT sum(a) FROM less, pair_of(i) WHERE i < 200000",
	    "SELECT sum(a) FROM (SELECT one(i) AS a FROM less UNION ALL SELECT a FROM less, pair_of(i) WHERE i < 200000)",
	    "SELECT sum(around(i)) FROM less WHERE i < 200000",
	    "SELECT sum(a) FROM (FROM turns_of(1) UNION ALL FROM turns_of(2))"};
	for (string property : {"", "WITH (NO_PARALLEL)"}) {
		auto create = "CREATE OR REPLACE FUNCTION ";
		Do(con, create + string("one(x BIGINT) RETURNS BIGINT ") + property + " AS $$ BEGIN RETURN busy(x); END $$");
		Do(con, create + string("pair_of(x BIGINT) RETURNS TABLE (a BIGINT) ") + property +
		            " AS $$ BEGIN RETURN NEXT busy(x); RETURN NEXT x; END $$");
		Do(con, create + string("turns_of(x BIGINT) RETURNS TABLE (a BIGINT) ") + property +
		            " AS $$ BEGIN FOR i IN FROM range(500) LOOP RETURN NEXT busy(i + x); END LOOP; END $$");
		// one that says nothing and calls the other
		Do(con, create + string("around(x BIGINT) RETURNS BIGINT AS $$ DECLARE a BIGINT; BEGIN "
		                        "a := SELECT one(x); RETURN a; END $$"));
		// the optimizer keeps the other threads away. Without it they wait for their turn
		for (string optimizer : {"enable", "disable"}) {
			Do(con, "PRAGMA " + optimizer + "_optimizer");
			for (auto &query : queries) {
				auto seen = run(con, query);
				Check(property.empty() ? seen > 1 : seen == 1,
				      to_string(seen) + " at a time, " + optimizer + " " + property + ": " + query);
			}
		}
	}
	// another connection does not wait
	Do(con, "CREATE FUNCTION met(x INT) RETURNS BIGINT WITH (NO_PARALLEL) AS $$ BEGIN RETURN meet(x); END $$");
	most = 0;
	string elsewhere;
	std::thread thread([&]() { elsewhere = ValueOf(other, "SELECT met(1)"); });
	auto here = ValueOf(con, "SELECT met(1)");
	thread.join();
	CheckEqual(here + elsewhere, "22", "two connections at the same time");

	// functions that call each other and themselves come to an end, on many threads and without the optimizer
	Do(con, "CREATE FUNCTION ping(x BIGINT) RETURNS BIGINT WITH (NO_PARALLEL) AS $$ BEGIN RETURN x; END $$");
	Do(con, "CREATE FUNCTION pong(x BIGINT) RETURNS BIGINT WITH (NO_PARALLEL) AS $$ DECLARE a BIGINT; BEGIN "
	        "IF x <= 0 THEN RETURN 0; END IF; a := SELECT max(ping(x - 1 + i * 0)) FROM less WHERE i < 4; "
	        "RETURN a + 1; END $$");
	Do(con, "CREATE OR REPLACE FUNCTION ping(x BIGINT) RETURNS BIGINT WITH (NO_PARALLEL) AS $$ DECLARE a BIGINT; BEGIN "
	        "IF x <= 0 THEN RETURN 0; END IF; a := SELECT max(pong(x - 1 + i * 0)) FROM less WHERE i < 4; "
	        "RETURN a + 1; END $$");
	const string both = "SELECT sum(a) FROM (SELECT ping(i % 3) AS a FROM less WHERE i < 30000 UNION ALL "
	                    "SELECT pong(i % 3) FROM less WHERE i < 30000)";
	CheckEqual(ValueOf(con, both), "60000", "functions that call each other");
	Do(con, "PRAGMA enable_optimizer");
	CheckEqual(ValueOf(con, both), "60000", "functions that call each other");
	CheckEqual(ErrorOf(con, "SELECT sum(one(i) + error('no')::INT) FROM less").empty() ? "" : "error", "error",
	           "an error beside it");
	CheckEqual(ValueOf(con, "SELECT one(7)"), "7", "the turn is free after an error");

	// .. and one call whose query is large enough for many threads
	Do(con, "CREATE FUNCTION wide_self(x BIGINT) RETURNS BIGINT WITH (NO_PARALLEL) AS $$ DECLARE a BIGINT; BEGIN "
	        "IF x <= 0 THEN RETURN busy(x); END IF; a := SELECT sum(wide_self(-i)) FROM less WHERE i < 400000; "
	        "RETURN a; END $$");
	Check(run(con, "SELECT wide_self(1)") == 1, "a function that calls itself: " + to_string(most));
	CheckEqual(ValueOf(con, "SELECT wide_self(1)"), "-79999800000", "a function that calls itself");

	// a query that is cancelled while threads wait for their turn
	Do(con, "PRAGMA disable_optimizer");
	std::atomic<bool> done {false};
	std::thread cancel([&]() {
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		while (!done) {
			con.Interrupt();
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	});
	auto error = ErrorOf(con, "SELECT sum(one(x.i + y.i)) FROM less x, less y");
	done = true;
	cancel.join();
	Check(StringUtil::Contains(error, "INTERRUPT"), "cancelled while others wait: " + error);
	CheckEqual(ValueOf(con, "SELECT one(7)"), "7", "the turn is free after that");
	Do(con, "PRAGMA enable_optimizer");

	// the steps of a body
	for (string property : {"", "WITH (NO_PARALLEL)"}) {
		auto expected = property.empty() ? "2" : "1";
		Do(con, "CREATE OR REPLACE PROCEDURE steps() RETURNS TABLE (a BIGINT) " + property +
		            " AS $$ DECLARE a BIGINT; b BIGINT; BEGIN a := SELECT max(meet(v)) FROM small; "
		            "b := SELECT max(meet(v)) FROM small; RETURN NEXT greatest(a, b); END $$");
		Do(con, "SET rewriter = 'together'");
		Do(con, "SET plducksql_parallel_steps = 2");
		most = 0;
		CheckEqual(ValueOf(con, "CALL steps()"), expected, "steps with: " + property);
		Do(con, "RESET plducksql_parallel_steps");
		Do(con, "RESET rewriter");
		// the query of a loop goes on while the loop runs, unless it may not
		Do(con, "CREATE OR REPLACE PROCEDURE turns() RETURNS TABLE (a BIGINT) " + property +
		            " AS $$ DECLARE a BIGINT := 0; BEGIN FOR r IN SELECT busy(i) AS i FROM less LOOP "
		            "a := beside(1); EXIT; END LOOP; RETURN NEXT a; END $$");
		auto seen = ValueOf(con, "CALL turns()");
		CheckEqual(seen == "1" ? "1" : "2", expected, "the query of a loop, seen " + seen + " with: " + property);
	}
}

void TestRewriter() {
	DuckDB db(nullptr);
	db.LoadStaticExtension<CoreFunctionsExtension>();
	db.LoadStaticExtension<PlducksqlExtension>();
	db.LoadStaticExtension<RewriterExtension>();
	Connection con(db);
	Do(con, "SET GLOBAL memory_limit = '4GB'");
	Do(con, "SET GLOBAL threads = 8");
	Do(con, "CREATE TABLE big AS SELECT range AS i FROM range(100000)");
	Do(con, "CREATE TABLE small AS SELECT range::INT AS v FROM range(10)");
	Do(con, "CREATE TABLE res (v VARCHAR)");
	TestTogether(con);
	TestErrors(con);
	TestTransaction(con);
	TestOthers(con);
	TestRoutines(con);
	Do(con, "CREATE TABLE wide AS SELECT range AS i FROM range(1500000)");
	Connection other(db);
	con.BeginTransaction();
	for (auto function : {ScalarFunction("busy", {LogicalType::BIGINT}, LogicalType::BIGINT, Busy),
	                      ScalarFunction("meet", {LogicalType::INTEGER}, LogicalType::BIGINT, Meet),
	                      ScalarFunction("beside", {LogicalType::INTEGER}, LogicalType::BIGINT, Beside)}) {
		CreateScalarFunctionInfo info(std::move(function));
		Catalog::GetSystemCatalog(*con.context).CreateFunction(*con.context, info);
	}
	con.Commit();
	TestSteps(con);
	TestThreads(con, other);
	TestNoParallel(con, other);
}
