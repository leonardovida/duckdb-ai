// ai_enrich: runs one ai_* row function over a table and saves the results, calling the model only for rows that are
// new, changed or failed. The calls go through the ordinary SQL functions, so every option, provider and secret behaves
// as in a direct call. This file only decides which rows to send, keeps the calls busy and saves what comes back.

#include "duckdb_ai_enrich.hpp"

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/type_visitor.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/main/appender.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "duckdb_ai_background.hpp"
#include "duckdb_ai_enrich_jobs.hpp"
#include "duckdb_ai_text.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>

namespace duckdb {
namespace duckdb_ai {

const std::vector<EnrichTask> &EnrichTasks() {
	static const std::vector<EnrichTask> tasks {
	    {"classify", "ai_classify", "labels", false, "completion"},
	    {"classify_labels", "ai_classify_labels", "labels", false, "completion"},
	    {"filter", "ai_filter", "predicate", false, "completion"},
	    {"extract", "ai_extract", "instruction", false, "completion"},
	    {"extract_record", "ai_extract_record", "response_schema", false, "completion"},
	    {"decide", "ai_decide", "questions", false, "decision"},
	    {"jev", "ai_jev", "questions", false, "decision"},
	    {"summarize", "ai_summarize", nullptr, false, "completion"},
	    {"sentiment", "ai_sentiment", nullptr, false, "completion"},
	    {"translate", "ai_translate", "target_language", false, "completion"},
	    {"fix_grammar", "ai_fix_grammar", nullptr, false, "completion"},
	    {"redact", "ai_redact", nullptr, false, "completion"},
	    {"score", "ai_score", "criteria", false, "completion"},
	    {"rerank", "ai_rerank", "query", true, "completion"},
	    {"embed", "ai_embed", nullptr, false, "embedding"},
	    {"similarity", "ai_similarity", "query", false, "embedding"},
	    {"complete", "ai_complete", nullptr, false, "completion"},
	    {"complete_json", "ai_complete_json", nullptr, false, "completion"},
	    {"sql", "ai_sql", nullptr, false, "completion"},
	    {"provider_call", "ai_provider_call", nullptr, false, "completion"},
	};
	return tasks;
}

namespace {

constexpr int64_t DEFAULT_MAX_CALLS = 10000;
constexpr int64_t DEFAULT_MAX_ATTEMPTS = 3;
//! The first calls run alone, so that a wrong key or model fails before the rest is sent.
constexpr idx_t PROBE_CALLS = 16;
//! A batch in which this many calls all fail points at the setup rather than at the rows.
constexpr idx_t SETUP_FAILURE_CALLS = 8;
//! Batches in flight. While one waits for its slowest calls, the others keep every connection busy.
constexpr idx_t LANES = 3;
constexpr idx_t SAVE_AFTER_ROWS = 2048;
constexpr auto SAVE_AFTER = std::chrono::seconds(5);
constexpr const char *PLACEHOLDER = "{{input}}";

struct EnrichBind : public FunctionData {
	string source;
	string target;
	string input;
	string version;
	string prompt;
	vector<string> keys;
	const EnrichTask *task = nullptr;
	Value argument;
	//! Options of the row function, in the order given.
	vector<std::pair<string, Value>> options;
	bool dry_run = false;
	bool refresh = false;
	bool background = false;
	int64_t max_calls = DEFAULT_MAX_CALLS;
	int64_t max_attempts = DEFAULT_MAX_ATTEMPTS;
	//! -1 means all rows.
	int64_t max_rows = -1;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<EnrichBind>(*this);
	}
	bool Equals(const FunctionData &other) const override {
		return this == &other;
	}
	bool SupportStatementCache() const override {
		return false;
	}
};

struct EnrichScan : public GlobalTableFunctionState {
	bool emitted = false;
	std::atomic<double> progress {0};
};

//! The result tables that a run is writing to now.
class EnrichTargets : public ObjectCacheEntry {
public:
	static string ObjectType() {
		return "duckdb_ai_enrich_targets";
	}
	string GetObjectType() override {
		return ObjectType();
	}
	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}

	//! Another run on the same table waits, then finds the rows already saved instead of paying again. A job fails
	//! instead, because the statement that starts it would wait for as long as the other run takes.
	void Acquire(ClientContext &context, const string &target, optional_ptr<EnrichJob> job) {
		std::unique_lock<std::mutex> guard(targets_mutex);
		while (true) {
			auto entry = targets.emplace(target, job ? job->Id() : "");
			if (entry.second) {
				return;
			}
			if (job) {
				auto &other = entry.first->second;
				throw InvalidInputException(
				    "ai_enrich: %s is already writing to %s. FROM ai_enrich_jobs() shows the running jobs",
				    other.empty() ? "another run" : "the job " + other, target);
			}
			cv.wait_for(guard, std::chrono::milliseconds(100));
			context.BlockingInterruptCheck();
		}
	}

