#include "pl_connection.hpp"

#include "pl_error.hpp"
#include "pl_threads.hpp"

#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/random_engine.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/valid_checker.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/transaction/transaction_context.hpp"

namespace plducksql {

namespace {

//! The only place that reaches into DuckDB: no public call lets one context work in the transaction of another.
//! And none makes a transaction valid again. Look at TransactionContext and ValidChecker again before the id is changed
//! (docs/UPDATING.md)
constexpr const char *CHECKED_SOURCE_ID = "8d78114e90";

using transaction_field_t = unique_ptr<MetaTransaction> TransactionContext::*;
using invalidated_field_t = atomic<bool> ValidChecker::*;

//! The arguments of an explicit instantiation may name a private member
template <transaction_field_t FIELD>
struct PrivateField {
	friend transaction_field_t TransactionField() {
		return FIELD;
	}
};
transaction_field_t TransactionField();
template struct PrivateField<&TransactionContext::current_transaction>;

template <invalidated_field_t FIELD>
struct PrivateFlag {
	friend invalidated_field_t InvalidatedField() {
		return FIELD;
	}
};
invalidated_field_t InvalidatedField();
template struct PrivateFlag<&ValidChecker::is_invalidated>;

constexpr const char *NO_TEMPORARY = "plducksql_no_temporary";

//! An empty database for temporary objects. A transaction takes only one that is called "temp", and that is the
//! caller's
struct NoTemporaryObjects : public ClientContextState {
	explicit NoTemporaryObjects(ClientContext &context)
	    : database(make_shared_ptr<AttachedDatabase>(*context.db, AttachedDatabaseType::TEMP_DATABASE)) {
		database->oid = DatabaseManager::Get(context).NextOid();
		database->name = Identifier(NO_TEMPORARY);
		database->Initialize();
	}

