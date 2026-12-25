// The executor on many rows at once, as functions will run it, and its cancellation
#include "pl_executor.hpp"
#include "pl_grammar.hpp"
#include "plducksql_extension.hpp"
#include "test.hpp"

#include "core_functions_extension.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <thread>

using namespace plducksql;

static unique_ptr<PlProgram> Compile(Connection &con, const string &body, const vector<PlParameter> &parameters) {
	return CompilePlPlan(*con.context, BuildPlPlan(ParsePlBlock(*con.context, body)), body, parameters);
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
	// by hand, so that both ways are not wrong together
	PlExecutor executor(*con.context, *program, 2);
	executor.frame.data[0].SetValue(0, Value::INTEGER(2));
	executor.frame.data[0].SetValue(1, Value::INTEGER(11));
	executor.Run();
	CheckEqual(executor.frame.GetValue(4, 0).ToString(), "2|2|2 padding that does not fit inline |4", "row of 2");
	CheckEqual(executor.frame.GetValue(4, 1).ToString(), "NULL", "row of 11");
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

//! A loop without queries hears the cancellation, and the connection lives on
static void TestCancel(Connection &con) {
	std::atomic<bool> done {false};
	string error;
	std::thread runner([&]() {
		auto result = con.Query("DO $$ DECLARE i BIGINT := 0; BEGIN LOOP i := i + 1; END LOOP; END $$");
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
		std::cerr << "FAILED: a loop does not hear the cancellation\n";
		std::exit(1);
	}
	runner.join();
	Check(StringUtil::Contains(error, "INTERRUPT"), "a cancelled block: " + error);
	Check(!con.Query("DO 'BEGIN END'")->HasError(), "a block after a cancelled one");
}

void TestExecutor() {
	DuckDB db(nullptr);
	db.LoadStaticExtension<CoreFunctionsExtension>();
	db.LoadStaticExtension<PlducksqlExtension>();
	Connection con(db);
	TestManyRows(con);
	TestErrorOfOneRow(con);
	TestCancel(con);
}