	void Release(const string &target) {
		std::lock_guard<std::mutex> guard(targets_mutex);
		targets.erase(target);
		cv.notify_all();
	}

private:
	std::mutex targets_mutex;
	std::condition_variable cv;
	//! The job that writes to each table, or an empty string for a statement.
	std::map<string, string> targets;
};

string Quote(const string &identifier) {
	return "\"" + StringUtil::Replace(identifier, "\"", "\"\"") + "\"";
}

string Literal(const string &text) {
	return Value(text).ToSQLString();
}

//! A value as SQL that keeps its type. The literal of a JSON value alone is text.
string TypedLiteral(const Value &value) {
	auto sql = value.ToSQLString();
	auto has_json = TypeVisitor::Contains(value.type(), [](const LogicalType &type) { return type.IsJSONType(); });
	return has_json ? "CAST(" + sql + " AS " + value.type().ToString() + ")" : sql;
}

//! Requotes a possibly qualified table name, so that it can only ever name a table.
string QuoteTable(const string &name, const char *option) {
	vector<string> parts;
	for (auto &part : QualifiedName::ParseComponents(name)) {
		parts.push_back(Quote(part.GetIdentifierName()));
	}
	if (parts.empty() || parts.size() > 3) {
		throw BinderException("ai_enrich: %s must be a table name such as 'tickets' or 'db.main.tickets'", option);
	}
	return StringUtil::Join(parts, ".");
}

const EnrichTask &FindTask(const string &name) {
	auto wanted = LowerAscii(name);
	if (StartsWith(wanted, "ai_")) {
		wanted = wanted.substr(3);
	}
	vector<string> names;
	for (auto &task : EnrichTasks()) {
		if (wanted == task.name) {
			return task;
		}
		names.emplace_back(task.name);
	}
	throw BinderException("Unsupported ai_enrich task \"%s\".%s\nSupported tasks: %s", name,
	                      StringUtil::CandidatesErrorMessage(names, wanted, "Did you mean", 3),
	                      StringUtil::Join(names, ", "));
}

//! Second-argument options, which belong to specific tasks.
bool IsTaskArgument(const string &name) {
	for (auto &task : EnrichTasks()) {
		if (task.argument && name == task.argument) {
			return true;
		}
	}
	return false;
}

constexpr idx_t STATUS_COLUMN = 4;

child_list_t<LogicalType> ResultColumns() {
	return {{"target", LogicalType::VARCHAR},
	        {"task", LogicalType::VARCHAR},
	        {"provider", LogicalType::VARCHAR},
	        {"model", LogicalType::VARCHAR},
	        {"status", LogicalType::VARCHAR},
	        {"source_rows", LogicalType::BIGINT},
	        {"skipped", LogicalType::BIGINT},
	        {"up_to_date", LogicalType::BIGINT},
	        {"outdated", LogicalType::BIGINT},
	        {"gave_up", LogicalType::BIGINT},
	        {"pending", LogicalType::BIGINT},
	        {"calls", LogicalType::BIGINT},
	        {"reused", LogicalType::BIGINT},
	        {"succeeded", LogicalType::BIGINT},
	        {"failed", LogicalType::BIGINT},
	        {"remaining", LogicalType::BIGINT},
	        {"text_tokens_estimate", LogicalType::BIGINT},
	        {"text_cost_usd_estimate", LogicalType::DOUBLE},
	        {"first_error", LogicalType::VARCHAR},
	        {"elapsed_ms", LogicalType::BIGINT}};
}

unique_ptr<FunctionData> BindEnrich(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
                                    vector<Identifier> &names) {
	auto data = make_uniq<EnrichBind>();
	auto text = [](const Value &value) {
		return StringValue::Get(value.DefaultCastAs(LogicalType::VARCHAR));
	};
	if (input.inputs.at(0).IsNull()) {
		throw BinderException("ai_enrich needs the name of a source table or view");
	}
	data->source = QuoteTable(text(input.inputs[0]), "the source");
	case_insensitive_map_t<Value> given;
	for (auto &pair : input.named_parameters) {
		auto name = LowerAscii(pair.first.GetIdentifierName());
		// NULL leaves the default, like in the row functions.
		if (!pair.second.IsNull()) {
			given[name] = pair.second;
		}
	}
	auto required = [&](const char *name, const char *example) {
		auto found = given.find(name);
		if (found == given.end()) {
			throw BinderException("ai_enrich needs %s, for example %s := %s", name, name, example);
		}
		return found->second;
	};
	data->task = &FindTask(text(required("task", "'classify'")));
	auto &task = *data->task;
	data->input = text(required("input", "'message'"));
	data->target = QuoteTable(text(required("target", "'ticket_labels'")), "target");
	auto key = required("key", "'id'");
	if (key.type().id() == LogicalTypeId::LIST) {
		for (auto &part : ListValue::GetChildren(key)) {
			data->keys.push_back(part.IsNull() ? "" : text(part));
		}
	} else {
		data->keys.push_back(text(key));
	}
	static const case_insensitive_set_t reserved {"value",      "error",       "provider",        "model",
	                                              "input_hash", "config_hash", "failed_attempts", "updated_at",
	                                              "ai_input",   "ai_found",    "ai_state"};
	for (auto &name : data->keys) {
		if (name.empty() || reserved.count(name)) {
			throw BinderException("ai_enrich cannot use \"%s\" as a key, because it has its own column with that name. "
			                      "Rename it in a view",
			                      name);
		}
	}
	if (data->keys.empty()) {
		throw BinderException("ai_enrich needs at least one key column");
	}
	if (task.argument) {
		data->argument = required(task.argument, string(task.argument) == "labels" ? "['billing', 'support']" : "...");
	}
	auto limit = [&](const char *name, int64_t &target, int64_t minimum) {
		auto found = given.find(name);
		if (found == given.end()) {
			return;
		}
		target = BigIntValue::Get(found->second);
		if (target < minimum) {
			throw BinderException("ai_enrich option \"%s\" must be at least %lld", name,
			                      static_cast<long long>(minimum));
		}
	};
	limit("max_calls", data->max_calls, 0);
	limit("max_attempts", data->max_attempts, 1);
	limit("max_rows", data->max_rows, 1);
	auto flag = [&](const char *name) {
		auto found = given.find(name);
		return found != given.end() && BooleanValue::Get(found->second);
	};
	data->dry_run = flag("dry_run");
	data->refresh = flag("refresh");
	data->background = flag("background");
	if (data->dry_run && data->background) {
		throw BinderException(
		    "ai_enrich with dry_run := true sends nothing. Remove background := true to see the plan");
	}
	if (given.count("version")) {
		data->version = text(given["version"]);
	}
	if (given.count("prompt")) {
		data->prompt = text(given["prompt"]);
		if (string(task.name) != "complete" && string(task.name) != "complete_json") {
			throw BinderException("ai_enrich option \"prompt\" only applies to the tasks complete and complete_json");
		}
		if (data->prompt.find(PLACEHOLDER) == string::npos) {
			throw BinderException("ai_enrich prompt must contain {{input}} where the row's text goes");
		}
	}
	static const case_insensitive_set_t own {"task",     "input",   "target",  "key",     "max_calls", "max_attempts",
	                                         "max_rows", "dry_run", "refresh", "version", "prompt",    "background"};
	for (auto &pair : input.named_parameters) {
		auto name = LowerAscii(pair.first.GetIdentifierName());
		if (pair.second.IsNull() || own.count(name) || (task.argument && name == task.argument)) {
			continue;
		}
		if (name == "on_error" || name == "fail_on_error") {
			throw BinderException("ai_enrich saves the error of each failed row, so \"%s\" does not apply", name);
		}
		// response_schema is an argument of extract_record and an ordinary option of the completion tasks.
		if (IsTaskArgument(name) && !IsAiCallOption(name)) {
			throw BinderException("ai_enrich option \"%s\" does not apply to the task %s", name, task.name);
		}
		data->options.emplace_back(name, pair.second);
	}
	for (auto &column : data->background ? EnrichJobColumns() : ResultColumns()) {
		names.push_back(column.first);
		types.push_back(column.second);
	}
	return std::move(data);
}

//! SQL that reads what the column "error" says about its row, from the words that this extension starts an error with.
//! Errors also quote replies and providers, and there "HTTP 500" is ordinary text. With fallback models, each line is
//! the error of one model.
//!   limit   a limit that the user set. The run ends without an error
//!   setup   a key, credit, model or setting that is missing or wrong. No retry can fix it
//!   outage  the provider could not answer
//!   NULL    the row itself failed
string ErrorKindSql() {
	auto starts_with = [](const string &words) {
		return "regexp_matches(error, '(?s)^(No model answered.*\\n[^ \\n]+: )?(" + words + ")')";
	};
	const string http = "AI provider (\"[^\"]*\" \\([^\"]*\"[^\"]*\"\\) )?returned HTTP ";
	// Gemini and xAI answer a wrong key with status 400.
	const string wrong_key = "400( \\[[^\\]\\n]*\\])?: (Incorrect |Invalid )?API key";
	return "CASE WHEN " + starts_with("Reached duckdb_ai_max_requests_per_query|Request exceeds the remaining ") +
	       " THEN 'limit' WHEN " +
	       starts_with(http + "(40[1-57]|" + wrong_key +
	                   ")|AI provider (host )?\"[^\"]*\" (requires|is not allowed) |No model is configured|"
	                   "Stopped after |(duckdb_ai|tenant)_budget_usd requires ") +
	       " THEN 'setup' WHEN " +
	       starts_with(http + "(408|429|5)|AI provider request failed|AI call reached deadline_ms ") +
	       " THEN 'outage' END";
}

class Enrichment {
public:
	//! A run in the background has a job, and context is that of the job.
	Enrichment(ClientContext &context_p, const EnrichBind &request_p, EnrichScan &scan_p,
	           optional_ptr<EnrichJob> job_p = nullptr)
	    : context(context_p), request(request_p), scan(scan_p), job(job_p), db(CopySession(context_p)),
	      started(std::chrono::steady_clock::now()) {
		auto name = TargetName();
		targets = ObjectCache::GetObjectCache(context).GetOrCreate<EnrichTargets>(EnrichTargets::ObjectType());
		targets->Acquire(context, name, job);
		acquired = std::move(name);
		if (job) {
			job->Preparing(db);
		}
	}