	shared_ptr<AttachedDatabase> database;
};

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

vector<CatalogSearchEntry> PlConnection::GetPath(ClientContext &context) {
	auto paths = ClientData::Get(context).catalog_search_path->GetSetPaths();
	for (auto &path : paths) {
		if (path.GetCatalog().empty()) {
			path.SetCatalog(DatabaseManager::GetDefaultDatabase(context));
		}
	}
	return paths;
}

static void CopySettings(ClientContext &caller, ClientContext &context, vector<CatalogSearchEntry> path) {
	auto &config = ClientConfig::GetConfig(context);
	config = ClientConfig::GetConfig(caller);
	// these are for the statement of the user
	config.enable_profiler = false;
	config.enable_progress_bar = false;
	config.get_result_collector = nullptr;

	auto &data = ClientData::Get(context);
	auto &caller_data = ClientData::Get(caller);
	data.catalog_search_path->Set(std::move(path), CatalogSetPathType::SET_DIRECTLY);
	SharePlTurns(caller, context);
	// after setseed() a block gives the same numbers again.
	// Threads of one query may call functions at the same time
	const lock_guard<mutex> guard(caller_data.random_engine->lock);
	data.random_engine->SetSeed(caller_data.random_engine->NextRandomInteger64());
}

PlConnection::PlConnection(ClientContext &caller) : PlConnection(caller, GetPath(caller), true) {
}

PlConnection::PlConnection(ClientContext &caller, vector<CatalogSearchEntry> path)
    : PlConnection(caller, std::move(path), false) {
}

PlConnection::PlConnection(ClientContext &caller, vector<CatalogSearchEntry> path, bool share_temporary_objects)
    : caller(caller), connection(Connection::CreateInternal(caller)) {
	auto &context = *connection.context;
	auto &data = ClientData::Get(context);
	auto &caller_data = ClientData::Get(caller);
	data.default_database =
	    share_temporary_objects || path.empty() ? caller_data.default_database : path[0].GetCatalog();
	CopySettings(caller, context, std::move(path));
	LimitPlThreads(caller, context);

	// the end of the transaction is the caller's business
	context.transaction.SetAutoCommit(false);
	own_temporary_objects = data.temporary_objects;
	if (share_temporary_objects) {
		data.temporary_objects = caller_data.temporary_objects;
	} else {
		// kept by the connection of the user, longer than the transaction that uses it
		auto &root = caller.base_context ? *caller.base_context : caller;
		data.temporary_objects = root.registered_state->GetOrCreate<NoTemporaryObjects>(NO_TEMPORARY, root)->database;
	}
	// nothing may throw from here on: both contexts own these until the destructor
	// a catalog, as that of DuckLake, may keep rows in the transaction, longer than this context lives
	own_buffer_manager = std::move(data.client_buffer_manager);
	data.client_buffer_manager.reset(caller_data.client_buffer_manager.get());
	GetTransaction(context).reset(GetTransaction(caller).get());
}

bool PlConnection::IsAborted(const ErrorData &error) {
	return error.Type() == ExceptionType::TRANSACTION &&
	       StringUtil::Contains(error.RawMessage(), "Current transaction is aborted");
}

void PlConnection::ForgetError(ClientContext &context) {
	ValidChecker::Get(*GetTransaction(context)).*InvalidatedField() = false;
}

PlConnection::~PlConnection() {
	auto &context = *connection.context;
	// not freed: it is the caller's
	optional_ptr<MetaTransaction> transaction = GetTransaction(context).release();
	D_ASSERT(transaction.get() == GetTransaction(caller).get());
	(void)transaction;
	auto &data = ClientData::Get(context);
	data.temporary_objects = own_temporary_objects;
	optional_ptr<BufferManager> buffer_manager = data.client_buffer_manager.release();
	D_ASSERT(buffer_manager.get() == ClientData::Get(caller).client_buffer_manager.get());
	(void)buffer_manager;
	data.client_buffer_manager = std::move(own_buffer_manager);
}

static void ThrowAtPlace(const ErrorData &error, const string &text) {
	if (text.empty()) {
		error.Throw();
	}
	ErrorAtPlace(error, QueryLocation(0, 0), text, Identifier()).Throw();
}

unique_ptr<PlStream> PlConnection::Start(unique_ptr<SQLStatement> statement,
                                         identifier_map_t<BoundParameterData> &parameters, const string &text) {
	auto result = connection.context->Submit(std::move(statement), parameters, QueryParameters());
	if (result->HasError()) {
		ThrowAtPlace(result->GetErrorObject(), text);
	}
	return make_uniq<PlStream>(std::move(result), text);
}

unique_ptr<DataChunk> PlConnection::Fetch(PlStream &stream) {
	unique_ptr<DataChunk> chunk;
	// a stream that a Poll found to have failed is closed: DuckDB would say that, and not the error
	if (!stream.HasError()) {
		chunk = stream.Fetch();
	}
	if (stream.HasError()) {
		ThrowAtPlace(stream.GetErrorObject(), stream.text);
	}
	return chunk;
}

PlOwnTransaction::PlOwnTransaction(ClientContext &caller, const Identifier &database)
    : connection(Connection::CreateInternal(caller)) {
	auto &context = GetContext();
	ClientData::Get(context).default_database = ClientData::Get(caller).default_database;
	CopySettings(caller, context, PlConnection::GetPath(caller));
	context.transaction.SetAutoCommit(false);
	auto &transaction = MetaTransaction::Get(context);
	if (MetaTransaction::Get(caller).IsReadOnly()) {
		transaction.SetReadOnly();
	}
	if (!database.empty()) {
		auto target = DatabaseManager::Get(context).GetDatabase(context, database);
		if (!target) {
			throw BinderException("there is no database \"%s\"", database.GetIdentifierName());
		}
		if (target->IsReadOnly()) {
			throw InvalidInputException("cannot write to the database \"%s\": it is read-only",
			                            database.GetIdentifierName());
		}
		// a transaction of DuckDB writes to one database: this is the one
		transaction.ModifyDatabase(*target, DatabaseModificationType());
	}
}

void PlOwnTransaction::Commit() {
	auto result = connection.Query("COMMIT");
	if (result->HasError()) {
		result->GetErrorObject().Throw();
	}
}

} // namespace plducksql
