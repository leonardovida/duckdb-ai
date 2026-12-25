#pragma once

#include "duckdb/common/typedefs.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace duckdb {
class ClientContext;

namespace duckdb_ai {

//! Runtime provider configuration after aliases, defaults, environment variables, and explicit options are resolved.
struct ProviderConfig {
	std::string provider;
	std::string protocol;
	std::string default_model;
	std::string model;
	std::string base_url;
	std::string api_key_env;
	std::string api_key;
	bool requires_api_key;
};

//! Conservative provider limits used to plan embedding batches and expose runtime capabilities.
struct ProviderCapabilities {
	std::string provider;
	std::string protocol;
	int64_t max_batch_inputs;
	int64_t max_batch_tokens;
	int64_t max_request_bytes;
	int64_t context_tokens;
	int64_t max_input_tokens = -1;
	int64_t context_window_tokens = -1;
	double token_estimate_multiplier = 1;
	int64_t embedding_dimensions;
	bool native_batch_jobs;
};

//! One user or assistant turn of a conversation. System turns become part of the system prompt.
struct ChatMessage {
	std::string role;
	std::string content;
};

//! A provider and model as shown to users. Never a credential or endpoint.
struct ModelIdentity {
	std::string provider;
	std::string model;
};

//! Per-call completion, embedding, retry, rate-limit, logging, and cost-estimation options.
struct CompletionOptions {
	std::string api;
	std::string request_options;
	std::string model;
	std::string provider;
	std::string secret_name;
	std::string cache_namespace;
	bool explicit_model = false;
	bool explicit_provider = false;
	bool explicit_base_url = false;
	bool return_result = false;
	std::string system_prompt;
	std::string base_url;
	std::string api_key;
	//! base_url stored in the secret that supplied api_key; the key is only sent to that host.
	std::string api_key_base_url;
	bool has_temperature = false;
	double temperature = 0;
	bool has_max_tokens = false;
	int64_t max_tokens = 0;
	bool has_timeout_seconds = false;
	int64_t timeout_seconds = 0;
	bool has_retry_count = false;
	int64_t retry_count = 0;
	bool has_retry_backoff_ms = false;
	int64_t retry_backoff_ms = 1000;
	bool has_max_concurrent_requests = false;
	int64_t max_concurrent_requests = 0;
	bool has_min_request_interval_ms = false;
	int64_t min_request_interval_ms = 0;
	bool has_token_limit_per_minute = false;
	int64_t token_limit_per_minute = 0;
	bool has_input_token_price_per_million = false;
	double input_token_price_per_million = 0;
	bool has_output_token_price_per_million = false;
	double output_token_price_per_million = 0;
	bool has_use_builtin_model_prices = false;
	bool use_builtin_model_prices = false;
	bool has_cache = false;
	bool cache = false;
	bool has_cache_ttl_seconds = false;
	int64_t cache_ttl_seconds = 0;
	bool has_response_cache_max_entries = false;
	int64_t response_cache_max_entries = 0;
	bool has_prompt_cache = false;
	bool prompt_cache = false;
	bool has_connect_timeout_seconds = false;
	int64_t connect_timeout_seconds = 0;
	bool has_deadline_ms = false;
	int64_t deadline_ms = 0;
	//! When deadline_ms ends for the call in progress. Waiting for a slot, retries and requests all stop there.
	std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max();
	//! Comma-separated profiles to try when the model fails, and the same profiles after secrets were resolved.
	std::string fallback;
	std::shared_ptr<const std::vector<CompletionOptions>> fallbacks;
	//! Filled with the model that gave the answer, when the caller reports it.
	std::shared_ptr<ModelIdentity> answered_by;
	//! The customer this call belongs to. Its budget, request slots and cached responses are its own.
	std::string tenant;
	//! The connection cannot change its tenant, and options can only lower the limits of the tenant.
	bool tenant_locked = false;
	bool has_tenant_budget_usd = false;
	double tenant_budget_usd = 0;
	bool has_tenant_max_concurrent_requests = false;
	int64_t tenant_max_concurrent_requests = 0;
	//! The conversation to send. The prompt then holds the same text, for token estimates, limits and logs.
	std::shared_ptr<const std::vector<ChatMessage>> messages;
	//! Streams the answer: called with each new piece of text, on the thread that runs the request.
	std::function<void(const std::string &)> on_text;
	std::string allowed_hosts;
	std::string log_endpoint;
	std::string log_format;
	std::string log_tags;
	bool has_log_include_text = false;
	bool log_include_text = false;
	bool has_log_strict = false;
	bool log_strict = false;
	bool has_log_sample_rate = false;
	double log_sample_rate = 1;
	bool fail_on_error = true;
	std::string on_error;
	std::string response_format;
	std::string response_schema;
	std::string function_name;
	std::string query_id;
	std::string operation_id;
	std::string parent_operation_id;
	std::string model_options;
	ClientContext *client_context = nullptr;
	void *runtime_state = nullptr;
};

//! Parsed result from a text-generation provider response.
struct CompletionResult {
	std::string text;
	std::string raw_response;
	long http_status;
	int64_t prompt_tokens;
	int64_t completion_tokens;
	int64_t total_tokens;
	int64_t cached_prompt_tokens;
	int64_t cache_creation_prompt_tokens;
	int64_t elapsed_ms;
	int64_t retries;
	bool cache_hit;
	std::string finish_reason;
};

//! Checks that a number in a decision answer lies between 0 and maximum. Servers add up rounded probabilities, so a
//! certain answer can come back as 2.00000001 on a scale from 0 to 2. Such a value moves to the end of the scale.
bool WithinDecisionRange(double &value, double maximum);

//! Parse one answer from a native TypeSafe Jev response.
bool ParseJevAnswer(const std::string &response, const std::string &question_key, const std::string &answer_type,
                    std::string &choice, double &probability);

//! Parsed result from an embedding provider response.
struct EmbeddingResult {
	//! Set only in COLLECT mode. A failed input has no vector and must never enter a cache.
	std::string error;
	std::vector<double> values;
	std::string raw_response;
	long http_status;
	int64_t prompt_tokens;
	int64_t total_tokens;
	int64_t elapsed_ms;
	int64_t retries;
	bool cache_hit;
};

//! Database-wide spend ledger for attempts made while a USD budget is enabled.
struct SpendStats {
	double limit_usd = -1;
	double reserved_usd = 0;
	double reported_usd = 0;
	double estimated_usd = 0;
	uint64_t in_flight = 0;
	uint64_t unconfirmed = 0;
	uint64_t rejected = 0;
};

SpendStats GetSpendStats(ClientContext &context);

//! What one tenant used since the database was opened, exposed through ai_tenants().
struct TenantStats {
	std::string tenant;
	uint64_t requests = 0;
	uint64_t active_requests = 0;
	SpendStats spend;
};

std::vector<TenantStats> GetTenantStats(ClientContext &context);

//! In-process usage record exposed through ai_usage().
struct UsageEvent {
	uint64_t event_id;
	std::string created_at;
	std::string event;
	std::string function_name;
	std::string query_id;
	std::string operation_id;
	std::string parent_operation_id;
	std::string provider;
	std::string protocol;
	std::string model;
	int64_t prompt_chars;
	int64_t response_chars;
	int64_t input_chars;
	int64_t dimensions;
	int64_t prompt_tokens;
	int64_t completion_tokens;
	int64_t total_tokens;
	int64_t cached_prompt_tokens;
	int64_t cache_creation_prompt_tokens;
	int64_t elapsed_ms;
	int64_t retries;
	long http_status;
	bool cache_hit;
	std::string status;
	std::string error;
	double estimated_cost_usd;
	//! log_tags of the call, to attribute usage to an app, job or customer.
	std::string tags;
	std::string tenant;
};

//! Bounded-buffer statistics exposed through ai_usage_summary().
struct UsageBufferStats {
	uint64_t retained_events;
	uint64_t dropped_events;
	uint64_t queued_log_events;
	uint64_t dropped_log_events;
};

//! Lifetime counters retained independently of the bounded usage-event buffer.
struct UsageTotals {
	uint64_t provider_events = 0;
	uint64_t request_attempts = 0;
	uint64_t failures = 0;
	uint64_t cache_hits = 0;
	uint64_t known_total_tokens = 0;
	uint64_t unknown_token_events = 0;
};

UsageTotals GetUsageTotals(ClientContext &context);

//! Built-in model pricing row exposed through ai_model_prices().
struct ModelPrice {
	std::string provider;
	std::string model;
	std::string operation;
	double input_token_price_per_million;
	double output_token_price_per_million;
	std::string source_url;
	std::string source_note;
	std::string last_reviewed;
	bool decision = false;
};

//! A JSON Schema property projected by ai_complete_record().
struct JsonSchemaProperty {
	std::string name;
	std::string type;
	std::string item_type;
	bool required;
	std::vector<JsonSchemaProperty> children;
	std::vector<JsonSchemaProperty> item_children;
};

//! JSON value category used by ai_complete_record() projection.
enum class JsonExtractedKind : uint8_t { MISSING, NULL_VALUE, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT };

//! JSON value extracted from an object field for typed DuckDB projection.
struct JsonExtractedValue {
	JsonExtractedKind kind = JsonExtractedKind::MISSING;
	bool boolean_value = false;
	double number_value = 0;
	bool number_is_integer = false;
	std::string string_value;
	std::vector<std::string> string_array;
	std::vector<JsonExtractedValue> array_values;
	std::vector<std::pair<std::string, JsonExtractedValue>> object_values;
	std::string json_value;
};

//! Resolve a provider/model pair using provider aliases, defaults, and environment overrides.
ProviderConfig ResolveProvider(const std::string &provider, const std::string &model);
//! Resolve provider configuration from a full option set.
ProviderConfig ResolveProvider(const CompletionOptions &options);
//! For local previews and result attribution.
ModelIdentity DescribeModel(const CompletionOptions &options);

//! The outcome of resolving a call without making it. Holds the source of the key, never the key.
struct ProviderCheck {
	std::string provider;
	std::string model;
	std::string base_url;
	//! secret, environment, missing or not needed.
	std::string api_key;
	//! What would stop the call before it is sent, or empty. An unreachable server is not detected.
	std::string problem;
};
ProviderCheck CheckProvider(const CompletionOptions &options);

//! Counts the next query of another connection against the per-query request limits of this statement. The limits are
//! dropped when a query ends, so call it before each one.
void ShareQueryLimits(ClientContext &from, ClientContext &to);

//! Tells the running queries apart. Connections that share the limits of a query belong to that query.
const void *QueryIdentity(ClientContext &context);

//! Snapshot non-secret environment defaults into options once for a query bind.
void SnapshotEnvironmentOptions(CompletionOptions &options);
//! Normalize provider aliases such as claude -> anthropic and local -> openai_compatible.
std::string NormalizeProviderName(const std::string &provider);
//! The provider of a call: the one it names, else DUCKDB_AI_PROVIDER, else a local Ollama server.
std::string RequestedProvider(const std::string &provider);
//! The message a person should read. DuckDB exceptions serialize to JSON in what(), so use this for stored errors.
std::string ErrorMessage(const std::exception &ex);
//! False when JSON text nests deeper than the extension parses safely.
bool JsonNestingWithinLimit(const std::string &input);
//! Number of Unicode characters in UTF-8 text, as reported in ai_usage() character counts.
int64_t Utf8CharacterCount(const std::string &text);
//! Return the default base URL for a supported provider.
std::string ProviderBaseUrl(const std::string &provider);
//! Return the provider protocol used for request/response shaping.
std::string ProviderProtocol(const std::string &provider);
//! Return conservative execution limits for the resolved provider/model.
ProviderCapabilities GetProviderCapabilities(const CompletionOptions &options, bool embedding = false);
//! True when the key of a secret with this base URL, or without one, may be sent to the server of base_url.
bool SecretBelongsTo(const std::string &provider, const std::string &secret_base_url, const std::string &base_url);
//! Apply safe pricing metadata stored in an external model's JSON options.
void ApplyModelProfileOptions(CompletionOptions &options);
//! Throws when the JSON options of an external model have an unknown name or an invalid value. Calls ignore unknown
//! names, because profiles saved by older versions can have them.
void ValidateModelProfileOptions(const std::string &json);
//! Price one request using only catalog rates. Counts include cache reads and writes.
double EstimateCatalogCost(const std::string &provider, const std::string &model, const std::string &task,
                           int64_t input, int64_t output, int64_t reads = 0, int64_t writes = 0);
int64_t EstimateDecisionInputTokens(const std::string &payload, const CompletionOptions &options);
//! Return a local approximate token count used by ai_count_tokens() and token-aware pacing.
int64_t EstimateTokenCount(const std::string &input);
//! Same estimate from the input's UTF-8 byte length.
int64_t EstimateTokenCount(idx_t input_bytes);
//! Build a completion request payload without making a network call.
std::string BuildRequestJson(const std::string &prompt, const std::string &model, const std::string &provider);
//! Build a completion request payload from a full option set.
std::string BuildRequestJson(const std::string &prompt, const CompletionOptions &options);
//! Execute a completion request and parse the provider response.
CompletionResult Complete(const std::string &prompt, const std::string &model, const std::string &provider);
//! Execute a completion request, validating typed results before success accounting.
//! Validator failures evict the response cache and record a failed usage event.
CompletionResult Complete(const std::string &prompt, const CompletionOptions &options,
                          const std::function<void(const CompletionResult &)> &validate_result = {});
//! Execute a dedicated PII redaction request from a full option set.
CompletionResult Redact(const std::string &text, const CompletionOptions &options);
//! Build an embedding request payload without making a network call.
std::string BuildEmbeddingRequestJson(const std::string &input, const std::string &model, const std::string &provider);
//! Build an embedding request payload from a full option set.
std::string BuildEmbeddingRequestJson(const std::string &input, const CompletionOptions &options);
//! Execute an embedding request and parse the provider response.
EmbeddingResult Embed(const std::string &input, const std::string &model, const std::string &provider);
//! Execute an embedding request from a full option set.
EmbeddingResult Embed(const std::string &input, const CompletionOptions &options);
//! Runs task(i) for every i below task_count and returns once all of them have finished. Tasks may run concurrently.
using TaskRunner = std::function<void(idx_t task_count, const std::function<void(idx_t)> &task)>;
//! Training requires every vector. Row-wise callers can instead retain successful independent requests.
enum class EmbeddingErrorMode { THROW, COLLECT };
//! Execute a batched embedding request from a full option set. Separate batches go through run_tasks when given, and
//! run one after another otherwise.
std::vector<EmbeddingResult> EmbedMany(const std::vector<std::string> &inputs, const CompletionOptions &options,
                                       const TaskRunner &run_tasks = nullptr,
                                       EmbeddingErrorMode mode = EmbeddingErrorMode::THROW);
//! Record an embedding served by the query-local similarity cache.
void RecordEmbeddingCacheHit(const std::string &input, int64_t dimensions, const CompletionOptions &options);
//! POST a JSON control-plane request to DUCKDB_AI_CONTROL_PLANE_URL.
std::string ControlPlaneRequest(const std::string &path, const std::string &payload, const CompletionOptions &options);
//! Return the effective max_concurrent_requests value from options or env.
int64_t EffectiveMaxConcurrentRequests(const CompletionOptions &options);
//! While it exists, requests on this thread stop as soon as cancelled is set, like an interrupted query.
class RequestCancelScope {
public:
	explicit RequestCancelScope(const std::atomic<bool> &cancelled);
	~RequestCancelScope();
	RequestCancelScope(const RequestCancelScope &) = delete;
	RequestCancelScope &operator=(const RequestCancelScope &) = delete;
};
//! Initialize provider runtime dependencies such as libcurl.
void InitializeProviderRuntime();

//! OpenAI Batch operations never retry a submission. Remote IDs are opaque path segments.
struct BatchState {
	std::string id;
	std::string status;
	std::string output_file;
	std::string error_file;
	//! Why the provider rejected the whole job.
	std::string error;
};

struct BatchAnswer {
	std::string id;
	std::string value;
	std::vector<double> embedding;
	std::string error;
};

std::string UploadBatch(const CompletionOptions &options, const std::string &jsonl);
std::string FindBatch(const CompletionOptions &options, const std::string &file_id);
BatchState OpenBatch(const CompletionOptions &options, const std::string &file_id, bool embedding,
                     const std::string &id);
std::vector<BatchAnswer> DownloadBatch(const CompletionOptions &options, const BatchState &batch, bool embedding);

//! Attach per-database provider runtime state before provider calls run on worker threads.
void AttachProviderRuntimeState(CompletionOptions &options, ClientContext &context);
//! Return a snapshot of the bounded in-process usage buffer.
std::vector<UsageEvent> UsageEvents();
//! Return a snapshot of the bounded per-database usage buffer.
std::vector<UsageEvent> UsageEvents(ClientContext &context);
//! Return bounded usage/log buffer statistics.
UsageBufferStats UsageStats();
//! Return per-database bounded usage/log buffer statistics.
UsageBufferStats UsageStats(ClientContext &context);
//! Clear the in-process usage buffer.
void ClearUsageEvents();
//! Clear the per-database usage buffer.
void ClearUsageEvents(ClientContext &context);
//! Response cache diagnostics never contain prompts, keys, or provider responses.
struct ResponseCacheStats {
	uint64_t entries = 0;
	uint64_t bytes = 0;
	uint64_t max_bytes = 0;
	uint64_t in_flight = 0;
	uint64_t hits = 0;
	uint64_t misses = 0;
	uint64_t coalesced = 0;
	uint64_t deduplicated_inputs = 0;
	uint64_t evictions = 0;
	uint64_t expirations = 0;
	uint64_t invalidations = 0;
	uint64_t storage_skips = 0;
};
ResponseCacheStats GetResponseCacheStats(ClientContext &context);
void RecordDeduplicatedInputs(const CompletionOptions &options, idx_t count);

//! Clear the in-process response cache.
void ClearResponseCache();
//! Clear the per-database response cache.
void ClearResponseCache(ClientContext &context);
//! Record local deterministic work that does not call a provider, such as ai_schema_prompt().
void RecordLocalUsageEvent(const std::string &event, int64_t input_chars, int64_t response_chars);
//! Record local deterministic work against a specific client context. An error sets the status to "error".
void RecordLocalUsageEvent(ClientContext *context, const std::string &event, int64_t input_chars,
                           int64_t response_chars, const std::string &error = "");
//! Return the built-in model pricing catalog.
std::vector<ModelPrice> ModelPrices();

struct CatalogModel {
	ModelPrice price;
	bool is_default;
};
//! Offline union of provider defaults, priced models and known local decision models.
std::vector<CatalogModel> ModelCatalog();
//! Validate that the input is one complete JSON document.
bool ValidateJsonDocument(const std::string &input, std::string &error);
//! Validate a JSON document against the supported JSON Schema subset.
bool ValidateJsonAgainstSchema(const std::string &input, const std::string &schema, std::string &error);
//! Extract top-level object properties from a JSON Schema object.
bool ExtractJsonSchemaProperties(const std::string &schema, std::vector<JsonSchemaProperty> &properties,
                                 std::string &error);
//! Extract named fields from a top-level JSON object for typed projection.
bool ExtractJsonObjectFields(const std::string &input, const std::vector<std::string> &field_names,
                             std::vector<JsonExtractedValue> &values, std::string &error);
//! Extract strings from a top-level JSON array.
bool ExtractJsonStringArray(const std::string &input, std::vector<std::string> &values, std::string &error);
//! Reads labels from a JSON array. Numbers and booleans count as their text, such as the ratings [1, 2, 3], and null
//! as an empty label. Returns false when the input is no JSON array or object. The error is set for JSON that cannot
//! be a list of labels.
bool ExtractJsonLabels(const std::string &input, std::vector<std::string> &labels, std::string &error);

} // namespace duckdb_ai
} // namespace duckdb
