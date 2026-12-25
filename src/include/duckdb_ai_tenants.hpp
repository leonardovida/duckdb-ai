#pragma once

#include "duckdb/main/connection.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <string>

namespace duckdb {
class ClientContext;

namespace duckdb_ai {

//! The tenant that PRAGMA ai_lock_tenant gave this connection for good, or an empty string.
std::string LockedTenant(ClientContext &context);
//! A new connection to work for this one, with the same locked tenant. Always use this for SQL on another connection:
//! a macro or view of the user can call any function there.
Connection OpenHelperConnection(ClientContext &context);
//! Fails when the connection has a locked tenant. For functions that act on every tenant.
void RequireAllTenants(ClientContext &context, const std::string &function_name);

void RegisterTenantFunctions(ExtensionLoader &loader);

} // namespace duckdb_ai
} // namespace duckdb
