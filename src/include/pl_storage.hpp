#pragma once

#include "pl_tree.hpp"

#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"

namespace duckdb {
class CatalogEntry;
class ClientContext;
class ExtensionLoader;
class FunctionExpression;
} // namespace duckdb

namespace plducksql {

//! What a macro calls, in system.main. The names of a function tell DuckDB how far the result may be reused
constexpr const char *PL_CALL_IMMUTABLE = "plducksql_call_immutable";
constexpr const char *PL_CALL_STABLE = "plducksql_call_stable";
constexpr const char *PL_CALL_VOLATILE = "plducksql_call_volatile";
constexpr const char *PL_CALL_PROCEDURE = "plducksql_call_procedure";
//! The same for a function with rows
constexpr const char *PL_ROWS_IMMUTABLE = "plducksql_rows_immutable";
constexpr const char *PL_ROWS_STABLE = "plducksql_rows_stable";
constexpr const char *PL_ROWS_VOLATILE = "plducksql_rows_volatile";

//! Makes a list of the values for a VARIADIC parameter
constexpr const char *PL_VALUES = "plducksql_values";
//! How many a call may give, as many arguments as a function of PostgreSQL has
constexpr const idx_t PL_MAX_VALUES = 100;

//! The function is called by one thread at a time, and its steps do not run at the same time
constexpr const char *PL_NO_PARALLEL = "NO_PARALLEL";

//! What the macro keeps next to the body. All of it is text, to be read in the catalog and to survive an EXPORT
struct PlHeader {
	static constexpr const char *FUNCTION = "function";
	static constexpr const char *TABLE_FUNCTION = "table function";
	static constexpr const char *PROCEDURE = "procedure";

	string kind = FUNCTION;
	//! Where it was created
	string database;
	string schema;
	string name;
	vector<string> parameters;
	vector<string> types;
	//! in, out, inout or variadic
	vector<string> modes;
	//! RETURNS TABLE is kept as a STRUCT. Empty for a procedure without rows
	string returns;
	//! The search path of the author, for the names in the body
	string path;
	//! WITH (NO_PARALLEL)
	bool no_parallel = false;

public:
	Value ToValue() const;
	//! Throws if it is not a header of this version
	static PlHeader FromValue(const Value &value);
	//! With the types bound. The names in them are those of the context
	PlSignature GetSignature(ClientContext &context) const;
	//! The names in its WITH (..)
	vector<string> GetProperties() const;
	//! What the result was called in CREATE
	string ReturnsToString() const;
};

//! An object of ours, as the catalog has it
struct PlStoredObject {
	PlHeader header;
	string body;
	//! For each parameter, not set without one. A constant, maybe with a cast
	vector<unique_ptr<ParsedExpression>> defaults;
	//! IMMUTABLE, STABLE, VOLATILE; empty for a procedure
	string volatility;
};

//! Nothing for an entry that is not ours. An inlined function is known by the tag of its macro
optional<PlStoredObject> ReadPlObject(const CatalogEntry &entry);
//! Whether it is one, and of this kind
bool IsPlObject(const CatalogEntry &entry, const char *kind);

//! The search path of the author. The file of the database may be attached under another name than it was then, and
//! another file under its name
vector<CatalogSearchEntry> GetAuthorPath(ClientContext &context, const PlHeader &header, const string &body);

//! The parameters of the macro. One that must be given and stands behind one with a default gets a mark for a default:
//! DuckDB cannot read such a list of parameters again after an EXPORT
void AddPlParameters(MacroFunction &macro, const vector<PlParameter> &parameters,
                     const vector<unique_ptr<ParsedExpression>> &defaults);
//! What the macro hands over for each parameter. One that is VARIADIC has PL_MAX_VALUES places in the macro, each with
//! the mark for a default, and they go through PL_VALUES
vector<unique_ptr<ParsedExpression>> GetPlArguments(const vector<PlParameter> &parameters);
//! Those values as one expression
unique_ptr<ParsedExpression> MakePlValues(vector<unique_ptr<ParsedExpression>> values);
void RegisterPlValues(ExtensionLoader &loader);
//! Whether this is the type of the mark
bool IsMissingArgument(const LogicalType &type);

//! Lets an inlined function be found: its macro has no body and no header
void TagInlined(CreateMacroInfo &info, const PlHeader &header, const string &body, const string &volatility);

} // namespace plducksql
