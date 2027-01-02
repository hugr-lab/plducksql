// The steps of a DO as nodes of DuckDB's plan: what an optimizer of another extension sees, and the rewriter that sends
// queries to an attached remote database
#include "pl_operators.hpp"
#include "plducksql_extension.hpp"
#include "test.hpp"

#include "core_functions_extension.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/prepared_statement.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/tableref/column_data_ref.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace plducksql;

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

//===--------------------------------------------------------------------===//
// An optimizer
//===--------------------------------------------------------------------===//
struct Seen : public OptimizerExtensionInfo {
	string nodes;
	//! Drops the steps that run a query
	bool removes = false;
	//! Puts an operator of DuckDB in the place of the first step
	bool replaces = false;
};

static bool IsPl(const LogicalOperator &op) {
	return op.type == LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR &&
	       op.Cast<LogicalExtensionOperator>().GetExtensionName() == PL_EXTENSION_NAME;
}

static void Look(Seen &seen, LogicalOperator &op) {
	if (!IsPl(op)) {
		return;
	}
	seen.nodes += (seen.nodes.empty() ? "" : " ") + op.GetName();
	for (idx_t i = 0; i < op.children.size();) {
		Look(seen, *op.children[i]);
		if (seen.removes && op.children[i]->GetName() == "PL_RUN") {
			op.children.erase_at(i);
			continue;
		}
		if (seen.replaces && op.GetName() == "PL_BLOCK") {
			op.children[i] = make_uniq<LogicalDummyScan>(TableIndex(1000));
			return;
		}
		i++;
	}
}

static void TestOptimizer(DuckDB &db, Connection &con) {
	auto seen = make_shared_ptr<Seen>();
	OptimizerExtension extension;
	extension.optimizer_info = seen;
	extension.pre_optimize_function = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
		Look(static_cast<Seen &>(*input.info), *plan);
	};
	OptimizerExtension::Register(DBConfig::GetConfig(*db.instance), std::move(extension));

	const string block = "DO $$ DECLARE n INT := 1; BEGIN IF n = 1 THEN INSERT INTO t VALUES (n); END IF; END $$";
	CheckEqual(ErrorOf(con, block), "", "an optimizer that looks");
	CheckEqual(seen->nodes, "PL_DO PL_BLOCK PL_ASSIGN PL_IF PL_BLOCK PL_RUN", "what it sees");
	CheckEqual(ValueOf(con, "SELECT count(*) FROM t"), "1", "and the block runs");

	seen->nodes.clear();
	con.Query("SET plducksql_optimizer = false");
	CheckEqual(ErrorOf(con, block), "", "hidden nodes");
	CheckEqual(seen->nodes, "", "hidden nodes: what it sees");
	CheckEqual(ValueOf(con, "SELECT count(*) FROM t"), "2", "and the block runs");
	con.Query("RESET plducksql_optimizer");

	seen->removes = true;
	CheckEqual(ErrorOf(con, block), "", "an optimizer that removes a step");
	CheckEqual(ValueOf(con, "SELECT count(*) FROM t"), "2", "the step did not run");
	seen->removes = false;

	seen->replaces = true;
	auto error = ErrorOf(con, block);
	Check(StringUtil::Contains(error, "SET plducksql_optimizer = false keeps optimizers out"),
	      "an operator that is none of ours: " + error);
	seen->replaces = false;
	CheckEqual(ErrorOf(con, block), "", "the connection goes on");

	// the plan is kept between the runs
	con.Query("DELETE FROM t");
	auto prepared = con.Prepare(block);
	Check(!prepared->HasError(), "a prepared DO");
	for (idx_t i = 0; i < 3 && !prepared->HasError(); i++) {
		auto result = prepared->Execute();
		Check(!result->HasError(), "a prepared DO, run " + to_string(i));
	}
	CheckEqual(ValueOf(con, "SELECT count(*) FROM t"), "3", "a prepared DO runs each time");
}

//===--------------------------------------------------------------------===//
// A remote database
//===--------------------------------------------------------------------===//
//! The server: a DuckDB of its own, that writes down what it is sent
struct RemoteServer : public StorageExtensionInfo {
	DuckDB db;
	mutex lock;
	vector<string> queries;

	//! What came since the last time
	string TakeQueries() {
		lock_guard<mutex> guard(lock);
		auto result = StringUtil::Join(queries, "; ");
		queries.clear();
		return result;
	}
};

//! Has the same tables, without rows: a query that DuckDB runs itself finds nothing
class RemoteCatalog : public DuckCatalog {
public:
	RemoteCatalog(AttachedDatabase &db, RemoteServer &server) : DuckCatalog(db), server(server) {
	}

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE;
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &, unique_ptr<QueryNode> node) override {
		auto sql = node->ToString();
		{
			lock_guard<mutex> guard(server.lock);
			server.queries.push_back(sql);
		}
		Connection con(server.db);
		auto result = con.Query(sql);
		if (result->HasError()) {
			result->ThrowError();
		}
		auto names = result->GetNames();
		auto rows = make_uniq<ColumnDataCollection>(Allocator::DefaultAllocator(), result->GetTypes());
		while (auto chunk = result->Fetch()) {
			rows->Append(*chunk);
		}
		auto ref = make_uniq<ColumnDataRef>(std::move(rows), std::move(names));
		ref->alias = Identifier("answer");
		return std::move(ref);
	}

private:
	RemoteServer &server;
};

