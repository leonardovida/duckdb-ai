#pragma once

#include "duckdb/main/extension/extension_loader.hpp"

#include <string>

namespace duckdb {
class ClientContext;

namespace duckdb_ai {

//! The tenant that PRAGMA ai_lock_tenant gave this connection for good, or an empty string.
std::string LockedTenant(ClientContext &context);
//! Gives a connection that works for another one the same tenant. Call it before the connection runs SQL of the user.
void ShareLockedTenant(ClientContext &from, ClientContext &to);
//! Fails when the connection has a locked tenant. For functions that act on every tenant.
void RequireAllTenants(ClientContext &context, const std::string &function_name);

void RegisterTenantFunctions(ExtensionLoader &loader);

} // namespace duckdb_ai
} // namespace duckdb