	~Enrichment() {
		if (job) {
			job->Preparing(nullptr);
		}
		targets->Release(acquired);
	}

	vector<Value> Run();

private:
	//! The full name of the result table, or of the table that this run would create.
	string TargetName() {
		string result;
		db.context->RunFunctionInTransaction([&]() {
			auto name = QualifiedName::Parse(request.target);
			Binder::BindSchemaOrCatalog(*db.context, name);
			auto entry = Catalog::GetEntry(*db.context, EntryLookupInfo(CatalogType::TABLE_ENTRY, name),
			                               OnEntryNotFound::RETURN_NULL);
			auto catalog = name.Catalog();
			auto schema = name.Schema();
			if (entry) {
				catalog = entry->ParentCatalog().GetName();
				schema = entry->ParentSchema().name;
			} else {
				auto &path = ClientData::Get(*db.context).catalog_search_path->GetDefault();
				if (schema.empty()) {
					schema = path.GetSchema();
				}
				if (catalog.empty()) {
					catalog = path.GetCatalog();
				}
				if (catalog.empty()) {
					catalog = DatabaseManager::GetDefaultDatabase(*db.context);
				}
			}
			result = LowerAscii(QualifiedName(catalog, schema, name.Name()).ToString());
		});
		return result;
	}

	EnrichCounts Counts() const {
		EnrichCounts counts;
		counts.provider = route.check.provider;
		counts.model = route.check.model;
		counts.calls = calls;
		counts.finished_calls = finished_calls;
		counts.succeeded = succeeded;
		counts.failed = failed;
		counts.remaining = pending - succeeded - failed;
		counts.first_error = first_error;
		return counts;
	}

	void ReportToJob() {
		if (job) {
			job->Report(Counts());
		}
	}