struct RemoteStorage : public StorageExtension {
	RemoteStorage() {
		attach = [](optional_ptr<StorageExtensionInfo> info, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &attach_info, AttachOptions &) -> unique_ptr<Catalog> {
			attach_info.path = ":memory:";
			return make_uniq<RemoteCatalog>(db, static_cast<RemoteServer &>(*info));
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

//! Runs the statement, then compares what the server got and what the query gives
static void CheckRemote(Connection &con, RemoteServer &server, const string &sql, const string &sent,
                        const string &query, const string &answer) {
	CheckEqual(ErrorOf(con, sql), "", sql);
	CheckEqual(server.TakeQueries(), sent, "the server got of " + sql);
	CheckEqual(ValueOf(con, query), answer, query + " after " + sql);
	server.TakeQueries();
}

//! Each query of a body arrives whole, with the values of its variables
static void TestRemote(Connection &con, RemoteServer &server) {
	for (auto sql :
	     {"ATTACH 'somewhere' AS far (TYPE plducksql_test_remote)", "CREATE TABLE far.sales (tenant INT, v INT)",
	      "CREATE TABLE far.log (v INT)", "CREATE OR REPLACE TABLE res (v BIGINT)",
	      "CREATE OR REPLACE FUNCTION total(who INT) RETURNS BIGINT AS $$ BEGIN "
	      "RETURN (SELECT sum(v) FROM far.sales WHERE tenant = who); END $$",
	      "CREATE OR REPLACE FUNCTION sold(who INT) RETURNS TABLE (v INT) AS $$ BEGIN "
	      "RETURN QUERY SELECT v FROM far.sales WHERE tenant = who; END $$"}) {
		CheckEqual(ErrorOf(con, sql), "", sql);
	}
	Connection there(server.db);
	there.Query("CREATE OR REPLACE TABLE sales AS SELECT i % 3 AS tenant, i AS v FROM range(30) r(i)");
	there.Query("CREATE OR REPLACE TABLE log (v INT)");
	server.TakeQueries();

	CheckRemote(con, server,
	            "DO $$ DECLARE who INT := 1; s BIGINT; BEGIN s := SELECT sum(v) FROM far.sales WHERE tenant = who; "
	            "INSERT INTO res VALUES (s); END $$",
	            "SELECT sum(v) FROM sales WHERE (tenant = 1)", "SELECT max(v) FROM res", "145");
	CheckRemote(con, server,
	            "DO $$ DECLARE s BIGINT := 0; BEGIN FOR k IN FROM range(3) LOOP "
	            "s := s * 1000 + (SELECT sum(v) FROM far.sales WHERE tenant = k); END LOOP; "
	            "DELETE FROM res; INSERT INTO res VALUES (s); END $$",
	            "SELECT (CAST(0 AS BIGINT) + (SELECT sum(v) FROM sales WHERE (tenant = CAST(0 AS BIGINT)))); "
	            "SELECT (CAST(135000 AS BIGINT) + (SELECT sum(v) FROM sales WHERE (tenant = CAST(1 AS BIGINT)))); "
	            "SELECT (CAST(135145000 AS BIGINT) + (SELECT sum(v) FROM sales WHERE (tenant = CAST(2 AS BIGINT))))",
	            "SELECT max(v) FROM res", "135145155");
	CheckRemote(con, server,
	            "DO $$ DECLARE s BIGINT := 0; low INT := 27; BEGIN "
	            "FOR r IN SELECT v FROM far.sales WHERE v > low ORDER BY v LOOP s := s * 100 + r; END LOOP; "
	            "DELETE FROM res; INSERT INTO res VALUES (s); END $$",
	            "SELECT v FROM sales WHERE (v > 27) ORDER BY v", "SELECT max(v) FROM res", "2829");
	CheckRemote(con, server,
	            "DO $$ DECLARE a INT := 5; BEGIN INSERT INTO far.log VALUES (a); "
	            "UPDATE far.log SET v = v + a; END $$",
	            "INSERT INTO log (VALUES (5)); UPDATE log SET v = (v + 5)", "SELECT max(v) FROM far.log", "10");
	CheckEqual(ValueOf(con, "SELECT total(2)"), "155", "a function");
	CheckEqual(server.TakeQueries(), "SELECT (SELECT sum(v) FROM sales WHERE (tenant = 2))",
	           "the server got of a function");
	CheckEqual(ValueOf(con, "SELECT sum(v) FROM sold(1) WHERE v > 20"), "75", "a function with rows");
	CheckEqual(server.TakeQueries(), "SELECT v FROM sales WHERE (tenant = 1)",
	           "the server got of a function with rows");
}

void TestNodes() {
	DuckDB db(nullptr);
	db.LoadStaticExtension<CoreFunctionsExtension>();
	db.LoadStaticExtension<PlducksqlExtension>();
	Connection con(db);
	con.Query("CREATE TABLE t (v INT)");

	auto server = make_shared_ptr<RemoteServer>();
	server->db.LoadStaticExtension<CoreFunctionsExtension>();
	auto storage = make_shared_ptr<RemoteStorage>();
	storage->storage_info = server;
	StorageExtension::Register(DBConfig::GetConfig(*db.instance), "plducksql_test_remote", std::move(storage));
	for (auto setting : {"true", "false"}) {
		con.Query(string("SET plducksql_optimizer = ") + setting);
		TestRemote(con, *server);
		con.Query("DETACH far");
	}
	con.Query("RESET plducksql_optimizer");
	TestOptimizer(db, con);
}
