#pragma once

#include "duckdb.hpp"

#include <functional>
#include <memory>

namespace duckdb {
namespace duckdb_ai {

//! What a run of ai_enrich has done so far. succeeded, failed and remaining count saved rows.
struct EnrichCounts {
	string provider;
	string model;
	int64_t calls = 0;
	int64_t finished_calls = 0;
	int64_t succeeded = 0;
	int64_t failed = 0;
	int64_t remaining = 0;
	string first_error;
};

//! A run of ai_enrich that goes on after the statement that started it.
class EnrichJob {
public:
	virtual ~EnrichJob() = default;

	virtual const string &Id() const = 0;
	//! The run uses this context like that of a statement. Cancelling the job interrupts it.
	virtual ClientContext &Context() = 0;
	//! Cancelling also interrupts this connection, until it is set to null.
	virtual void Preparing(optional_ptr<Connection> connection) = 0;
	//! The statement that started the job waits for the first report, so it gets the errors from before that.
	virtual void Report(const EnrichCounts &counts) = 0;
};

//! Starts a job and returns its row in ai_enrich_jobs(). run returns the final status.
vector<Value> StartEnrichJob(ClientContext &context, const string &target, const string &task,
                             const std::function<string(EnrichJob &)> &run);

child_list_t<LogicalType> EnrichJobColumns();

//! Adds ai_enrich_jobs() and ai_enrich_cancel().
void RegisterEnrichJobs(ExtensionLoader &loader);

} // namespace duckdb_ai
} // namespace duckdb
