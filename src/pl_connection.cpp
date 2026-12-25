#include "pl_connection.hpp"

#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/random_engine.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/transaction/transaction_context.hpp"

namespace plducksql {

namespace {

//! The only place that reaches into DuckDB: no public call lets one context work in the transaction of another.
//! Look at TransactionContext again before the id is changed (docs/UPDATING.md)
constexpr const char *CHECKED_SOURCE_ID = "8d78114e90";

using transaction_field_t = unique_ptr<MetaTransaction> TransactionContext::*;

//! The arguments of an explicit instantiation may name a private member
template <transaction_field_t FIELD>
struct PrivateField {
	friend transaction_field_t TransactionField() {
		return FIELD;
	}
};
transaction_field_t TransactionField();
template struct PrivateField<&TransactionContext::current_transaction>;

unique_ptr<MetaTransaction> &GetTransaction(ClientContext &context) {
	return context.transaction.*TransactionField();
}

} // namespace

void CheckDuckDBSource(const string &source_id) {
	if (!StringUtil::StartsWith(source_id, CHECKED_SOURCE_ID)) {
		throw InvalidInputException("DO is switched off: this plducksql is made for DuckDB %s, not %s",
		                            CHECKED_SOURCE_ID, source_id);
	}
}

PlConnection::PlConnection(ClientContext &caller) : caller(caller), connection(Connection::CreateInternal(caller)) {
	auto &context = *connection.context;
	auto &config = ClientConfig::GetConfig(context);
	config = ClientConfig::GetConfig(caller);
	// these are for the statement of the user
	config.enable_profiler = false;
	config.enable_progress_bar = false;
	config.get_result_collector = nullptr;

	auto &data = ClientData::Get(context);
	auto &caller_data = ClientData::Get(caller);
	data.default_database = caller_data.default_database;
	auto paths = caller_data.catalog_search_path->GetSetPaths();
	for (auto &path : paths) {
		if (path.GetCatalog().empty()) {
			path.SetCatalog(DatabaseManager::GetDefaultDatabase(caller));
		}
	}
	data.catalog_search_path->Set(std::move(paths), CatalogSetPathType::SET_DIRECTLY);
	// after setseed() a block gives the same numbers again
	data.random_engine->SetSeed(caller_data.random_engine->NextRandomInteger64());

	// the end of the transaction is the caller's business
	context.transaction.SetAutoCommit(false);
	own_temporary_objects = data.temporary_objects;
	data.temporary_objects = caller_data.temporary_objects;
	// nothing may throw from here on: both contexts own the transaction until the destructor
	GetTransaction(context).reset(GetTransaction(caller).get());
}

PlConnection::~PlConnection() {
	auto &context = *connection.context;
	// not freed: it is the caller's
	optional_ptr<MetaTransaction> transaction = GetTransaction(context).release();
	D_ASSERT(transaction.get() == GetTransaction(caller).get());
	(void)transaction;
	ClientData::Get(context).temporary_objects = own_temporary_objects;
}

unique_ptr<QueryResultStream<>> PlConnection::Start(unique_ptr<SQLStatement> statement,
                                                    identifier_map_t<BoundParameterData> &parameters) {
	auto result = connection.context->Submit(std::move(statement), parameters, QueryParameters());
	if (result->HasError()) {
		result->GetErrorObject().Throw();
	}
	return make_uniq<QueryResultStream<>>(std::move(result));
}

unique_ptr<DataChunk> PlConnection::Fetch(QueryResultStream<> &stream) {
	auto chunk = stream.Fetch();
	if (stream.HasError()) {
		stream.GetErrorObject().Throw();
	}
	return chunk;
}

} // namespace plducksql
