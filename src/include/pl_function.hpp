#pragma once

#include "pl_program.hpp"

#include "duckdb/function/function.hpp"
#include "duckdb/parser/qualified_name.hpp"

namespace duckdb {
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
	//! Not of a procedure
	LogicalType returns;
	//! Not set: it follows from the body
	optional<FunctionStability> stability;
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

//! The functions that such a macro calls
void RegisterPlFunctions(ExtensionLoader &loader);

} // namespace plducksql
