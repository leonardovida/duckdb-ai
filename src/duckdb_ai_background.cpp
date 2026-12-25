// Keeps track of work that does not depend on the client that started it: jobs of ai_enrich and answers of
// ai_chat_start.

#include "duckdb_ai_background.hpp"

#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb_ai_tenants.hpp"

#include <algorithm>
#include <mutex>
#include <unordered_set>

namespace duckdb {
namespace duckdb_ai {

namespace {

using WorkList = std::vector<std::shared_ptr<BackgroundWork>>;

class TrackedWork : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "duckdb_ai_background_work";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}

	void Add(const std::shared_ptr<BackgroundWork> &added) {
		std::lock_guard<std::mutex> guard(mutex);
		RemoveFinished();
		work.push_back(added);
	}

	WorkList Running() {
		std::lock_guard<std::mutex> guard(mutex);
		RemoveFinished();
		return work;
	}

private:
	void RemoveFinished() {
		work.erase(std::remove_if(work.begin(), work.end(),
		                          [](const std::shared_ptr<BackgroundWork> &item) { return item->IsFinished(); }),
		           work.end());
	}

	std::mutex mutex;
	WorkList work;
};

//! Belongs to the last user connection, and ends after it with the work.
class StopWork : public ClientContextState {
public:
	explicit StopWork(WorkList work) : work(std::move(work)) {
	}
	~StopWork() override {
		for (auto &item : work) {
			try {
				item->Stop(nullptr);
			} catch (...) { // NOLINT: a destructor must not throw
			}
		}
	}

private:
	WorkList work;
};

//! The connection manager calls this under its lock, so it cannot wait here: the work closes a connection too.
class UserConnections : public ExtensionCallback {
public:
	explicit UserConnections(DatabaseInstance &db) {
		// The extension can be loaded after other extensions have opened connections.
		for (auto &context : ConnectionManager::Get(db).GetConnectionList()) {
			OnConnectionOpened(*context);
		}
	}

	void OnConnectionOpened(ClientContext &context) override {
		if (context.GetConnectionType() == ConnectionType::INTERNAL) {
			internal.insert(&context);
		}
	}

	void OnConnectionClosed(ClientContext &context) override {
		// The count still has the connection that closes.
		if (internal.erase(&context) || ConnectionManager::Get(context).GetConnectionCount() > internal.size() + 1) {
			return;
		}
		auto tracked = ObjectCache::GetObjectCache(context).Get<TrackedWork>(TrackedWork::ObjectType());
		auto work = tracked ? tracked->Running() : WorkList();
		if (work.empty()) {
			return;
		}
		for (auto &item : work) {
			item->Cancel();
		}
		context.registered_state->Insert("duckdb_ai_stop_work", make_shared_ptr<StopWork>(std::move(work)));
	}

private:
	std::unordered_set<const ClientContext *> internal;
};

} // namespace

void TrackBackgroundWork(ClientContext &context, const std::shared_ptr<BackgroundWork> &work) {
	ObjectCache::GetObjectCache(context).GetOrCreate<TrackedWork>(TrackedWork::ObjectType())->Add(work);
}

Connection CopySession(ClientContext &context) {
	auto connection = OpenHelperConnection(context);
	auto &copy = *connection.context;
	copy.config.user_settings = context.config.user_settings;
	copy.config.user_variables = context.config.user_variables;
	auto paths = ClientData::Get(context).catalog_search_path->GetSetPaths();
	if (!paths.empty()) {
		for (auto &path : paths) {
			if (path.GetCatalog().empty()) {
				path.SetCatalog(DatabaseManager::GetDefaultDatabase(context));
			}
		}
		ClientData::Get(copy).catalog_search_path->Set(std::move(paths), CatalogSetPathType::SET_DIRECTLY);
	}
	return connection;
}

void RegisterBackgroundWork(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	ExtensionCallback::Register(DBConfig::GetConfig(db), make_shared_ptr<UserConnections>(db));
}

} // namespace duckdb_ai
} // namespace duckdb
