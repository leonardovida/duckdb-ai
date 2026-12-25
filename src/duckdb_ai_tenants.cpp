#include "duckdb_ai_tenants.hpp"

#include "duckdb_ai_function_docs.hpp"

#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/pragma_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/storage/object_cache.hpp"

#include <list>
#include <map>
#include <mutex>
#include <unordered_map>

namespace duckdb {
namespace duckdb_ai {

namespace {

constexpr idx_t MIN_TOKEN_LENGTH = 16;
//! Quack does not report closed connections, so the sessions that were idle longest are dropped at this number.
constexpr idx_t MAX_SESSIONS = 100000;

class LockedTenantState : public ClientContextState {
public:
	static constexpr const char *KEY = "duckdb_ai_locked_tenant";

	LockedTenantState(std::string tenant, std::string session_id)
	    : tenant(std::move(tenant)), session_id(std::move(session_id)) {
	}

	//! A statement that was prepared before the lock still has the tenant and the limits of that time.
	RebindQueryInfo OnRebindPreparedStatement(ClientContext &, BindPreparedStatementCallbackInfo &,
	                                          RebindQueryInfo) override {
		return RebindQueryInfo::ATTEMPT_TO_REBIND;
	}

	const std::string tenant;
	//! The Quack session of this connection, or empty.
	const std::string session_id;
};

void LockTenant(ClientContext &context, const std::string &tenant, const std::string &session_id = "") {
	if (tenant.empty()) {
		throw InvalidInputException("The tenant must not be empty");
	}
	auto state = context.registered_state->GetOrCreate<LockedTenantState>(LockedTenantState::KEY, tenant, session_id);
	// A client can see the IDs of other sessions. It must not mark one of them as locked from here.
	if (state->tenant != tenant || (!session_id.empty() && state->session_id != session_id)) {
		throw InvalidInputException("This connection belongs to the tenant \"%s\" until it is closed", state->tenant);
	}
}

bool SameToken(const std::string &left, const std::string &right) {
	if (left.size() != right.size()) {
		return false;
	}
	// Compare all characters, so that the time does not tell how many of them are right.
	volatile unsigned char difference = 0;
	for (idx_t i = 0; i < left.size(); i++) {
		difference = difference | static_cast<unsigned char>(left[i] ^ right[i]);
	}
	return difference == 0;
}

//! Who may connect to a Quack server, and who each open session belongs to.
class QuackSessions : public ObjectCacheEntry {
public:
	static std::string ObjectType() {
		return "duckdb_ai_quack_sessions";
	}

	std::string GetObjectType() override {
		return ObjectType();
	}

	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}

	static shared_ptr<QuackSessions> Get(ClientContext &context) {
		return ObjectCache::GetObjectCache(context).GetOrCreate<QuackSessions>(ObjectType());
	}

	//! An empty tenant is the owner, and an empty token revokes access. Open sessions of the tenant have to sign in
	//! again.
	void SetToken(const std::string &tenant, const std::string &token) {
		std::lock_guard<std::mutex> guard(mutex);
		auto current = tokens.find(tenant);
		if (current != tokens.end() && current->second == token) {
			return;
		}
		for (auto &entry : tokens) {
			if (!token.empty() && entry.first != tenant && SameToken(entry.second, token)) {
				throw InvalidInputException("Another tenant already uses this token. Every tenant needs its own.");
			}
		}
		if (token.empty()) {
			tokens.erase(tenant);
		} else {
			tokens[tenant] = token;
		}
		for (auto entry = sessions.begin(); entry != sessions.end();) {
			entry = entry->second.tenant == tenant ? Remove(entry) : std::next(entry);
		}
	}

	//! Opens a session for the tenant with this token. False if there is none.
	bool Open(const std::string &session_id, const std::string &token) {
		std::lock_guard<std::mutex> guard(mutex);
		optional_ptr<const std::string> tenant;
		for (auto &entry : tokens) {
			if (SameToken(entry.second, token)) {
				tenant = entry.first;
			}
		}
		if (!tenant || session_id.empty() || sessions.count(session_id)) {
			return false;
		}
		order.push_back(session_id);
		Session session;
		session.tenant = *tenant;
		session.position = std::prev(order.end());
		sessions.emplace(session_id, std::move(session));
		if (sessions.size() > MAX_SESSIONS) {
			Remove(sessions.find(order.front()));
		}
		return true;
	}

