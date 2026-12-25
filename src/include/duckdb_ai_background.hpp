#pragma once

#include "duckdb.hpp"

#include <memory>

namespace duckdb {
class ExtensionLoader;

namespace duckdb_ai {

//! Work that goes on after the statement that started it, on a connection of its own. That connection keeps the
//! database open, so the last user connection cancels the work and waits for its end.
class BackgroundWork {
public:
	virtual ~BackgroundWork() = default;

	//! Whether the work has ended and closed its connection.
	virtual bool IsFinished() = 0;
	//! Asks the work to end, without waiting.
	virtual void Cancel() = 0;
	//! Cancels the work and waits for its end. Throws when the waiting statement is interrupted.
	virtual void Stop(optional_ptr<ClientContext> waiting) = 0;
};

//! Call it before the work starts.
void TrackBackgroundWork(ClientContext &context, const std::shared_ptr<BackgroundWork> &work);

//! A new connection with the settings, variables, search path and tenant of this one, but without its temporary tables.
Connection CopySession(ClientContext &context);

void RegisterBackgroundWork(ExtensionLoader &loader);

} // namespace duckdb_ai
} // namespace duckdb
