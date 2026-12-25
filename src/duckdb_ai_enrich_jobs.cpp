// Background jobs of ai_enrich. A job has a thread and a connection of its own, so it does not depend on the client
// that started it.

#include "duckdb_ai_enrich_jobs.hpp"

#include "duckdb/common/types/uuid.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb_ai_background.hpp"
#include "duckdb_ai_function_docs.hpp"
#include "duckdb_ai_tenants.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace duckdb {
namespace duckdb_ai {

namespace {

constexpr idx_t MAX_RUNNING_JOBS = 64;
constexpr idx_t MAX_FINISHED_JOBS = 1000;
constexpr auto POLL = std::chrono::milliseconds(50);

class Job : public EnrichJob, public BackgroundWork {
public:
	Job(ClientContext &starter, const string &target, const string &task)
	    : id(UUID::ToString(UUID::GenerateRandomUUID())), tenant(LockedTenant(starter)), target(target), task(task),
	      started_at(Timestamp::GetCurrentTimestamp()), connection(make_uniq<Connection>(CopySession(starter))) {
	}

	~Job() override {
		Join();
	}

	const string &Id() const override {
		return id;
	}

	ClientContext &Context() override {
		return *connection->context;
	}

	void Preparing(optional_ptr<Connection> connection_p) override {
		std::lock_guard<std::mutex> guard(mutex);
		preparing = connection_p;
	}

	void Report(const EnrichCounts &counts_p) override {
		std::lock_guard<std::mutex> guard(mutex);
		counts = counts_p;
		reported = true;
		cv.notify_all();
	}

	void Start(const std::shared_ptr<Job> &self, const std::function<string(EnrichJob &)> &run) {
		try {
			thread = std::thread([self, run]() { self->Run(run); });
		} catch (...) {
			// Nothing else would end this job, and the database waits for its end when it closes.
			Finish("failed", ErrorData("The thread of the job could not start"));
			throw;
		}
	}

	void Cancel() override {
		std::lock_guard<std::mutex> guard(mutex);
		if (finished) {
			return;
		}
		cancelled = true;
		if (connection) {
			connection->Interrupt();
		}
		if (preparing) {
			preparing->Interrupt();
		}
	}

	//! Waits for the first report or the end. Throws when the waiting statement is interrupted.
	void WaitForReport(ClientContext &waiting) {
		std::unique_lock<std::mutex> guard(mutex);
		while (!reported && !finished) {
			cv.wait_for(guard, POLL);
			waiting.BlockingInterruptCheck();
		}
	}

	void Stop(optional_ptr<ClientContext> waiting) override {
		while (true) {
			// A statement that starts clears the interrupt of its connection, so one is not enough.
			Cancel();
			std::unique_lock<std::mutex> guard(mutex);
			if (cv.wait_for(guard, POLL, [&]() { return finished; })) {
				break;
			}
			if (waiting) {
				waiting->BlockingInterruptCheck();
			}
		}
		Join();
	}

	bool IsFinished() override {
		std::lock_guard<std::mutex> guard(mutex);
		return finished;
	}

	//! The error of a job that ended before its first report, which belongs to the statement that started it.
	ErrorData StartError() {
		std::lock_guard<std::mutex> guard(mutex);
		return reported ? ErrorData() : error;
	}

	vector<Value> Row() {
		auto text = [](const string &value) {
			return value.empty() ? Value(LogicalType::VARCHAR) : Value(value);
		};
		std::lock_guard<std::mutex> guard(mutex);
		return {Value(id),
		        Value(status),
		        Value(target),
		        Value(task),
		        text(counts.provider),
		        text(counts.model),
		        Value::BIGINT(counts.calls),
		        Value::BIGINT(counts.finished_calls),
		        Value::BIGINT(counts.succeeded),
		        Value::BIGINT(counts.failed),
		        Value::BIGINT(counts.remaining),
		        text(counts.first_error),
		        error.HasError() ? Value(error.RawMessage()) : Value(LogicalType::VARCHAR),
		        text(tenant),
		        Value::TIMESTAMPTZ(timestamp_tz_t(started_at)),
		        finished ? Value::TIMESTAMPTZ(timestamp_tz_t(finished_at)) : Value(LogicalType::TIMESTAMP_TZ)};
	}