	std::string Tenant(const std::string &session_id) {
		std::lock_guard<std::mutex> guard(mutex);
		return Find(session_id).tenant;
	}

	void SetLocked(const std::string &session_id) {
		std::lock_guard<std::mutex> guard(mutex);
		Find(session_id).locked = true;
	}

	bool NeedsLock(const std::string &session_id) {
		std::lock_guard<std::mutex> guard(mutex);
		auto &session = Find(session_id);
		return !session.tenant.empty() && !session.locked;
	}

private:
	struct Session {
		//! Empty for the owner, whose connections have no locked tenant.
		std::string tenant;
		//! The connection of the session has its tenant.
		bool locked = false;
		std::list<std::string>::iterator position;
	};
	using SessionMap = std::unordered_map<std::string, Session>;

	Session &Find(const std::string &session_id) {
		auto entry = sessions.find(session_id);
		if (entry == sessions.end()) {
			throw InvalidInputException(
			    "This session is not signed in, or its token was changed. Connect again. On the "
			    "server, quack_authentication_function must be system.main.ai_quack_login.");
		}
		order.splice(order.end(), order, entry->second.position);
		return entry->second;
	}

	SessionMap::iterator Remove(SessionMap::iterator entry) {
		order.erase(entry->second.position);
		return sessions.erase(entry);
	}

	std::mutex mutex;
	std::map<std::string, std::string> tokens;
	SessionMap sessions;
	//! The session that was idle longest comes first.
	std::list<std::string> order;
};

void LockTenantPragma(ClientContext &context, const FunctionParameters &parameters) {
	auto &tenant = parameters.values[0];
	LockTenant(context, tenant.IsNull() ? "" : StringValue::Get(tenant));
}

//! Gives this connection the tenant of the session and returns the tenant.
void QuackSessionFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	auto sessions = QuackSessions::Get(context);
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(), [&](string_t session_id) {
		auto id = session_id.GetString();
		auto tenant = sessions->Tenant(id);
		LockTenant(context, tenant, id);
		sessions->SetLocked(id);
		return StringVector::AddString(result, tenant);
	});
}

//! Without the second hook, a client with a tenant's token could still use any other tenant.
void RequireQueryHook(ClientContext &context) {
	Value hook;
	if (DatabaseInstance::GetDatabase(context).TryGetCurrentSetting("quack_authorization_function", hook) &&
	    !hook.IsNull() && hook.ToString() == "quack_nop_authorization") {
		throw InvalidInputException("ai_quack_login() also needs the hook that gives each connection its tenant: "
		                            "SET GLOBAL quack_authorization_function = 'system.main.ai_quack_query'");
	}
}

//! ai_quack_login(session_id, client_token, server_token). The token of the server is not accepted: a client that can
//! start a server of its own in this database would know one.
void QuackLoginFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &context = state.GetContext();
	RequireAllTenants(context, "ai_quack_login()");
	RequireQueryHook(context);
	auto sessions = QuackSessions::Get(context);
	BinaryExecutor::Execute<string_t, string_t, bool>(
	    args.data[0], args.data[1], result, args.size(),
	    [&](string_t session_id, string_t token) { return sessions->Open(session_id.GetString(), token.GetString()); });
}

//! The query to run for a session. The first one also locks the tenant of its connection.
void QuackQueryFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto sessions = QuackSessions::Get(state.GetContext());
	BinaryExecutor::Execute<string_t, string_t, string_t>(
	    args.data[0], args.data[1], result, args.size(), [&](string_t session_id, string_t query) {
		    auto id = session_id.GetString();
		    if (!sessions->NeedsLock(id)) {
			    return StringVector::AddString(result, query);
		    }
		    // Quack sends the rows of the first statement that has a result. A pragma or a SELECT would take the
		    // place of the client's query, and SET does not.
		    return StringVector::AddString(result, "SET VARIABLE ai_tenant = system.main.ai_quack_session(" +
		                                               Value(id).ToSQLString() + "); " + query.GetString());
	    });
}