	//! A call with an evaluation accepts no other options, so it reads the number of requests from the settings.
	void LimitRequests(Connection &connection) {
		ExtensionOption option;
		if (DBConfig::GetConfig(*connection.context)
		        .TryGetExtensionOption("duckdb_ai_max_concurrent_requests", option)) {
			connection.context->config.user_settings.SetUserSetting(
			    option.setting_index.GetIndex(), Value::BIGINT(NumericCast<int64_t>(route.concurrency)));
		}
	}

	//! Runs a statement to the end and returns its rows.
	unique_ptr<ColumnDataCollection> Query(const string &sql) {
		auto result = db.Query(sql);
		result->Materialize();
		if (result->HasError()) {
			Fail(result->GetErrorObject());
		}
		return result->TakeCollection();
	}

	[[noreturn]] static void Fail(const ErrorData &error) {
		if (error.Type() == ExceptionType::INTERRUPT) {
			throw InterruptException();
		}
		auto message = error.RawMessage();
		if (error.Type() == ExceptionType::CATALOG && message.find("does not exist") != string::npos) {
			message += "\nai_enrich cannot see temporary tables. Use a permanent table or a view.";
		}
		throw InvalidInputException("ai_enrich: %s", message);
	}

	static int64_t Number(ColumnDataCollection &rows, idx_t column) {
		auto value = rows.GetRows().GetValue(column, 0);
		return value.IsNull() ? 0 : value.GetValue<int64_t>();
	}

	string Keys(const string &alias) const {
		vector<string> parts;
		for (auto &key : request.keys) {
			parts.push_back(alias + Quote(key));
		}
		return StringUtil::Join(parts, ", ");
	}

	string KeysMatch(const string &left, const string &right) const {
		vector<string> parts;
		for (auto &key : request.keys) {
			parts.push_back(left + "." + Quote(key) + " = " + right + "." + Quote(key));
		}
		return StringUtil::Join(parts, " AND ");
	}

	bool UsesEvaluation() const {
		for (auto &option : request.options) {
			if (option.first == "eval") {
				return true;
			}
		}
		return false;
	}

	void BuildCall();
	void OpenTarget();
	void Plan();
	void Execute();
	void SendCalls();
	void RunLane(Connection &connection);
	bool RunBatch(PreparedStatement &statement, idx_t size);
	string ResultRows() const;
	void Save();

	ClientContext &context;
	const EnrichBind &request;
	EnrichScan &scan;
	optional_ptr<EnrichJob> job;
	//! A separate connection commits while the caller's statement is still running.
	Connection db;
	const std::chrono::steady_clock::time_point started;
	shared_ptr<EnrichTargets> targets;
	string acquired;

	EnrichRoute route;
	string input_sql;
	string call_sql;
	string config_hash;
	LogicalType value_type;
	bool target_exists = false;

	//! Guards db and everything below while lanes run. Not named mutex: in a lambda, MSVC takes that for duckdb::mutex
	//! and reads the lock as a function declaration.
	std::mutex state_mutex;
	std::condition_variable cv;
	idx_t next_call = 0;
	idx_t active_lanes = 0;
	idx_t unsaved = 0;
	std::chrono::steady_clock::time_point last_save;
	bool stopped = false;
	string setup_error;
	std::exception_ptr exception;