	const string id;
	const string tenant;

private:
	void Run(const std::function<string(EnrichJob &)> &run) {
		string end;
		ErrorData failure;
		try {
			end = run(*this);
		} catch (std::exception &ex) {
			failure = ErrorData(ex);
		} catch (...) { // LCOV_EXCL_LINE
			failure = ErrorData("Unknown error");
		}
		Finish(std::move(end), std::move(failure));
	}

	void Finish(string end, ErrorData failure) {
		unique_ptr<Connection> closing;
		{
			std::lock_guard<std::mutex> guard(mutex);
			closing = std::move(connection);
		}
		// This can close the database, and with it the list of jobs. The thread keeps this job alive.
		closing.reset();
		std::lock_guard<std::mutex> guard(mutex);
		if (failure.HasError()) {
			status = cancelled ? "cancelled" : "failed";
			if (!cancelled || !reported) {
				error = std::move(failure);
			}
		} else {
			status = std::move(end);
		}
		finished_at = Timestamp::GetCurrentTimestamp();
		finished = true;
		cv.notify_all();
	}

	void Join() {
		std::lock_guard<std::mutex> guard(join_mutex);
		if (!thread.joinable()) {
			return;
		}
		if (thread.get_id() == std::this_thread::get_id()) {
			thread.detach();
		} else {
			thread.join();
		}
	}

	const string target;
	const string task;
	const timestamp_t started_at;

	std::mutex mutex;
	std::condition_variable cv;
	unique_ptr<Connection> connection;
	optional_ptr<Connection> preparing;
	EnrichCounts counts;
	string status = "running";
	ErrorData error;
	timestamp_t finished_at;
	bool reported = false;
	bool cancelled = false;
	bool finished = false;

	std::mutex join_mutex;
	std::thread thread;
};

class JobList : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "duckdb_ai_enrich_jobs";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}

	static shared_ptr<JobList> Get(ClientContext &context) {
		return ObjectCache::GetObjectCache(context).GetOrCreate<JobList>(ObjectType());
	}

	void Add(const std::shared_ptr<Job> &job) {
		vector<std::shared_ptr<Job>> removed;
		std::lock_guard<std::mutex> guard(mutex);
		idx_t finished = 0;
		idx_t running = 0;
		for (auto &other : jobs) {
			bool ended = other->IsFinished();
			finished += ended;
			running += !ended && other->tenant == job->tenant;
		}
		if (running >= MAX_RUNNING_JOBS) {
			throw InvalidInputException("ai_enrich: %llu background jobs are already running. Wait for one to end, or "
			                            "cancel one with CALL ai_enrich_cancel(job_id)",
			                            static_cast<unsigned long long>(MAX_RUNNING_JOBS));
		}
		for (auto entry = jobs.begin(); entry != jobs.end() && finished >= MAX_FINISHED_JOBS;) {
			if ((*entry)->IsFinished()) {
				removed.push_back(std::move(*entry));
				entry = jobs.erase(entry);
				finished--;
			} else {
				++entry;
			}
		}
		jobs.push_back(job);
	}

	void Remove(const std::shared_ptr<Job> &job) {
		std::lock_guard<std::mutex> guard(mutex);
		jobs.erase(std::remove(jobs.begin(), jobs.end(), job), jobs.end());
	}

	//! The jobs that this connection may see, oldest first.
	vector<std::shared_ptr<Job>> Visible(ClientContext &context) {
		auto tenant = LockedTenant(context);
		vector<std::shared_ptr<Job>> result;
		std::lock_guard<std::mutex> guard(mutex);
		for (auto &job : jobs) {
			if (tenant.empty() || job->tenant == tenant) {
				result.push_back(job);
			}
		}
		return result;
	}

private:
	std::mutex mutex;
	vector<std::shared_ptr<Job>> jobs;
};

