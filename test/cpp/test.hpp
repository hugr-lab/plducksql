#pragma once

#include "duckdb.hpp"

//! Counts a failure when it does not hold
void Check(bool ok, const duckdb::string &what);
void CheckEqual(const duckdb::string &actual, const duckdb::string &expected, const duckdb::string &what);

//! test_tree.cpp
void TestTree();
//! test_nodes.cpp
void TestNodes();
void TestRewriter();
//! test_executor.cpp
void TestExecutor();