	int64_t source_rows = 0;
	int64_t skipped = 0;
	int64_t outdated = 0;
	int64_t gave_up = 0;
	int64_t pending = 0;
	int64_t not_selected = 0;
	int64_t calls = 0;
	int64_t finished_calls = 0;
	int64_t succeeded = 0;
	int64_t failed = 0;
	int64_t tokens = 0;
	string first_error;
};

void Enrichment::BuildCall() {
	// A column name can contain anything. Everything else must parse as one expression.
	auto columns = Query("DESCRIBE SELECT * FROM " + request.source);
	for (auto &row : columns->Rows()) {
		auto column = row.GetValue(0).ToString();
		if (StringUtil::CIEquals(column, request.input)) {
			input_sql = Quote(column);
		}
	}
	if (input_sql.empty()) {
		auto expressions = Parser::GetBuiltinParser().ParseExpressionList(request.input);
		if (expressions.size() != 1) {
			throw InvalidInputException("ai_enrich input must be one column or expression");
		}
		input_sql = "(" + expressions[0]->ToString() + ")";
	}
	auto &task = *request.task;
	string text = "s.input";
	if (!request.prompt.empty()) {
		text = "replace(" + Literal(request.prompt) + ", '" + PLACEHOLDER + "', s.input)";
	}
	auto with_argument = [&](const string &argument) {
		return task.argument_first ? argument + ", " + text : text + ", " + argument;
	};
	auto arguments = task.argument ? with_argument(TypedLiteral(request.argument)) : text;
	string options;
	// The part of config_hash for this call. Saved rows have the hash of literals without types.
	auto identity = task.argument ? with_argument(request.argument.ToSQLString()) : text;
	for (auto &option : request.options) {
		if (option.first == "max_concurrent_requests") {
			continue;
		}
		auto name = ", " + Quote(option.first) + " := ";
		options += name + TypedLiteral(option.second);
		if (!IsAiCallOption(option.first)) {
			// Options of one function, such as examples. The shared ones are part of route.fingerprint.
			identity += name + option.second.ToSQLString();
		}
	}
	if (!UsesEvaluation()) {
		// An evaluated route brings its own settings and accepts no others.
		options += ", max_concurrent_requests := " + std::to_string(route.concurrency);
	}
	options += ", return_result := true";
	call_sql = "SELECT *, " + ErrorKindSql() +
	           " AS error_kind FROM (SELECT s.input_hash AS input_hash, r.value AS value, "
	           "CASE WHEN r IS NULL THEN 'The function returned no result' ELSE r.error END AS error, "
	           "r.provider AS provider, r.model AS model FROM (SELECT s, " +
	           string(task.function) + "(" + arguments + options +
	           ") AS r FROM (SELECT unnest($1::STRUCT(input_hash VARCHAR, input VARCHAR)[]) AS s)))";
	auto hash = Query("SELECT md5(" +
	                  Literal(string(task.function) + "(" + identity + ")\n" + route.check.provider + "\n" +
	                          route.check.model + "\n" + route.fingerprint + "\n" + request.version) +
	                  ")");
	config_hash = hash->GetRows().GetValue(0, 0).ToString();
	// Binding checks the arguments and gives the value type before anything is sent.
	auto statement = db.Prepare(call_sql);
	if (statement->HasError()) {
		Fail(statement->GetErrorObject());
	}
	value_type = statement->GetTypes()[1];
	Query("CREATE TEMP TABLE ai_enrich_results AS SELECT NULL::VARCHAR AS input_hash, NULL::" + value_type.ToString() +
	      " AS value, NULL::VARCHAR AS error, NULL::VARCHAR AS provider, NULL::VARCHAR AS model, NULL::VARCHAR AS "
	      "error_kind LIMIT 0");
}

void Enrichment::OpenTarget() {
	auto columns = db.Query("DESCRIBE SELECT * FROM " + request.target);
	columns->Materialize();
	if (columns->HasError()) {
		if (columns->GetErrorObject().Type() != ExceptionType::CATALOG) {
			Fail(columns->GetErrorObject());
		}
		return;
	}
	target_exists = true;
	auto saved = db.Prepare("SELECT value, " + Keys("") +
	                        ", error, provider, model, input_hash, config_hash, failed_attempts, updated_at FROM " +
	                        request.target);
	if (saved->HasError()) {
		throw InvalidInputException("ai_enrich: %s exists but was not created by ai_enrich with the same key. Choose "
		                            "another target",
		                            request.target);
	}
	if (saved->GetTypes()[0] != value_type) {
		throw InvalidInputException("ai_enrich: this task returns %s, but %s stores %s. Choose another target",
		                            value_type.ToString(), request.target, saved->GetTypes()[0].ToString());
	}
}

void Enrichment::Plan() {
	auto source = "(SELECT " + Keys("") + ", (" + input_sql + ")::VARCHAR AS ai_input FROM " + request.source + ")";
	const string is_blank = "regexp_full_match(ai_input, '\\s*')";
	string null_keys;
	for (auto &key : request.keys) {
		null_keys += (null_keys.empty() ? "" : " OR ") + Quote(key) + " IS NULL";
	}
	auto totals =
	    Query("SELECT count(*), count(*) FILTER (WHERE ai_input IS NULL OR " + is_blank + "), count(DISTINCT (" +
	          Keys("") + ", 0)), count(*) FILTER (WHERE " + null_keys + ") FROM " + source);
	source_rows = Number(*totals, 0);
	skipped = Number(*totals, 1);
	if (Number(*totals, 3)) {
		throw InvalidInputException("ai_enrich: %lld rows have no key. Filter them out in a view",
		                            static_cast<long long>(Number(*totals, 3)));
	}
	if (Number(*totals, 2) != source_rows) {
		throw InvalidInputException("ai_enrich: the key %s is not unique in %s. Add columns, for example key := "
		                            "['tenant_id', 'id']",
		                            Keys(""), request.source);
	}
	auto same = "saved.input_hash = source.input_hash AND saved.config_hash = " + Literal(config_hash);
	// Without a result table every row is new.
	auto join = target_exists
	                ? "LEFT JOIN (SELECT *, true AS ai_found FROM " + request.target + ") saved ON " +
	                      KeysMatch("source", "saved")
	                : string("LEFT JOIN (SELECT NULL::VARCHAR AS input_hash, NULL::VARCHAR AS config_hash, "
	                         "NULL::VARCHAR AS error, 0 AS failed_attempts, false AS ai_found LIMIT 0) saved ON true");
	Query("CREATE TEMP TABLE ai_enrich_rows AS SELECT * FROM (SELECT " + Keys("source.") +
	      ", source.input_hash, source.ai_input, coalesce(saved.ai_found, false) AS ai_found, "
	      "CASE WHEN " +
	      same +
	      " THEN saved.failed_attempts ELSE 0 END AS failed_attempts, CASE WHEN saved.ai_found IS NULL THEN 'pending' "
	      "WHEN saved.error IS NULL AND " +
	      same + " THEN 'current' WHEN saved.error IS NULL AND saved.input_hash = source.input_hash THEN " +
	      (request.refresh ? "'pending'" : "'outdated'") + " WHEN saved.error IS NOT NULL AND " + same +
	      " AND saved.failed_attempts >= " + std::to_string(request.max_attempts) +
	      " THEN 'gave up' ELSE 'pending' END AS ai_state FROM (SELECT *, md5(ai_input) AS input_hash FROM " + source +
	      " WHERE NOT " + is_blank + ") source " + join + ") WHERE ai_state <> 'current'");
	auto states =
	    Query("SELECT count(*) FILTER (WHERE ai_state = 'outdated'), count(*) FILTER (WHERE ai_state = 'gave up') "
	          "FROM ai_enrich_rows");
	outdated = Number(*states, 0);
	gave_up = Number(*states, 1);
	Query("DELETE FROM ai_enrich_rows WHERE ai_state <> 'pending'");
	pending = Number(*Query("SELECT count(*) FROM ai_enrich_rows"), 0);
	if (request.max_rows > 0 && pending > request.max_rows) {
		// Rows that failed before go last, so they cannot keep new rows waiting.
		string order = "failed_attempts ASC";
		for (auto &key : request.keys) {
			order += ", " + Quote(key) + " ASC";
		}
		Query("CREATE OR REPLACE TEMP TABLE ai_enrich_rows AS FROM ai_enrich_rows ORDER BY " + order + " LIMIT " +
		      std::to_string(request.max_rows));
		not_selected = pending - request.max_rows;
	}
	if (target_exists) {
		// The same text may already have an answer under another key.
		Query("INSERT INTO ai_enrich_results SELECT input_hash, any_value(value), NULL, any_value(provider), "
		      "any_value(model), NULL FROM " +
		      request.target + " WHERE error IS NULL AND config_hash = " + Literal(config_hash) +
		      " AND input_hash IN (SELECT input_hash FROM ai_enrich_rows) GROUP BY input_hash");
	}
	// Identical texts share one call. Calls are numbered so that a batch is a cheap range scan.
	Query("CREATE TEMP TABLE ai_enrich_calls AS SELECT row_number() OVER () AS id, * FROM (SELECT input_hash, "
	      "any_value(ai_input) AS input FROM ai_enrich_rows WHERE input_hash NOT IN (SELECT input_hash FROM "
	      "ai_enrich_results) GROUP BY input_hash)");
	Query("ALTER TABLE ai_enrich_rows DROP COLUMN ai_input");
	auto size = Query("SELECT count(*), sum(ceil(strlen(input) / 4.0))::BIGINT FROM ai_enrich_calls");
	calls = Number(*size, 0);
	tokens = Number(*size, 1);
}

//! Collected results in the shape of the result table.
string Enrichment::ResultRows() const {
	return "SELECT " + Keys("t.") + ", r.value, r.error, r.provider, r.model, t.input_hash, " + Literal(config_hash) +
	       " AS config_hash, (CASE WHEN r.error IS NULL THEN 0 WHEN r.error_kind IS NOT NULL THEN t.failed_attempts "
	       "ELSE t.failed_attempts + 1 END)::INTEGER AS failed_attempts, now() AS updated_at FROM ai_enrich_rows t "
	       "JOIN ai_enrich_results r USING (input_hash)";
}

//! Writes collected results in one transaction. A failed row keeps its previous value next to the new error.
void Enrichment::Save() {
	last_save = std::chrono::steady_clock::now();
	unsaved = 0;
	auto counts = Query("SELECT count(*) FILTER (WHERE r.error IS NULL), count(*) FILTER (WHERE r.error IS NOT NULL), "
	                    "count(*) FILTER (WHERE t.ai_found) FROM ai_enrich_rows t JOIN ai_enrich_results r USING "
	                    "(input_hash)");
	auto good = Number(*counts, 0);
	auto bad = Number(*counts, 1);
	auto replaced = Number(*counts, 2);
	if (good + bad == 0) {
		return;
	}
	auto rows = ResultRows();
	db.BeginTransaction();
	try {
		if (replaced) {
			Query("UPDATE " + request.target +
			      " AS saved SET error = new.error, input_hash = new.input_hash, config_hash = new.config_hash, "
			      "failed_attempts = new.failed_attempts, updated_at = new.updated_at FROM (" +
			      rows + " WHERE t.ai_found AND r.error IS NOT NULL) new WHERE " + KeysMatch("saved", "new"));
			Query("DELETE FROM " + request.target + " AS saved USING (SELECT " + Keys("t.") +
			      " FROM ai_enrich_rows t JOIN ai_enrich_results r USING (input_hash) WHERE t.ai_found AND r.error IS "
			      "NULL) new WHERE " +
			      KeysMatch("saved", "new"));
		}
		Query("INSERT INTO " + request.target + " BY NAME " + rows + " WHERE r.error IS NULL OR NOT t.ai_found");
		db.Commit();
	} catch (...) {
		if (db.HasActiveTransaction()) {
			db.Rollback();
		}
		throw;
	}
	succeeded += good;
	failed += bad;
	Query("TRUNCATE ai_enrich_results");
}

//! Runs the next calls. Returns false when no calls are left or the run has stopped.
bool Enrichment::RunBatch(PreparedStatement &statement, idx_t size) {
	vector<Value> inputs;
	{
		std::lock_guard<std::mutex> guard(state_mutex);
		if (stopped || exception || next_call >= NumericCast<idx_t>(calls)) {
			return false;
		}
		auto rows = Query("SELECT input_hash, input FROM ai_enrich_calls WHERE id > " + std::to_string(next_call) +
		                  " AND id <= " + std::to_string(next_call + size));
		next_call += size;
		for (auto &row : rows->Rows()) {
			inputs.push_back(Value::STRUCT({{"input_hash", row.GetValue(0)}, {"input", row.GetValue(1)}}));
		}
	}
	auto count = inputs.size();
	auto type = LogicalType::STRUCT({{"input_hash", LogicalType::VARCHAR}, {"input", LogicalType::VARCHAR}});
	vector<Value> parameters {Value::LIST(type, std::move(inputs))};
	auto result = statement.Execute(parameters);
	result->Materialize();
	if (result->HasError()) {
		Fail(result->GetErrorObject());
	}
	auto &rows = result->Collection();
	idx_t errors = 0;
	bool limited = false;
	string error;
	string error_kind;
	for (auto &chunk : rows.Chunks({2, 5})) {
		for (idx_t i = 0; i < chunk.size(); i++) {
			auto value = chunk.GetValue(0, i);
			if (value.IsNull()) {
				continue;
			}
			errors++;
			auto kind = chunk.GetValue(1, i);
			auto kind_name = kind.IsNull() ? "" : kind.ToString();
			limited = limited || kind_name == "limit";
			if (error.empty()) {
				error = value.ToString();
				error_kind = kind_name;
			}
		}
	}
	std::lock_guard<std::mutex> guard(state_mutex);
	if (first_error.empty()) {
		first_error = error;
	}
	if (!limited && errors == count && (count >= SETUP_FAILURE_CALLS || error_kind == "setup")) {
		stopped = true;
		setup_error = error;
		if (!error_kind.empty()) {
			// An outage or a wrong key is not the fault of these rows. Other errors are saved, so that rows that can
			// never succeed do not come first in every run.
			return false;
		}
	}
	{
		Appender appender(db, "temp", "main", "ai_enrich_results");
		for (auto &chunk : rows.Chunks()) {
			appender.AppendDataChunk(chunk);
		}
		appender.Close();
	}
	if (limited) {
		stopped = true;
		Query("DELETE FROM ai_enrich_results WHERE error_kind = 'limit'");
	}
	finished_calls += NumericCast<int64_t>(count);
	scan.progress = 100.0 * static_cast<double>(finished_calls) / static_cast<double>(calls);
	unsaved += count;
	if (unsaved >= SAVE_AFTER_ROWS || std::chrono::steady_clock::now() - last_save >= SAVE_AFTER) {
		Save();
	}
	ReportToJob();
	return !stopped;
}

void Enrichment::RunLane(Connection &connection) {
	auto &task = *request.task;
	bool packed = string(task.pricing) == "embedding" || string(task.name) == "jev";
	for (auto &option : request.options) {
		packed = packed || (option.first == "pack_rows" && BooleanValue::Get(option.second));
	}
	// Large enough to fill the connections, small enough that a crash loses little. Packed tasks fit many rows into
	// one request.
	auto size = packed ? MaxValue<idx_t>(1024, route.concurrency * 32) : MaxValue<idx_t>(16, route.concurrency * 4);
	auto statement = connection.Prepare(call_sql);
	if (statement->HasError()) {
		Fail(statement->GetErrorObject());
	}
	do {
		// Every batch counts against the limits of the statement that called ai_enrich.
		ShareQueryLimits(context, *connection.context);
	} while (RunBatch(*statement, size));
}

void Enrichment::Execute() {
	last_save = std::chrono::steady_clock::now();
	if (!target_exists) {
		// Also when there is nothing to do, so that the next statement can read the table.
		Query("CREATE TABLE " + request.target + " AS " + ResultRows() + " LIMIT 0");
	}
	if (!pending) {
		ReportToJob();
		return;
	}
	if (target_exists) {
		// A target that cannot be written must fail before any call is paid for.
		Query("DELETE FROM " + request.target + " WHERE false");
	}
	if (job) {
		job->Preparing(nullptr);
		context.BlockingInterruptCheck();
	}
	Save(); // Answers reused from other rows need no call.
	ReportToJob();
	if (calls) {
		SendCalls();
		ReportToJob();
	}
	if (!target_exists && succeeded + failed == 0 && (exception || !setup_error.empty())) {
		Query("DROP TABLE " + request.target);
	}
	if (exception) {
		std::rethrow_exception(exception);
	}
	if (!setup_error.empty()) {
		throw IOException(
		    "ai_enrich stopped because every call in a batch failed. %lld results are saved and %lld rows "
		    "remain. Fix the cause and run it again to continue.\n%s",
		    static_cast<long long>(succeeded), static_cast<long long>(pending - succeeded), setup_error);
	}
}

void Enrichment::SendCalls() {
	auto lanes = route.concurrency == 1 ? 1 : LANES;
	vector<unique_ptr<Connection>> connections;
	for (idx_t i = 0; i < lanes; i++) {
		connections.push_back(make_uniq<Connection>(CopySession(context)));
		// The time limit is for the whole run, which wait() checks, and not for each batch.
		connections.back()->context->config.user_settings.SetUserSetting(MaxExecutionTimeSetting::SettingIndex,
		                                                                 Value::BIGINT(0));
		if (UsesEvaluation()) {
			LimitRequests(*connections.back());
		}
	}
	vector<std::thread> threads;
	auto start = [&](const std::function<void(Connection &)> &work, Connection &connection) {
		// Holding the lock keeps the new thread from finishing before it is counted.
		std::lock_guard<std::mutex> guard(state_mutex);
		threads.emplace_back([this, work, &connection]() {
			std::exception_ptr error;
			try {
				work(connection);
			} catch (...) {
				error = std::current_exception();
			}
			std::lock_guard<std::mutex> guard(state_mutex);
			if (error && !exception) {
				exception = error;
			}
			active_lanes--;
			cv.notify_all();
		});
		active_lanes++;
	};
	// The caller's thread only waits, so that Ctrl+C and time limits reach the calls at once.
	auto wait = [&]() {
		std::exception_ptr interrupted;
		{
			std::unique_lock<std::mutex> guard(state_mutex);
			while (active_lanes) {
				cv.wait_for(guard, std::chrono::milliseconds(50));
				if (!interrupted) {
					try {
						context.BlockingInterruptCheck();
					} catch (...) {
						interrupted = std::current_exception();
						stopped = true;
					}
				}
				if (interrupted || exception) {
					for (auto &connection : connections) {
						connection->Interrupt();
					}
				}
			}
		}
		for (auto &thread : threads) {
			thread.join();
		}
		threads.clear();
		if (interrupted) {
			exception = interrupted;
		}
	};
	try {
		start(
		    [this](Connection &connection) {
			    auto statement = connection.Prepare(call_sql);
			    if (statement->HasError()) {
				    Fail(statement->GetErrorObject());
			    }
			    ShareQueryLimits(context, *connection.context);
			    RunBatch(*statement, PROBE_CALLS);
		    },
		    *connections[0]);
		wait();
		if (!stopped && !exception && next_call < NumericCast<idx_t>(calls)) {
			for (auto &connection : connections) {
				start([this](Connection &lane) { RunLane(lane); }, *connection);
			}
			wait();
		}
	} catch (...) {
		// A thread could not start. Let the others finish before their data goes away.
		{
			std::lock_guard<std::mutex> guard(state_mutex);
			stopped = true;
		}
		wait();
		throw;
	}
	// Everything that was answered has been paid for, so keep it even when the run ends early.
	Save();
}

vector<Value> Enrichment::Run() {
	auto resolve = [&]() {
		route = ResolveEnrichRoute(context, request.task->function, request.options);
	};
	if (job) {
		// Secrets are read in a transaction, and a job has no statement that opened one.
		context.RunFunctionInTransaction(resolve);
	} else {
		resolve();
	}
	if (UsesEvaluation()) {
		// The evaluation picks the model, so nothing is known about it here.
		route.check.provider = route.check.model = route.check.problem = "";
	}
	if (!route.check.problem.empty()) {
		throw InvalidInputException("ai_enrich: %s", route.check.problem);
	}
	BuildCall();
	OpenTarget();
	Plan();
	auto status = "dry run";
	if (!request.dry_run) {
		if (outdated) {
			throw InvalidInputException(
			    "ai_enrich: %lld rows in %s were saved with another prompt, model, endpoint or option. Pass "
			    "refresh := true to send them again, or choose another target. Add dry_run := true to see the number "
			    "of calls",
			    static_cast<long long>(outdated), request.target);
		}
		if (calls > request.max_calls) {
			throw InvalidInputException(
			    "ai_enrich: this run needs %lld calls, more than max_calls (%lld). Pass max_calls := %lld to send them "
			    "all, or max_rows to do a part",
			    static_cast<long long>(calls), static_cast<long long>(request.max_calls),
			    static_cast<long long>(calls));
		}
		Execute();
		// Partial means that another run has work to do.
		status = pending > succeeded ? "partial" : "done";
	}
	auto cost = EstimateCatalogCost(route.check.provider, route.check.model, request.task->pricing, tokens, 0, 0, 0);
	auto selected = pending - not_selected;
	auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
	auto text = [](const string &value) {
		return value.empty() ? Value(LogicalType::VARCHAR) : Value(value);
	};
	return {Value(request.target),
	        Value(request.task->name),
	        text(route.check.provider),
	        text(route.check.model),
	        Value(status),
	        Value::BIGINT(source_rows),
	        Value::BIGINT(skipped),
	        Value::BIGINT(source_rows - skipped - pending - outdated - gave_up),
	        Value::BIGINT(outdated),
	        Value::BIGINT(gave_up),
	        Value::BIGINT(pending),
	        Value::BIGINT(request.dry_run ? calls : finished_calls),
	        Value::BIGINT(selected - calls),
	        Value::BIGINT(succeeded),
	        Value::BIGINT(failed),
	        Value::BIGINT(pending - succeeded - failed),
	        Value::BIGINT(tokens),
	        cost < 0 ? Value(LogicalType::DOUBLE) : Value::DOUBLE(cost),
	        text(first_error),
	        Value::BIGINT(elapsed.count())};
}

void ExecuteEnrich(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &scan = input.global_state->Cast<EnrichScan>();
	if (scan.emitted) {
		return;
	}
	scan.emitted = true;
	if (!context.transaction.IsAutoCommit()) {
		throw InvalidInputException("Run ai_enrich outside a transaction. It saves results as they arrive");
	}
	auto &request = input.bind_data->Cast<EnrichBind>();
	vector<Value> row;
	if (request.background) {
		// The bind data goes away with this statement.
		auto copy = std::make_shared<EnrichBind>(request);
		row = StartEnrichJob(context, request.target, request.task->name, [copy](EnrichJob &job) {
			EnrichScan progress;
			auto result = Enrichment(job.Context(), *copy, progress, job).Run();
			return result[STATUS_COLUMN].ToString();
		});
	} else {
		row = Enrichment(context, request, scan).Run();
	}
	for (idx_t i = 0; i < row.size(); i++) {
		output.data[i].SetValue(0, row[i]);
	}
	output.SetChildCardinality(1);
}

double EnrichProgress(ClientContext &, const FunctionData *, const GlobalTableFunctionState *state) {
	return state ? state->Cast<EnrichScan>().progress.load() : 0;
}

} // namespace

