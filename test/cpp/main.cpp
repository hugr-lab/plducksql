// What SQL cannot reach. Exits with 1 on a failed check
#include "test.hpp"

#include <iostream>

static int failures = 0;

void Check(bool ok, const duckdb::string &what) {
	if (!ok) {
		failures++;
		std::cerr << "FAILED: " << what << "\n";
	}
}

void CheckEqual(const duckdb::string &actual, const duckdb::string &expected, const duckdb::string &what) {
	Check(actual == expected, what + "\n  expected: " + expected + "\n  actual:   " + actual);
}

static void Run(const char *name, void (*test)()) {
	auto before = failures;
	try {
		test();
	} catch (std::exception &ex) {
		Check(false, duckdb::string("exception: ") + ex.what());
	}
	std::cout << name << (failures == before ? ": ok\n" : ": FAILED\n");
}

int main() {
	Run("tree", TestTree);
	Run("nodes", TestNodes);
	Run("rewriter", TestRewriter);
	Run("executor", TestExecutor);
	return failures ? 1 : 0;
}
