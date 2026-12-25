#pragma once

#include "pl_connection.hpp"
#include "pl_program.hpp"
#include "pl_storage.hpp"

namespace duckdb {
class ExtensionLoader;
} // namespace duckdb

namespace plducksql {

class PlExecutor;

//! Calls within calls. They live in memory and not on the stack of the thread
constexpr const idx_t PL_MAX_CALLS = 10000;

//! Where the bodies with one search path run
struct PlHome {
	//! The names of the caller: a block
	explicit PlHome(ClientContext &context);
	//! The names of an author
	PlHome(ClientContext &caller, vector<CatalogSearchEntry> path);

	unique_ptr<PlConnection> author;
	ClientContext &context;
	//! Those that run no query, shared by all calls. More than one only beside a query that runs along with a loop
	vector<unique_ptr<PlConnection>> connections;
};

struct PlProcedure {
	//! What it is found by again
	string key;
	PlStoredObject object;
	//! With the types bound
	PlSignature signature;
	PlHome &home;
	//! Not set as long as a parameter is ANY
	unique_ptr<PlProgram> program;
};

//! The calls of procedures below a block or a procedure that a client called
class PlCallStack {
public:
	PlCallStack(ClientContext &context, PlExecutor &root);
	~PlCallStack();

	ClientContext &context;
	PlExecutor &root;
	//! The last one runs, the others wait for it
	vector<unique_ptr<PlExecutor>> calls;

public:
	//! With the names of the caller
	shared_ptr<PlProcedure> Find(ClientContext &caller, const QualifiedName &name);
	//! The same with the types of the arguments in place of ANY. Its defaults are not there: they are arguments by now
	shared_ptr<PlProcedure> FindForTypes(const PlProcedure &procedure, PlSignature signature);

private:
	unordered_map<string, unique_ptr<PlHome>> homes;
	//! The entry may be replaced while the calls run: what is found is compared with it
	unordered_map<string, shared_ptr<PlProcedure>> procedures;
};

//! Throws if the name is something else. Nothing if there is no such name
optional_ptr<CatalogEntry> FindPlProcedure(ClientContext &context, const QualifiedName &name);

//! DROP PROCEDURE
void DropPlProcedure(ClientContext &context, const QualifiedName &name, bool if_exists);

//! What the macro of a procedure or of a function with rows hands over, read and checked
struct PlTableCall {
	PlStoredObject object;
	vector<CatalogSearchEntry> path;
	PlSignature signature;
	//! For each parameter, NULL for OUT
	vector<Value> arguments;
};
//! Body, header and row(arguments). The header must be of this kind: a query must not run a procedure
PlTableCall ReadPlTableCall(ClientContext &context, const vector<Value> &inputs, const string &kind);

//! Whether the statement being planned is a CALL of this name: DuckDB makes SELECT * FROM p() of it
bool IsCalled(ClientContext &context, const string &name);

//! What CALL runs, and plducksql_functions()
void RegisterPlProcedures(ExtensionLoader &loader);

} // namespace plducksql