TableFunction EnrichFunction() {
	auto init = [](ClientContext &, TableFunctionInitInput &) -> unique_ptr<GlobalTableFunctionState> {
		return make_uniq<EnrichScan>();
	};
	TableFunction function("ai_enrich", {LogicalType::VARCHAR}, ExecuteEnrich, BindEnrich, init);
	function.table_scan_progress = EnrichProgress;
	TypedKwargs options;
	for (auto name : {"task", "input", "target", "version", "prompt", "predicate", "instruction", "target_language",
	                  "criteria", "query", "instructions", "schema_context", "eval", "eval_run"}) {
		options.Add(Identifier(name), LogicalType::VARCHAR);
	}
	// A list or a map, a struct of questions, one key or several, and JSON-like values.
	for (auto name : {"key", "labels", "questions", "label_descriptions", "examples", "dbt_manifest"}) {
		options.Add(Identifier(name), LogicalType::ANY);
	}
	for (auto name :
	     {"max_calls", "max_attempts", "max_rows", "batch_size", "max_request_bytes", "sample_rows", "fix_attempts"}) {
		options.Add(Identifier(name), LogicalType::BIGINT);
	}
	for (auto name : {"dry_run", "refresh", "background", "pack_rows", "include_probabilities"}) {
		options.Add(Identifier(name), LogicalType::BOOLEAN);
	}
	for (auto name : {"include_tables", "exclude_tables"}) {
		options.Add(Identifier(name), LogicalType::LIST(LogicalType::VARCHAR));
	}
	function.GetSignature().AddTypedKwargs("options", std::move(options));
	return function;
}

} // namespace duckdb_ai
} // namespace duckdb