struct JobScan : public GlobalTableFunctionState {
	bool started = false;
	vector<std::shared_ptr<Job>> jobs;
	idx_t next = 0;
};

unique_ptr<GlobalTableFunctionState> InitJobScan(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<JobScan>();
}

struct CancelBind : public TableFunctionData {
	string id;
};

unique_ptr<FunctionData> BindJobs(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                  vector<Identifier> &names) {
	auto data = make_uniq<CancelBind>();
	if (!input.inputs.empty() && !input.inputs[0].IsNull()) {
		data->id = StringValue::Get(input.inputs[0]);
	}
	for (auto &column : EnrichJobColumns()) {
		names.push_back(column.first);
		types.push_back(column.second);
	}
	return std::move(data);
}

void WriteRow(DataChunk &output, idx_t row, const vector<Value> &values) {
	for (idx_t column = 0; column < values.size(); column++) {
		output.data[column].SetValue(row, values[column]);
	}
}

void ScanJobs(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &scan = input.global_state->Cast<JobScan>();
	if (!scan.started) {
		scan.started = true;
		scan.jobs = JobList::Get(context)->Visible(context);
	}
	idx_t count = 0;
	for (; count < STANDARD_VECTOR_SIZE && scan.next < scan.jobs.size(); count++) {
		WriteRow(output, count, scan.jobs[scan.next++]->Row());
	}
	output.SetChildCardinality(count);
}

void CancelJob(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &scan = input.global_state->Cast<JobScan>();
	if (scan.started) {
		return;
	}
	scan.started = true;
	auto &id = input.bind_data->Cast<CancelBind>().id;
	for (auto &job : JobList::Get(context)->Visible(context)) {
		if (job->id == id) {
			job->Stop(context);
			WriteRow(output, 0, job->Row());
			output.SetChildCardinality(1);
			return;
		}
	}
	throw InvalidInputException("There is no ai_enrich job \"%s\". FROM ai_enrich_jobs() lists the jobs since the "
	                            "database was opened",
	                            id);
}

} // namespace

child_list_t<LogicalType> EnrichJobColumns() {
	return {{"job_id", LogicalType::VARCHAR},
	        {"status", LogicalType::VARCHAR},
	        {"target", LogicalType::VARCHAR},
	        {"task", LogicalType::VARCHAR},
	        {"provider", LogicalType::VARCHAR},
	        {"model", LogicalType::VARCHAR},
	        {"calls", LogicalType::BIGINT},
	        {"finished_calls", LogicalType::BIGINT},
	        {"succeeded", LogicalType::BIGINT},
	        {"failed", LogicalType::BIGINT},
	        {"remaining", LogicalType::BIGINT},
	        {"first_error", LogicalType::VARCHAR},
	        {"error", LogicalType::VARCHAR},
	        {"tenant", LogicalType::VARCHAR},
	        {"started_at", LogicalType::TIMESTAMP_TZ},
	        {"finished_at", LogicalType::TIMESTAMP_TZ}};
}

vector<Value> StartEnrichJob(ClientContext &context, const string &target, const string &task,
                             const std::function<string(EnrichJob &)> &run) {
	auto list = JobList::Get(context);
	auto job = std::make_shared<Job>(context, target, task);
	list->Add(job);
	try {
		TrackBackgroundWork(context, job);
		job->Start(job, run);
	} catch (...) {
		list->Remove(job);
		throw;
	}
	try {
		job->WaitForReport(context);
	} catch (...) {
		job->Stop(nullptr);
		list->Remove(job);
		throw;
	}
	auto error = job->StartError();
	if (error.HasError()) {
		list->Remove(job);
		error.Throw();
	}
	return job->Row();
}

void RegisterEnrichJobs(ExtensionLoader &loader) {
	RegisterDocumentedFunction(loader, TableFunction("ai_enrich_jobs", {}, ScanJobs, BindJobs, InitJobScan));
	RegisterDocumentedFunction(
	    loader, TableFunction("ai_enrich_cancel", {LogicalType::VARCHAR}, CancelJob, BindJobs, InitJobScan));
}

} // namespace duckdb_ai
} // namespace duckdb
