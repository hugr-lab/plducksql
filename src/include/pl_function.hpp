#pragma once

#include "pl_program.hpp"

#include "duckdb/function/function.hpp"
#include "duckdb/parser/qualified_name.hpp"

namespace duckdb {
class Expression;
class ExtensionLoader;
} // namespace duckdb

namespace plducksql {

//! A parsed CREATE FUNCTION or CREATE PROCEDURE
struct PlFunctionDefinition {
	QualifiedName name;
	bool or_replace = false;
	bool is_procedure = false;
	vector<PlParameter> parameters;
	//! For each parameter, may be not set
	vector<unique_ptr<ParsedExpression>> defaults;
	//! Of a function with one value
	LogicalType returns;
	//! RETURNS TABLE, empty without it
	child_list_t<LogicalType> columns;
	//! Not set: it follows from the body
	optional<FunctionStability> stability;
	//! WITH (NO_PARALLEL)
	bool no_parallel = false;
	//! As it was written: it is what the database keeps
	string body;
	unique_ptr<PlBlock> block;

public:
	unique_ptr<PlFunctionDefinition> Copy() const;
	string ToString() const;
};

//! Stores the function or procedure as a macro of DuckDB, in the transaction of the caller
void CreatePlFunction(ClientContext &context, const PlFunctionDefinition &definition);

//! Whether it is what the macro of a function calls that is not volatile, though DuckDB is told so inside of a function
bool IsRepeatableCall(const Identifier &function);

//! The scalar function that gives a list of rows for each call, by the name of the table function
const char *GetListFunction(const Identifier &table_function);

//! Whether it runs the body of a function
bool IsPlCall(const Expression &expression);
//! .. of one with NO_PARALLEL
bool IsNoParallelCall(const Expression &expression);

//! Throws when functions that call each other are about to use up the stack of the thread
void CheckPlDepth(ClientContext &context, const char *kind, const string &name);

//! Runs a function, which writes nothing: an error leaves the transaction as it was. Starts again when only an error on
//! another thread stopped it, if that is possible
void RunPlFunction(ClientContext &context, bool can_repeat, const std::function<void()> &run);

//! The functions that such a macro calls
void RegisterPlFunctions(ExtensionLoader &loader);

} // namespace plducksql