struct TenantTokenData : public TableFunctionData {
	std::string tenant;
	std::string token;
};

unique_ptr<FunctionData> TenantTokenBind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                         vector<Identifier> &names) {
	auto data = make_uniq<TenantTokenData>();
	auto &tenant = input.inputs[0];
	auto &token = input.inputs[1];
	data->tenant = tenant.IsNull() ? "" : StringValue::Get(tenant);
	data->token = token.IsNull() ? "" : StringValue::Get(token);
	if (!tenant.IsNull() && data->tenant.empty()) {
		throw BinderException("The tenant must not be empty. NULL is the owner, who may use every tenant.");
	}
	if (!token.IsNull() && data->token.size() < MIN_TOKEN_LENGTH) {
		throw BinderException("The token must have at least %llu characters. NULL revokes the access of the tenant.",
		                      static_cast<unsigned long long>(MIN_TOKEN_LENGTH));
	}
	types = {LogicalType::VARCHAR, LogicalType::BOOLEAN};
	names = {"tenant", "has_access"};
	return std::move(data);
}

struct TenantTokenState : public GlobalTableFunctionState {
	bool done = false;
};

unique_ptr<GlobalTableFunctionState> TenantTokenInit(ClientContext &context, TableFunctionInitInput &) {
	RequireAllTenants(context, "ai_set_tenant_token()");
	return make_uniq<TenantTokenState>();
}

void TenantTokenFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<TenantTokenState>();
	if (state.done) {
		return;
	}
	state.done = true;
	auto &data = input.bind_data->Cast<TenantTokenData>();
	QuackSessions::Get(context)->SetToken(data.tenant, data.token);
	output.data[0].SetValue(0, data.tenant.empty() ? Value() : Value(data.tenant));
	output.data[1].SetValue(0, Value::BOOLEAN(!data.token.empty()));
	output.SetChildCardinality(1);
}

} // namespace

std::string LockedTenant(ClientContext &context) {
	auto state = context.registered_state->Get<LockedTenantState>(LockedTenantState::KEY);
	return state ? state->tenant : std::string();
}

Connection OpenHelperConnection(ClientContext &context) {
	auto connection = Connection::CreateInternal(DatabaseInstance::GetDatabase(context));
	auto tenant = LockedTenant(context);
	if (!tenant.empty()) {
		LockTenant(*connection.context, tenant);
	}
	return connection;
}

void RequireAllTenants(ClientContext &context, const std::string &function_name) {
	auto tenant = LockedTenant(context);
	if (!tenant.empty()) {
		throw InvalidInputException("%s affects every tenant, and this connection belongs to the tenant \"%s\"",
		                            function_name, tenant);
	}
}

void RegisterTenantFunctions(ExtensionLoader &loader) {
	auto varchar = LogicalType::VARCHAR;
	RegisterDocumentedFunction(loader, PragmaFunction::PragmaCall("ai_lock_tenant", LockTenantPragma, {varchar}));

	ScalarFunction login("ai_quack_login", {varchar, varchar, varchar}, LogicalType::BOOLEAN, QuackLoginFunction);
	login.SetVolatile();
	login.SetFallible();
	RegisterDocumentedFunction(loader, std::move(login));

	ScalarFunction query("ai_quack_query", {varchar, varchar}, varchar, QuackQueryFunction);
	query.SetVolatile();
	query.SetFallible();
	RegisterDocumentedFunction(loader, std::move(query));

	ScalarFunction session("ai_quack_session", {varchar}, varchar, QuackSessionFunction);
	session.SetVolatile();
	session.SetFallible();
	RegisterDocumentedFunction(loader, std::move(session));

	RegisterDocumentedFunction(loader, TableFunction("ai_set_tenant_token", {varchar, varchar}, TenantTokenFunction,
	                                                 TenantTokenBind, TenantTokenInit));
}

} // namespace duckdb_ai
} // namespace duckdb
