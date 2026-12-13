#include "duckdb/common/error_data.hpp"
#include "duckdb_ai_provider.hpp"
#include "duckdb_ai_evals.hpp"
#include "duckdb_ai_json.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/operator/double_cast_operator.hpp"
#include "duckdb/common/thread_annotation/thread_annotation.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "fmt/format.h"
#include "re2/re2.h"
#include "yyjson.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <ctime>
#include <curl/curl.h>
#include <deque>
#include <list>
#include <locale>
#include <exception>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace duckdb {
namespace duckdb_ai {

namespace {

struct HttpResponse {
	HttpResponse() : status(0), elapsed_ms(0), retry_after_ms(-1), retries(0), cache_hit(false) {
	}

	HttpResponse(std::string body_p, long status_p, int64_t elapsed_ms_p, long retry_after_ms_p)
	    : body(std::move(body_p)), status(status_p), elapsed_ms(elapsed_ms_p), retry_after_ms(retry_after_ms_p),
	      retries(0), cache_hit(false) {
	}

	std::string body;
	long status;
	int64_t elapsed_ms;
	long retry_after_ms;
	int64_t retries;
	bool cache_hit;
	//! A late validator must not remove a newer response to the same request.
	uint64_t cache_id = 0;
};

struct CachedHttpResponse {
	HttpResponse response;
	std::chrono::steady_clock::time_point created_at;
	//! Position in ProviderRuntimeState::response_cache_order for O(1) LRU updates.
	std::list<std::string>::iterator order_entry;
};

struct PendingHttpResponse {
	std::condition_variable cv;
	bool done = false;
	bool has_waiters = false;
	HttpResponse response;
	std::string error;
};

using PendingResponses = std::unordered_map<std::string, std::shared_ptr<PendingHttpResponse>>;

struct UsageLogJob {
	std::string url;
	std::string payload;
	std::vector<std::string> headers;
	long timeout_seconds;
	long retry_count;
	long retry_backoff_ms;
};

struct ProviderSpec {
	const char *provider;
	const char *protocol;
	const char *default_model;
	const char *embedding_model;
	const char *base_url;
	const char *api_key_env;
	bool requires_api_key;
};

struct ProviderRuntimeState;
void StopUsageLogWorker(ProviderRuntimeState &state);

const size_t MAX_USAGE_EVENTS = 1024;
const size_t MAX_USAGE_LOG_QUEUE = 4096;
//! Bound untrusted provider and telemetry responses before appending them to an
//! in-memory string. This still accommodates large batched embedding responses.
constexpr size_t DEFAULT_MAX_HTTP_RESPONSE_BYTES = 64ULL * 1024ULL * 1024ULL;
constexpr size_t MAX_HTTP_RESPONSE_BYTES_LIMIT = 1024ULL * 1024ULL * 1024ULL;
constexpr int64_t MAX_TOKEN_LIMIT_PER_MINUTE = 10000000000LL;
constexpr int64_t MAX_PROVIDER_CHUNK_WORKERS = 64;
constexpr int64_t DEFAULT_COMPLETION_OUTPUT_TOKEN_ESTIMATE = 512;
std::once_flag curl_global_init_once;        // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<uint64_t> next_operation_id {1}; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
const size_t DEFAULT_MAX_RESPONSE_CACHE_ENTRIES = 1024;
constexpr size_t DEFAULT_MAX_RESPONSE_CACHE_BYTES = 64ULL * 1024ULL * 1024ULL;

struct ProviderRuntimeState : public ObjectCacheEntry {
	~ProviderRuntimeState() override;

	static std::string ObjectType() {
		return "duckdb_ai_runtime_state";
	}

	std::string GetObjectType() override {
		return ObjectType();
	}

	optional_idx GetEstimatedCacheMemory() const override {
		return optional_idx {};
	}

	std::mutex usage_mutex;
	std::deque<UsageEvent> usage_events;
	uint64_t next_usage_event_id = 1;
	uint64_t dropped_usage_events = 0;
	UsageTotals usage_totals;

	std::mutex spend_mutex;
	SpendStats spend;

	std::mutex provider_control_mutex;
	std::condition_variable provider_control_cv;
	int64_t active_provider_requests = 0;
	bool has_last_provider_request_start = false;
	std::chrono::steady_clock::time_point last_provider_request_start;
	std::deque<std::pair<std::chrono::steady_clock::time_point, int64_t>> provider_token_window;
	int64_t provider_token_window_tokens = 0;

	std::mutex response_cache_mutex;
	ResponseCacheStats cache_stats;
	uint64_t next_cache_id = 1;
	std::unordered_map<std::string, CachedHttpResponse> response_cache;
	size_t response_cache_bytes = 0;
	//! Least-recently-used cache keys first; entries hold their own iterator for O(1) reordering.
	std::list<std::string> response_cache_order;
	PendingResponses response_cache_pending;

	std::mutex usage_log_mutex;
	std::condition_variable usage_log_cv;
	std::deque<UsageLogJob> usage_log_queue;
	std::thread usage_log_worker;
	bool usage_log_worker_started = false;
	bool usage_log_shutdown = false;
	uint64_t dropped_usage_log_events = 0;
};

ProviderRuntimeState &FallbackRuntimeState() {
	static ProviderRuntimeState state;
	return state;
}

ProviderRuntimeState &RuntimeState(ClientContext &context) {
	return *ObjectCache::GetObjectCache(context).GetOrCreate<ProviderRuntimeState>(ProviderRuntimeState::ObjectType());
}

ProviderRuntimeState &RuntimeState(const CompletionOptions &options) {
	if (options.runtime_state) {
		return *reinterpret_cast<ProviderRuntimeState *>(options.runtime_state);
	}
	return options.client_context ? RuntimeState(*options.client_context) : FallbackRuntimeState();
}

std::string LowerAscii(std::string input) {
	std::transform(input.begin(), input.end(), input.begin(),
	               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return input;
}

CompletionOptions RequestOperationOptions(const CompletionOptions &options) {
	auto result = options;
	if (result.operation_id.empty()) {
		if (result.parent_operation_id.empty()) {
			result.parent_operation_id = result.query_id;
		}
		auto prefix = result.query_id.empty() ? std::string("ai") : result.query_id;
		result.operation_id = prefix + ":op:" + std::to_string(next_operation_id.fetch_add(1));
	}
	return result;
}

CompletionOptions ChildOperationOptions(const CompletionOptions &options) {
	auto result = options;
	if (result.parent_operation_id.empty()) {
		result.parent_operation_id = result.operation_id.empty() ? result.query_id : result.operation_id;
	}
	result.operation_id.clear();
	return RequestOperationOptions(result);
}

std::string NormalizeProviderNameInternal(const std::string &provider_input) {
	auto provider = LowerAscii(provider_input);
	if (provider == "jev") {
		return "typesafe";
	}
	if (provider == "system_one" || provider == "decision") {
		return "systemone";
	}
	if (provider == "xiaomi" || provider == "xiaomi_mimo") {
		return "mimo";
	}
	if (provider == "claude") {
		return "anthropic";
	}
	if (provider == "gcp" || provider == "google" || provider == "google_gemini") {
		return "gemini";
	}
	if (provider == "zhipu") {
		return "zai";
	}
	if (provider == "azure_openai" || provider == "azure-openai") {
		return "azure";
	}
	if (provider == "cloudflare_workers_ai" || provider == "cloudflare-workers-ai" || provider == "workers_ai" ||
	    provider == "workers-ai" || provider == "cloudflare_ai" || provider == "cloudflare-ai") {
		return "cloudflare";
	}
	if (provider == "aws" || provider == "aws_bedrock" || provider == "aws-bedrock" || provider == "amazon_bedrock" ||
	    provider == "amazon-bedrock" || provider == "bedrock_mantle" || provider == "bedrock-mantle") {
		return "bedrock";
	}
	if (provider == "qwen" || provider == "alibaba" || provider == "alibaba_cloud" || provider == "alibaba-cloud" ||
	    provider == "alibaba_model_studio" || provider == "alibaba-model-studio" || provider == "model_studio" ||
	    provider == "model-studio") {
		return "dashscope";
	}
	if (provider == "qianfan" || provider == "baidu" || provider == "baidu_qianfan" || provider == "baidu-qianfan" ||
	    provider == "ernie" || provider == "wenxin") {
		return "qianfan";
	}
	if (provider == "google_vertex" || provider == "google-vertex" || provider == "vertex_ai" ||
	    provider == "vertex-ai" || provider == "gcp_vertex" || provider == "gcp-vertex") {
		return "vertex";
	}
	if (provider == "mosaic" || provider == "mosaic_ai" || provider == "databricks_ai") {
		return "databricks";
	}
	if (provider == "privacy_filter" || provider == "openai_privacy_filter" || provider == "pii_filter" ||
	    provider == "opf") {
		return "openai_privacy_filter";
	}
	if (provider == "openai-compatible" || provider == "openai_compatible" || provider == "local" ||
	    provider == "local_openai" || provider == "local-models" || provider == "local_models") {
		return "openai_compatible";
	}
	if (provider == "llama.cpp" || provider == "llama-cpp" || provider == "llama_cpp" || provider == "llama-server" ||
	    provider == "llama_server") {
		return "llamacpp";
	}
	if (provider == "cohere_ai" || provider == "cohere-ai") {
		return "cohere";
	}
	if (provider == "cerebras_cloud" || provider == "cerebras-cloud") {
		return "cerebras";
	}
	if (provider == "fireworks_ai" || provider == "fireworks-ai") {
		return "fireworks";
	}
	if (provider == "groqcloud" || provider == "groq_cloud" || provider == "groq-cloud") {
		return "groq";
	}
	if (provider == "hf" || provider == "hugging_face" || provider == "hugging-face" || provider == "huggingface_hub" ||
	    provider == "huggingface-hub" || provider == "hf_inference" || provider == "hf-inference") {
		return "huggingface";
	}
	if (provider == "moonshot_ai" || provider == "moonshot-ai" || provider == "kimi" || provider == "kimi_api" ||
	    provider == "kimi-api") {
		return "moonshot";
	}
	if (provider == "nvidia_nim" || provider == "nvidia-nim" || provider == "nim") {
		return "nvidia";
	}
	if (provider == "nebius_ai" || provider == "nebius-ai" || provider == "nebius_token_factory" ||
	    provider == "nebius-token-factory" || provider == "token_factory" || provider == "token-factory") {
		return "nebius";
	}
	if (provider == "pplx") {
		return "perplexity";
	}
	if (provider == "mini_max" || provider == "mini-max") {
		return "minimax";
	}
	if (provider == "poe_api" || provider == "poe-api") {
		return "poe";
	}
	if (provider == "sambanova_ai" || provider == "sambanova-ai" || provider == "samba_nova" ||
	    provider == "samba-nova" || provider == "sambacloud" || provider == "samba_cloud" ||
	    provider == "samba-cloud") {
		return "sambanova";
	}
	if (provider == "silicon_flow" || provider == "silicon-flow") {
		return "siliconflow";
	}
	if (provider == "together_ai" || provider == "together-ai") {
		return "together";
	}
	if (provider == "step" || provider == "stepfun_ai" || provider == "stepfun-ai" || provider == "step_fun" ||
	    provider == "step-fun") {
		return "stepfun";
	}
	if (provider == "tencent" || provider == "tencent_hunyuan" || provider == "tencent-hunyuan") {
		return "hunyuan";
	}
	if (provider == "vercel_ai_gateway" || provider == "vercel-ai-gateway" || provider == "vercel_gateway" ||
	    provider == "vercel-gateway" || provider == "ai_gateway" || provider == "ai-gateway") {
		return "vercel";
	}
	if (provider == "volcano" || provider == "volcano_engine" || provider == "volcano-engine" ||
	    provider == "volcengine_ark" || provider == "volcengine-ark" || provider == "doubao" || provider == "ark") {
		return "volcengine";
	}
	if (provider == "x.ai" || provider == "x-ai" || provider == "grok") {
		return "xai";
	}
	return provider;
}

std::string GetEnv(const std::string &name) {
	const char *value = std::getenv(name.c_str());
	return value ? std::string(value) : std::string();
}

bool EnvFlagEnabled(const std::string &name) {
	auto value = LowerAscii(GetEnv(name));
	return value == "1" || value == "true" || value == "yes" || value == "on";
}

bool TryReadEnvFlag(const std::string &name, bool &target) {
	auto value = LowerAscii(GetEnv(name));
	if (value.empty()) {
		return false;
	}
	if (value == "1" || value == "true" || value == "yes" || value == "on") {
		target = true;
		return true;
	}
	if (value == "0" || value == "false" || value == "no" || value == "off") {
		target = false;
		return true;
	}
	throw InvalidInputException("%s must be a boolean", name);
}

bool TryReadEnvInt64(const std::string &name, int64_t &target, int64_t min_value, int64_t max_value) {
	auto configured = GetEnv(name);
	if (configured.empty()) {
		return false;
	}
	try {
		size_t parsed = 0;
		auto value = std::stoll(configured, &parsed);
		if (parsed != configured.size()) {
			throw std::invalid_argument("trailing characters");
		}
		if (value < min_value || value > max_value) {
			throw InvalidInputException("%s must be between %lld and %lld", name, static_cast<long long>(min_value),
			                            static_cast<long long>(max_value));
		}
		target = value;
		return true;
	} catch (InvalidInputException &) {
		throw;
	} catch (...) {
		throw InvalidInputException("%s must be an integer between %lld and %lld", name,
		                            static_cast<long long>(min_value), static_cast<long long>(max_value));
	}
}

bool TryReadEnvDouble(const std::string &name, double &target, double min_value, double max_value) {
	auto configured = GetEnv(name);
	if (configured.empty()) {
		return false;
	}
	try {
		double value = 0;
		if (!TryDoubleCast<double>(configured.c_str(), configured.size(), value, false)) {
			throw std::invalid_argument("not a number");
		}
		if (!std::isfinite(value) || value < min_value || value > max_value) {
			throw InvalidInputException("%s must be between %.0f and %.0f", name, min_value, max_value);
		}
		target = value;
		return true;
	} catch (InvalidInputException &) {
		throw;
	} catch (...) {
		throw InvalidInputException("%s must be a number between %.0f and %.0f", name, min_value, max_value);
	}
}

std::string TrimTrailingSlash(std::string value) {
	while (value.size() > 1 && value.back() == '/') {
		value.pop_back();
	}
	return value;
}

std::string TrimAscii(const std::string &value) {
	size_t start = 0;
	while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start]))) {
		start++;
	}
	size_t end = value.size();
	while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1]))) {
		end--;
	}
	return value.substr(start, end - start);
}

std::string UrlHost(const std::string &url) {
	auto scheme_end = url.find("://");
	if (scheme_end == std::string::npos) {
		throw InvalidInputException("AI provider URL must include a scheme: %s", url);
	}
	auto scheme = LowerAscii(url.substr(0, scheme_end));
	if (scheme != "http" && scheme != "https") {
		throw InvalidInputException("AI provider URL scheme must be http or https");
	}
	for (auto c : url) {
		auto value = static_cast<unsigned char>(c);
		if (value <= 0x20 || value == 0x7f || c == '\\') {
			throw InvalidInputException("AI provider URL contains prohibited characters");
		}
	}
	auto host_start = scheme_end + 3;
	auto path_start = url.find_first_of("/?#", host_start);
	auto authority =
	    url.substr(host_start, path_start == std::string::npos ? std::string::npos : path_start - host_start);
	auto at_pos = authority.rfind('@');
	if (at_pos != std::string::npos) {
		throw InvalidInputException("AI provider URL must not include credentials");
	}
	if (authority.empty()) {
		throw InvalidInputException("AI provider URL must include a host: %s", url);
	}
	if (authority.front() == '[') {
		auto bracket_end = authority.find(']');
		if (bracket_end == std::string::npos) {
			throw InvalidInputException("AI provider URL has an invalid IPv6 host: %s", url);
		}
		auto remainder = authority.substr(bracket_end + 1);
		if (!remainder.empty() && remainder.front() != ':') {
			throw InvalidInputException("AI provider URL has an invalid IPv6 authority: %s", url);
		}
		return LowerAscii(authority.substr(1, bracket_end - 1));
	}
	auto colon_pos = authority.rfind(':');
	if (colon_pos != std::string::npos && authority.find(':') != colon_pos) {
		throw InvalidInputException("AI provider URL must bracket IPv6 hosts: %s", url);
	}
	auto host = colon_pos == std::string::npos ? authority : authority.substr(0, colon_pos);
	if (host.empty()) {
		throw InvalidInputException("AI provider URL must include a host: %s", url);
	}
	return LowerAscii(host);
}

bool HostMatchesAllowedPattern(const std::string &host, const std::string &pattern) {
	if (pattern.empty()) {
		return false;
	}
	if (pattern == "*") {
		return true;
	}
	if (pattern.size() > 2 && pattern[0] == '*' && pattern[1] == '.') {
		auto suffix = pattern.substr(1);
		return host.size() > suffix.size() && host.compare(host.size() - suffix.size(), suffix.size(), suffix) == 0;
	}
	return host == pattern;
}

std::string NormalizeAllowedHostPattern(std::string token) {
	token = LowerAscii(std::move(token));
	if (token == "*" || (token.size() > 2 && token[0] == '*' && token[1] == '.')) {
		return token;
	}
	if (token.find("://") != std::string::npos) {
		return UrlHost(token);
	}
	auto slash = token.find('/');
	if (slash != std::string::npos) {
		token = token.substr(0, slash);
	}
	if (!token.empty() && token.front() == '[') {
		auto bracket_end = token.find(']');
		if (bracket_end != std::string::npos) {
			return token.substr(1, bracket_end - 1);
		}
	}
	auto colon = token.find(':');
	if (colon != std::string::npos && token.find(':', colon + 1) == std::string::npos) {
		token = token.substr(0, colon);
	}
	return token;
}

std::vector<std::string> SplitCommaList(const std::string &input) {
	std::vector<std::string> values;
	size_t pos = 0;
	while (pos <= input.size()) {
		auto comma = input.find(',', pos);
		auto token = TrimAscii(input.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
		if (!token.empty()) {
			values.push_back(NormalizeAllowedHostPattern(std::move(token)));
		}
		if (comma == std::string::npos) {
			break;
		}
		pos = comma + 1;
	}
	return values;
}

std::string AllowedHosts(const CompletionOptions &options) {
	if (!options.allowed_hosts.empty()) {
		return options.allowed_hosts;
	}
	return GetEnv("DUCKDB_AI_ALLOWED_HOSTS");
}

//! An empty list allows every host.
bool HostAllowedByList(const std::string &host, const std::string &allowed_hosts) {
	auto patterns = SplitCommaList(allowed_hosts);
	if (patterns.empty()) {
		return true;
	}
	for (auto &pattern : patterns) {
		if (HostMatchesAllowedPattern(host, pattern)) {
			return true;
		}
	}
	return false;
}

//! Honor the same switch that blocks httpfs, COPY and file readers, including its allowed_directories and
//! allowed_paths exceptions.
void EnforceExternalAccess(const std::string &url, const std::string &host, const CompletionOptions &options) {
	if (!options.client_context) {
		return;
	}
	auto &config = DBConfig::GetConfig(*options.client_context);
	if (Settings::Get<EnableExternalAccessSetting>(config) || config.CanAccessFile(url, FileType::FILE_TYPE_REGULAR)) {
		return;
	}
	throw PermissionException("AI provider request to \"%s\" is disabled because enable_external_access is false. "
	                          "Add the endpoint to allowed_directories or allowed_paths to permit it.",
	                          host);
}

void EnforceAllowedHost(const std::string &url, const CompletionOptions &options) {
	auto host = UrlHost(url);
	// Every outbound request passes through here.
	EnforceExternalAccess(url, host, options);
	if (!HostAllowedByList(host, AllowedHosts(options))) {
		throw InvalidInputException("AI provider host \"%s\" is not allowed by duckdb_ai_allowed_hosts", host);
	}
	// The environment allowlist belongs to whoever started the process. A session can narrow it with
	// duckdb_ai_allowed_hosts but never widen it, so it holds for remote clients of a shared server.
	if (!HostAllowedByList(host, GetEnv("DUCKDB_AI_ALLOWED_HOSTS"))) {
		throw InvalidInputException(
		    "AI provider host \"%s\" is not allowed by the DUCKDB_AI_ALLOWED_HOSTS environment variable", host);
	}
}

void EnsureCurlGlobalInit() {
	std::call_once(curl_global_init_once, []() { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

struct CurlShareLocks {
	// libcurl may lock different data classes independently (and could nest them), so use one
	// mutex per curl_lock_data value instead of a single non-recursive mutex for everything.
	std::mutex mutexes[CURL_LOCK_DATA_LAST];

	std::mutex &MutexFor(curl_lock_data data) {
		auto index = static_cast<size_t>(data);
		if (index >= CURL_LOCK_DATA_LAST) {
			index = 0;
		}
		return mutexes[index];
	}
};

// libcurl pairs these callbacks itself, so the lock deliberately outlives CurlShareLock.
void CurlShareLock(CURL *, curl_lock_data data, curl_lock_access, void *userptr) DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
	reinterpret_cast<CurlShareLocks *>(userptr)->MutexFor(data).lock();
}

void CurlShareUnlock(CURL *, curl_lock_data data, void *userptr) DUCKDB_NO_THREAD_SAFETY_ANALYSIS {
	reinterpret_cast<CurlShareLocks *>(userptr)->MutexFor(data).unlock();
}

struct CurlShareHandle {
	CurlShareHandle() {
		EnsureCurlGlobalInit();
		handle = curl_share_init();
		if (!handle) {
			throw IOException("Could not initialize libcurl share handle for AI requests");
		}
		if (curl_share_setopt(handle, CURLSHOPT_LOCKFUNC, CurlShareLock) != CURLSHE_OK ||
		    curl_share_setopt(handle, CURLSHOPT_UNLOCKFUNC, CurlShareUnlock) != CURLSHE_OK ||
		    curl_share_setopt(handle, CURLSHOPT_USERDATA, &locks) != CURLSHE_OK ||
		    curl_share_setopt(handle, CURLSHOPT_SHARE, CURL_LOCK_DATA_CONNECT) != CURLSHE_OK ||
		    curl_share_setopt(handle, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS) != CURLSHE_OK ||
		    curl_share_setopt(handle, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION) != CURLSHE_OK) {
			curl_share_cleanup(handle);
			handle = nullptr;
			throw IOException("Could not configure libcurl connection sharing for AI requests");
		}
	}

	~CurlShareHandle() {
		if (handle) {
			curl_share_cleanup(handle);
		}
	}

	CURLSH *handle;
	CurlShareLocks locks;
};

CURLSH *SharedCurlHandle() {
	static CurlShareHandle share;
	return share.handle;
}

struct CurlEasyHandle {
	CurlEasyHandle() {
		EnsureCurlGlobalInit();
		handle = curl_easy_init();
		if (!handle) {
			throw IOException("Could not initialize libcurl for AI request");
		}
	}

	~CurlEasyHandle() {
		if (handle) {
			curl_easy_cleanup(handle);
		}
	}

	CURL *handle;
};

CURL *ThreadLocalCurlHandle() {
	thread_local CurlEasyHandle handle;
	curl_easy_reset(handle.handle);
	return handle.handle;
}

std::string CurlCaBundlePath() {
	auto ca_bundle = GetEnv("CURL_CA_BUNDLE");
	if (ca_bundle.empty()) {
		ca_bundle = GetEnv("SSL_CERT_FILE");
	}
	if (!ca_bundle.empty()) {
		return ca_bundle;
	}

#ifndef _WIN32
	static const std::vector<std::string> system_ca_bundles {
	    "/etc/ssl/certs/ca-certificates.crt",                // Debian, Ubuntu, Alpine
	    "/etc/pki/tls/certs/ca-bundle.crt",                  // Fedora, RHEL
	    "/etc/ssl/ca-bundle.pem",                            // openSUSE
	    "/etc/pki/tls/cacert.pem",                           // OpenELEC
	    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", // CentOS, RHEL
	    "/etc/ssl/cert.pem",                                 // macOS
	};
	for (auto &path : system_ca_bundles) {
		std::ifstream ca_bundle_file(path);
		if (ca_bundle_file.good()) {
			return path;
		}
	}
#endif

	return "";
}

void ConfigureCurlTrustStore(CURL *curl) {
	auto ca_bundle = CurlCaBundlePath();
	if (!ca_bundle.empty()) {
		curl_easy_setopt(curl, CURLOPT_CAINFO, ca_bundle.c_str());
	}
	auto ca_path = GetEnv("SSL_CERT_DIR");
	if (!ca_path.empty()) {
		curl_easy_setopt(curl, CURLOPT_CAPATH, ca_path.c_str());
	}
}

bool EndsWith(const std::string &value, const std::string &suffix) {
	return value.size() >= suffix.size() && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool IsDecisionProtocol(const std::string &protocol) {
	return protocol == "typesafe_jev" || protocol == "systemone" || protocol == "cloudflare_decision" ||
	       protocol == "perplexity_decisions" || protocol == "openai_decisions" || protocol == "gemini_decisions";
}

bool StartsWith(const std::string &value, const std::string &prefix) {
	return value.size() >= prefix.size() && value.compare(0, prefix.size(), prefix) == 0;
}

bool HasHttpScheme(const std::string &value) {
	auto lower_value = LowerAscii(value);
	return StartsWith(lower_value, "https://") || StartsWith(lower_value, "http://");
}

std::string AzureOpenAIBaseUrl(std::string value) {
	value = TrimTrailingSlash(std::move(value));
	if (value.empty() || EndsWith(value, "/openai/v1")) {
		return value;
	}
	return value + "/openai/v1";
}

std::string DatabricksBaseUrl(std::string value) {
	value = TrimTrailingSlash(std::move(value));
	if (value.empty()) {
		return value;
	}
	if (!HasHttpScheme(value)) {
		value = "https://" + value;
	}
	if (EndsWith(value, "/serving-endpoints") || EndsWith(value, "/ai-gateway/mlflow/v1") ||
	    EndsWith(value, "/chat/completions")) {
		return value;
	}
	return value + "/serving-endpoints";
}

std::string SnowflakeCortexBaseUrl(std::string value) {
	value = TrimTrailingSlash(std::move(value));
	if (value.empty()) {
		return value;
	}
	if (!HasHttpScheme(value)) {
		value = "https://" + value;
	}
	if (EndsWith(value, "/api/v2/cortex/v1") || EndsWith(value, "/chat/completions")) {
		return value;
	}
	return value + "/api/v2/cortex/v1";
}

std::string SnowflakeAccountBaseUrl(std::string account) {
	account = TrimTrailingSlash(std::move(account));
	if (account.empty()) {
		return account;
	}
	if (HasHttpScheme(account) || account.find(".snowflakecomputing.") != std::string::npos) {
		return SnowflakeCortexBaseUrl(account);
	}
	return SnowflakeCortexBaseUrl(account + ".snowflakecomputing.com");
}

std::string BedrockBaseUrl(std::string value) {
	value = TrimTrailingSlash(std::move(value));
	if (value.empty()) {
		return value;
	}
	if (!HasHttpScheme(value)) {
		auto looks_like_region = value.find('.') == std::string::npos && value.find('/') == std::string::npos;
		if (looks_like_region) {
			return "https://bedrock-mantle." + value + ".api.aws/v1";
		}
		value = "https://" + value;
	}
	if (EndsWith(value, "/v1") || EndsWith(value, "/chat/completions")) {
		return value;
	}
	return value + "/v1";
}

std::string CloudflareWorkersAiBaseUrl(std::string value) {
	value = TrimTrailingSlash(std::move(value));
	if (value.empty()) {
		return value;
	}
	if (!HasHttpScheme(value)) {
		auto looks_like_account_id = value.find('.') == std::string::npos && value.find('/') == std::string::npos;
		if (looks_like_account_id) {
			return "https://api.cloudflare.com/client/v4/accounts/" + value + "/ai/v1";
		}
		value = "https://" + value;
	}
	if (EndsWith(value, "/ai/v1") || EndsWith(value, "/chat/completions") || EndsWith(value, "/embeddings")) {
		return value;
	}
	if (value.find("/accounts/") != std::string::npos) {
		return value + "/ai/v1";
	}
	return value;
}

std::string DashScopeBaseUrl(std::string value) {
	value = TrimTrailingSlash(std::move(value));
	if (value.empty()) {
		return value;
	}
	if (!HasHttpScheme(value)) {
		value = "https://" + value;
	}
	if (EndsWith(value, "/compatible-mode/v1") || EndsWith(value, "/chat/completions") ||
	    EndsWith(value, "/embeddings")) {
		return value;
	}
	return value + "/compatible-mode/v1";
}

std::string VertexBaseUrl(std::string value) {
	value = TrimTrailingSlash(std::move(value));
	if (value.empty()) {
		return value;
	}
	if (!HasHttpScheme(value)) {
		value = "https://" + value;
	}
	if (EndsWith(value, "/endpoints/openapi") || EndsWith(value, "/chat/completions")) {
		return value;
	}
	return value + "/endpoints/openapi";
}

std::string VertexProjectBaseUrl(const std::string &project, const std::string &location) {
	if (project.empty()) {
		return "";
	}
	auto resolved_location = location.empty() ? "global" : location;
	return "https://aiplatform.googleapis.com/v1/projects/" + project + "/locations/" + resolved_location +
	       "/endpoints/openapi";
}

std::string NormalizeBaseUrlForProvider(const std::string &provider, const std::string &base_url) {
	if (provider == "azure") {
		return AzureOpenAIBaseUrl(base_url);
	}
	if (provider == "bedrock") {
		return BedrockBaseUrl(base_url);
	}
	if (provider == "cloudflare") {
		return CloudflareWorkersAiBaseUrl(base_url);
	}
	if (provider == "dashscope") {
		return DashScopeBaseUrl(base_url);
	}
	if (provider == "databricks") {
		return DatabricksBaseUrl(base_url);
	}
	if (provider == "snowflake") {
		return SnowflakeCortexBaseUrl(base_url);
	}
	if (provider == "vertex") {
		return VertexBaseUrl(base_url);
	}
	return TrimTrailingSlash(base_url);
}

std::string CurrentTimestamp() {
	// All usage rows in the same UTC second have the same timestamp. Formatting it
	// per input serializes workers on locale access for large embedding batches.
	auto seconds = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
	static thread_local std::time_t last_second = 0;
	static thread_local char formatted[32] = {};
	if (!formatted[0] || last_second != seconds) {
		std::tm tm_value {};
#if defined(_WIN32)
		gmtime_s(&tm_value, &seconds);
#else
		gmtime_r(&seconds, &tm_value);
#endif
		std::strftime(formatted, sizeof(formatted), "%Y-%m-%dT%H:%M:%SZ", &tm_value);
		last_second = seconds;
	}
	return formatted;
}

std::string JsonEscape(const std::string &input) {
	return detail::EscapeJsonString(input, true);
}

std::string JsonDouble(double input) {
	std::ostringstream out;
	out.imbue(std::locale::classic());
	out << std::setprecision(15) << input;
	return out.str();
}

std::string JsonDoubleExact(double input) {
	std::ostringstream out;
	out.imbue(std::locale::classic());
	out << std::setprecision(std::numeric_limits<double>::max_digits10) << input;
	return out.str();
}

uint64_t StableHash(const std::string &input);

std::string ExtensionUserAgent() {
#ifdef EXT_VERSION_AI
	return std::string("duckdb-ai/") + EXT_VERSION_AI;
#else
	return "duckdb-ai/dev";
#endif
}

bool HasEstimatedCost(double estimated_cost_usd) {
	return estimated_cost_usd >= 0 && std::isfinite(estimated_cost_usd);
}

const std::vector<ModelPrice> &BuiltinModelPrices() {
	static const std::vector<ModelPrice> prices {
	    {"typesafe", "jev-latest", "completion", 0.042, 0.00, "https://docs.typesafe.ai/models.md",
	     "decision model input tokens only", "2026-12-12", true},
	    {"typesafe", "jev-preview", "completion", 0.042, 0.00, "https://docs.typesafe.ai/models.md",
	     "decision model input tokens only", "2026-12-12", true},
	    {"typesafe", "jev-1.14.0", "completion", 0.042, 0.00, "https://docs.typesafe.ai/models.md",
	     "decision model input tokens only", "2026-12-12", true},
	    {"typesafe", "jev-1.13.0", "completion", 0.042, 0.00, "https://docs.typesafe.ai/models.md",
	     "decision model input tokens only", "2026-12-12", true},
	    {"cloudflare", "clef", "completion", 0.24, 0.00,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "decision model input tokens only",
	     "2026-12-12", true},
	    {"cloudflare", "clef-2", "completion", 0.24, 0.00,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "decision model input tokens only",
	     "2026-12-12", true},
	    {"cloudflare", "clef-omni", "completion", 0.15, 0.00,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "decision model input tokens only",
	     "2026-12-12", true},
	    {"cloudflare", "clef-flash", "completion", 0.038, 0.00,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "decision model input tokens only",
	     "2026-12-12", true},
	    {"perplexity", "pplx-decider-v1.3", "completion", 0.02, 0.00,
	     "https://docs.perplexity.ai/docs/decisions/decisions", "decision model input tokens only", "2026-12-12", true},
	    {"perplexity", "pplx-decider-v1.2", "completion", 0.02, 0.00,
	     "https://docs.perplexity.ai/docs/decisions/decisions", "decision model input tokens only", "2026-12-12", true},
	    {"perplexity", "pplx-decider-latest", "completion", 0.02, 0.00,
	     "https://docs.perplexity.ai/docs/decisions/decisions", "decision model input tokens only", "2026-12-12", true},
	    {"perplexity", "pplx-decider-flash-v1.3", "completion", 0.01, 0.00,
	     "https://docs.perplexity.ai/docs/decisions/decisions", "decision model input tokens only", "2026-12-12", true},
	    {"perplexity", "pplx-decider-flash-v1.2", "completion", 0.01, 0.00,
	     "https://docs.perplexity.ai/docs/decisions/decisions", "decision model input tokens only", "2026-12-12", true},
	    {"perplexity", "pplx-decider-flash-latest", "completion", 0.01, 0.00,
	     "https://docs.perplexity.ai/docs/decisions/decisions", "decision model input tokens only", "2026-12-12", true},
	    {"perplexity", "pplx-decider-v1.1-27b", "completion", 0.02, 0.00,
	     "https://docs.perplexity.ai/docs/decisions/decisions", "decision model input tokens only", "2026-12-12", true},
	    {"perplexity", "pplx-decider-v1-27b", "completion", 0.02, 0.00,
	     "https://docs.perplexity.ai/docs/decisions/decisions", "decision model input tokens only", "2026-12-12", true},
	    {"cloudflare", "@cf/meta/llama-3.2-1b-instruct", "completion", 0.027, 0.201,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-3.2-3b-instruct", "completion", 0.051, 0.335,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-3.1-8b-instruct-fp8-fast", "completion", 0.045, 0.384,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-3.2-11b-vision-instruct", "completion", 0.049, 0.676,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-3.1-70b-instruct-fp8-fast", "completion", 0.293, 2.253,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-3.3-70b-instruct-fp8-fast", "completion", 0.293, 2.253,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/deepseek-ai/deepseek-r1-distill-qwen-32b", "completion", 0.497, 4.881,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/deepseek-ai/deepseek-v4-flash-0731", "completion", 0.440, 1.320,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/deepseek-ai/deepseek-v4.1-flash-1017", "completion", 0.300, 1.200,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/deepseek-ai/deepseek-v4-pro-0813", "completion", 1.320, 3.960,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/mistral/mistral-7b-instruct-v0.1", "completion", 0.110, 0.190,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/mistralai/mistral-small-3.1-24b-instruct", "completion", 0.351, 0.555,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-3.1-8b-instruct", "completion", 0.282, 0.827,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-3.1-8b-instruct-fp8", "completion", 0.152, 0.287,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-3.1-8b-instruct-awq", "completion", 0.123, 0.266,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-3-8b-instruct", "completion", 0.282, 0.827,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-3-8b-instruct-awq", "completion", 0.123, 0.266,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-2-7b-chat-fp16", "completion", 0.556, 6.667,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/meta/llama-4-scout-17b-16e-instruct", "completion", 0.270, 0.850,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/google/gemma-3-12b-it", "completion", 0.345, 0.556,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/qwen/qwq-32b", "completion", 0.660, 1.000,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/qwen/qwen2.5-coder-32b-instruct", "completion", 0.660, 1.000,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/qwen/qwen3-30b-a3b-fp8", "completion", 0.051, 0.335,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/qwen/qwen3.8-27b", "completion", 0.450, 3.200,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/openai/gpt-oss-120b", "completion", 0.350, 0.750,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/openai/gpt-oss-20b", "completion", 0.200, 0.300,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/aisingapore/gemma-sea-lion-v4-27b-it", "completion", 0.351, 0.555,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/ibm-granite/granite-4.0-h-micro", "completion", 0.017, 0.112,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/zai-org/glm-4.7-flash", "completion", 0.060, 0.400,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/zai-org/glm-5.2", "completion", 1.400, 4.400,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/zai-org/glm-5.3", "completion", 1.400, 4.400,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/zai-org/glm-5.3-flash", "completion", 0.150, 0.500,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/nvidia/nemotron-3-120b-a12b", "completion", 0.500, 1.500,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/moonshotai/kimi-k2.5", "completion", 0.600, 3.000,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/moonshotai/kimi-k2.6", "completion", 0.950, 4.000,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/moonshotai/kimi-k2.7-code", "completion", 0.950, 4.000,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/google/gemma-4-26b-a4b-it", "completion", 0.100, 0.300,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/thinkingmachines/inkling-2-small", "completion", 0.300, 1.000,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/baai/bge-small-en-v1.5", "embedding", 0.020, -1,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/baai/bge-base-en-v1.5", "embedding", 0.067, -1,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/baai/bge-large-en-v1.5", "embedding", 0.204, -1,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/baai/bge-m3", "embedding", 0.012, -1,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/pfnet/plamo-embedding-1b", "embedding", 0.019, -1,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/qwen/qwen3-embedding-0.6b", "embedding", 0.012, -1,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "@cf/google/embeddinggemma-2", "embedding", 0.0017, -1,
	     "https://developers.cloudflare.com/workers-ai/platform/pricing/", "Workers AI standard token rates",
	     "2026-12-12"},
	    {"cloudflare", "clairic", "fields", 0.24, 0, "https://developers.cloudflare.com/workers-ai/models/clairic/",
	     "typed fields via native decisions API", "2026-12-12"},
	    {"cloudflare", "clairic-flash", "fields", 0.10, 0,
	     "https://developers.cloudflare.com/workers-ai/models/clairic-flash/", "typed fields via native decisions API",
	     "2026-12-12"},
	    {"gemini", "gemini-decision-1", "decision", 0.10, 0,
	     "https://aistudio.google.com/docs/models/gemini-decision-1", "decision input tokens only", "2026-12-13", true},
	    {"openai", "gpt-6-luna", "decision", 0.10, 0, "https://developers.openai.com/api/docs/guides/decisions",
	     "decision input tokens only up to 272K", "2026-12-12", true},
	    {"openai", "gpt-6.3-astra", "completion", 8.00, 40.00, "https://developers.openai.com/api/docs/pricing",
	     "standard text pricing up to 272K input tokens", "2026-12-12"},
	    {"openai", "gpt-6.2-astra", "completion", 8.00, 40.00, "https://developers.openai.com/api/docs/pricing",
	     "standard text pricing up to 272K input tokens", "2026-12-12"},
	    {"openai", "gpt-6.2-sol", "completion", 2.00, 10.00, "https://developers.openai.com/api/docs/pricing",
	     "standard text pricing up to 272K input tokens", "2026-12-12"},
	    {"openai", "gpt-6.1-terra", "completion", 1.00, 5.00, "https://developers.openai.com/api/docs/pricing",
	     "standard text pricing up to 272K input tokens", "2026-12-12"},
	    {"openai", "gpt-6-astra", "completion", 10.00, 50.00,
	     "https://developers.openai.com/api/docs/models/gpt-6-astra", "standard text pricing up to 272K input tokens",
	     "2026-09-30"},
	    {"openai", "gpt-6.1-sol", "completion", 2.00, 10.00,
	     "https://developers.openai.com/api/docs/models/gpt-6.1-sol", "standard text pricing up to 272K input tokens",
	     "2026-09-30"},
	    {"openai", "gpt-6-sol", "completion", 2.00, 10.00, "https://developers.openai.com/api/docs/models/gpt-6-sol",
	     "standard text pricing up to 272K input tokens", "2026-09-30"},
	    {"openai", "gpt-6-luna", "completion", 0.10, 0.50, "https://developers.openai.com/api/docs/models/gpt-6-luna",
	     "standard text pricing up to 272K input tokens", "2026-09-30"},
	    {"openai", "gpt-5.6", "completion", 5.00, 30.00, "https://developers.openai.com/api/docs/pricing",
	     "standard text token pricing; alias routes to gpt-5.6-sol", "2026-12-12"},
	    {"openai", "gpt-5.6-sol", "completion", 5.00, 30.00, "https://developers.openai.com/api/docs/pricing",
	     "standard text token pricing", "2026-12-12"},
	    {"openai", "gpt-5.6-terra", "completion", 2.00, 12.00, "https://developers.openai.com/api/docs/pricing",
	     "standard text token pricing", "2026-07-30"},
	    {"openai", "gpt-5.6-luna", "completion", 0.20, 1.20, "https://developers.openai.com/api/docs/pricing",
	     "standard text token pricing", "2026-07-30"},
	    {"openai", "gpt-5.5", "completion", 5.00, 30.00, "https://developers.openai.com/api/docs/pricing",
	     "standard text token pricing for <272K context length", "2026-07-07"},
	    {"openai", "gpt-5.4", "completion", 2.50, 15.00, "https://developers.openai.com/api/docs/pricing",
	     "standard text token pricing", "2026-06-30"},
	    {"openai", "gpt-5.4-mini", "completion", 0.75, 4.50,
	     "https://developers.openai.com/api/docs/models/gpt-5.4-mini", "standard text token pricing", "2026-06-30"},
	    {"openai", "gpt-5.4-nano", "completion", 0.20, 1.25, "https://developers.openai.com/api/docs/pricing",
	     "standard text token pricing", "2026-06-30"},
	    {"openai", "text-embedding-3-large", "embedding", 0.13, -1, "https://developers.openai.com/api/docs/pricing",
	     "embedding input tokens only", "2026-12-12"},
	    {"openai", "text-embedding-3-small", "embedding", 0.02, -1,
	     "https://developers.openai.com/api/docs/models/text-embedding-3-small", "embedding input tokens only",
	     "2026-06-30"},
	    {"anthropic", "claude-fable-5-1", "completion", 10.00, 50.00,
	     "https://platform.claude.com/docs/en/models/fable-5-1/overview", "standard text token pricing", "2026-09-30"},
	    {"anthropic", "claude-fable-5-2", "completion", 8.00, 40.00,
	     "https://platform.claude.com/docs/en/models/fable-5-2/overview", "standard text token pricing", "2026-12-12"},
	    {"anthropic", "claude-opus-5-5", "completion", 4.00, 20.00,
	     "https://platform.claude.com/docs/en/models/opus-5-5/overview", "standard text token pricing", "2026-09-30"},
	    {"anthropic", "claude-sonnet-5-5", "completion", 2.00, 10.00,
	     "https://platform.claude.com/docs/en/models/sonnet-5-5/overview", "standard text token pricing", "2026-09-30"},
	    {"anthropic", "claude-haiku-5-5", "completion", 0.10, 0.50,
	     "https://platform.claude.com/docs/en/about-claude/pricing",
	     "standard text token pricing for prompts up to 100K tokens", "2026-10-08"},
	    {"anthropic", "claude-haiku-4-5", "completion", 1.00, 5.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-08-21"},
	    {"anthropic", "claude-sonnet-5", "completion", 2.00, 10.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-08-28"},
	    {"anthropic", "claude-sonnet-4-5", "completion", 3.00, 15.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-08-21"},
	    {"gemini", "gemini-3.5-flash", "completion", 1.50, 9.00, "https://ai.google.dev/gemini-api/docs/pricing",
	     "standard text token pricing", "2026-07-08"},
	    {"gemini", "gemini-3.6-flash", "completion", 1.50, 7.50, "https://ai.google.dev/gemini-api/docs/pricing",
	     "standard text token pricing starting 2027-01-01", "2026-08-21"},
	    {"gemini", "gemini-3.7-flash", "completion", 1.50, 7.50, "https://ai.google.dev/gemini-api/docs/pricing",
	     "standard text token pricing starting 2027-01-01", "2026-08-21"},
	    {"gemini", "gemini-3.8-flash", "completion", 1.50, 7.50, "https://ai.google.dev/gemini-api/docs/pricing",
	     "standard text token pricing starting 2027-01-01", "2026-10-08"},
	    {"gemini", "gemini-4-hydrogen", "completion", 1.50, 7.50, "https://ai.google.dev/gemini-api/docs/pricing",
	     "standard text token pricing", "2026-12-12"},
	    {"gemini", "gemini-4-carbon", "completion", 4.00, 20.00, "https://ai.google.dev/gemini-api/docs/pricing",
	     "standard text token pricing", "2026-12-12"},
	    {"gemini", "gemini-4-neon", "completion", 3.00, 15.00, "https://ai.google.dev/gemini-api/docs/pricing",
	     "standard text token pricing", "2026-12-12"},
	    {"gemini", "gemini-embedding-2", "embedding", 0.20, -1, "https://ai.google.dev/gemini-api/docs/pricing",
	     "standard text embedding input tokens only", "2026-07-17"},
	    {"anthropic", "claude-mythos-5-2", "completion", 8.00, 40.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "limited availability, standard text rates",
	     "2026-12-12"},
	    {"gemini", "gemini-4-argon", "completion", 4.00, 20.00, "https://ai.google.dev/gemini-api/docs/pricing",
	     "deprecated, routes to Carbon from 2026-12-15", "2026-12-12"},
	    {"minimax", "MiniMax-M4", "completion", 0.80, 3.10, "https://platform.minimax.io/docs/guides/pricing-paygo",
	     "standard text pricing", "2026-12-12"},
	    {"minimax", "MiniMax-M3.1-Flash", "completion", 0.15, 0.60,
	     "https://platform.minimax.io/docs/guides/pricing-paygo", "standard text pricing", "2026-12-12"},
	    {"mistral", "mistral-large-4", "completion", 0.7, 2.1, "https://docs.mistral.ai/models/mistral-large-4-0",
	     "standard text pricing", "2026-12-12"},
	    {"mistral", "mistral-large-4-0", "completion", 0.7, 2.1, "https://docs.mistral.ai/models/mistral-large-4-0",
	     "standard text pricing", "2026-12-12"},
	    {"mistral", "mistral-small-2603", "completion", 0.15, 0.6,
	     "https://docs.mistral.ai/models/mistral-small-4-0-26-03", "standard text pricing", "2026-12-12"},
	    {"mistral", "zai-glm-5-4", "completion", 1.4, 4.4, "https://docs.mistral.ai/models/zai-glm-5-4",
	     "standard text pricing", "2026-12-12"},
	    {"mistral", "zai-glm-5-3", "completion", 1.4, 4.4, "https://docs.mistral.ai/models/zai-glm-5-3",
	     "standard text pricing", "2026-12-12"},
	    {"mistral", "zai-glm-5", "completion", 1.4, 4.4, "https://docs.mistral.ai/models/zai-glm-5-3",
	     "standard text pricing", "2026-12-12"},
	    {"mistral", "zai-glm-latest", "completion", 1.4, 4.4, "https://docs.mistral.ai/models/zai-glm-5-3",
	     "standard text pricing", "2026-12-12"},
	    {"mistral", "zai-glm-5-3-flash", "completion", 0.15, 0.5, "https://docs.mistral.ai/models/zai-glm-5-3-flash",
	     "standard text pricing", "2026-12-12"},
	    {"mistral", "deepseek-v4-1-flash-1017", "completion", 0.3, 1.2,
	     "https://docs.mistral.ai/models/deepseek-v4-flash-1017", "standard text pricing", "2026-12-12"},
	    {"mistral", "mistral-small-latest", "completion", 0.15, 0.60, "https://mistral.ai/pricing/api/",
	     "standard text token pricing", "2026-07-08"},
	    {"mistral", "mistral-large-latest", "completion", 0.70, 2.10,
	     "https://docs.mistral.ai/models/mistral-large-4-0", "standard text token pricing", "2026-12-12"},
	    {"mistral", "mistral-embed", "embedding", 0.10, -1, "https://mistral.ai/pricing/",
	     "embedding input tokens only", "2026-06-30"},
	    {"deepseek", "deepseek-flash", "completion", 0.30, 1.20, "https://api-docs.deepseek.com/quick_start/pricing",
	     "peak-hour cache-miss pricing; off-peak rates are 50% lower", "2026-10-08"},
	    {"deepseek", "deepseek-v4-pro", "completion", 1.32, 3.96, "https://api-docs.deepseek.com/quick_start/pricing",
	     "peak-hour cache-miss pricing; off-peak rates are 50% lower", "2026-12-12"},
	    {"deepseek", "deepseek-v4-flash", "completion", 0.30, 1.20, "https://api-docs.deepseek.com/updates",
	     "retired ID routed to deepseek-flash; peak-hour cache-miss pricing", "2026-10-08"},
	    {"zai", "glm-5.4", "completion", 1.4, 4.4, "https://docs.z.ai/guides/overview/pricing",
	     "standard text pricing, uncached input", "2026-12-12"},
	    {"zai", "glm-5.3", "completion", 1.4, 4.4, "https://docs.z.ai/guides/overview/pricing",
	     "standard text pricing, uncached input", "2026-12-12"},
	    {"zai", "glm-5.3-flash", "completion", 0.15, 0.50, "https://docs.z.ai/guides/overview/pricing",
	     "standard text pricing, uncached input", "2026-12-12"},
	    {"zai", "glm-5.3-flashx", "completion", 0.37, 1.25, "https://docs.z.ai/guides/overview/pricing",
	     "standard text pricing, uncached input", "2026-12-12"},
	    {"zai", "glm-5.3-flashx-legal", "completion", 0.37, 1.25, "https://docs.z.ai/guides/overview/pricing",
	     "standard text pricing, uncached input", "2026-12-12"},
	    {"zai", "glm-5.2", "completion", 1.4, 4.4, "https://docs.z.ai/guides/overview/pricing",
	     "standard text pricing, uncached input", "2026-12-12"},
	    {"zai", "glm-5.1", "completion", 1.4, 4.4, "https://docs.z.ai/guides/overview/pricing",
	     "standard text pricing, uncached input", "2026-12-12"},
	    {"zai", "glm-5", "completion", 1, 3.2, "https://docs.z.ai/guides/overview/pricing",
	     "standard text pricing, uncached input", "2026-12-12"},
	    {"openrouter", "openai/gpt-6.3-astra", "completion", 8, 40, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "meta/muse-ember-1.1:free", "completion", 0, 0, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "qwen/qwen4-35b-a3b", "completion", 0.024, 0.144, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "qwen/qwen4-35b-a3b:tee", "completion", 0.039, 0.29, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "minimax/minimax-m4", "completion", 0.8, 3.1, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "~recursive/flint-latest:free", "completion", 0, 0, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "recursive/flint-v1.1:free", "completion", 0, 0, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "z-ai/glm-5.4", "completion", 1.4, 4.4, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "amazon/ergo-1.0", "completion", 1, 3, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "amazon/ergo-1.0:tee", "completion", 0.765, 2.385, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "scaledown/toolcall:free", "completion", 0, 0, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "~google/gemini-hydrogen-latest", "completion", 1.5, 7.5, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "~google/gemini-carbon-latest", "completion", 4, 20, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "~google/gemini-neon-latest", "completion", 3, 15, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "~moonshotai/kimi-pro-latest", "completion", 0.2403, 8.1523,
	     "https://openrouter.ai/api/v1/models", "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "stepfun/step-5", "completion", 1, 2.7, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "inclusionai/lingsante-3.1-air-vl", "completion", 0.12, 0.36,
	     "https://openrouter.ai/api/v1/models", "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "inclusionai/ling-3.2-air", "completion", 0.5, 1, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "upstage/solar-mini-4-5", "completion", 0.01, 0.04, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "upstage/solar-pro-4-contributor", "completion", 0.09, 0.36,
	     "https://openrouter.ai/api/v1/models", "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "xiaomi/mimo-v2.6-flash-mopd", "completion", 0.5, 1, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "thinkingmachines/inkling-2-mini", "completion", 0.06, 0.24,
	     "https://openrouter.ai/api/v1/models", "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "thinkingmachines/inkling-2-mini:tee", "completion", 0.0241, 0.0965,
	     "https://openrouter.ai/api/v1/models", "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "radixark/daisyrose-27b", "completion", 0.15, 1.875, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "mistralai/pixtral-large-2502", "completion", 2, 6, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "google/gemini-4-neon", "completion", 3, 15, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "openai/gpt-6.2-astra-pro", "completion", 8, 40, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "openai/gpt-6.2-astra", "completion", 8, 40, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "openai/gpt-6.2-sol-pro", "completion", 2, 10, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"openrouter", "openai/gpt-6.2-sol", "completion", 2, 10, "https://openrouter.ai/api/v1/models",
	     "published text token rates at review time", "2026-12-12"},
	    {"zai", "glm-4.7-flash", "completion", 0.00, 0.00, "https://docs.z.ai/guides/overview/pricing",
	     "standard text token pricing", "2026-06-30"},
	    {"zai", "glm-4.7-flashx", "completion", 0.07, 0.40, "https://docs.z.ai/guides/overview/pricing",
	     "standard text token pricing", "2026-06-30"},
	    {"openrouter", "openai/gpt-4o-mini", "completion", 0.15, 0.60, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-06-30"},
	    {"openrouter", "openai/gpt-5.4-mini", "completion", 0.75, 4.50, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-06-30"},
	    {"openrouter", "anthropic/claude-haiku-4.5", "completion", 1.00, 5.00, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-06-30"},
	    {"openrouter", "anthropic/claude-haiku-5.5", "completion", 0.10, 0.50, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-10-08"},
	    {"openrouter", "z-ai/glm-4.7-flash", "completion", 0.06, 0.40, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-06-30"},
	    {"openrouter", "anthropic/claude-fable-5.2", "completion", 8.00, 40.00, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-12-12"},
	    {"openrouter", "cohere/command-a-plus", "completion", 0.30, 1.50, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-12-12"},
	    {"openrouter", "deepseek/deepseek-v4-pro", "completion", 0.47165, 1.5157, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-12-12"},
	    {"openrouter", "google/gemini-3.8-flash", "completion", 0.825, 4.125, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-12-12"},
	    {"openrouter", "mistralai/mistral-large-4-0", "completion", 0.70, 2.10, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-12-12"},
	    {"openrouter", "x-ai/grok-4.20", "completion", 1.25, 2.50, "https://openrouter.ai/api/v1/models",
	     "live model feed pricing", "2026-12-12"},
	    {"xai", "grok-4.5", "completion", 2.00, 6.00, "https://docs.x.ai/developers/models/grok-4.5",
	     "standard text token pricing for prompts below 200K tokens", "2026-08-28"},
	    {"xai", "grok-4.6", "completion", 2.00, 6.00, "https://docs.x.ai/developers/grok-4-6",
	     "standard text token pricing for prompts below 200K tokens", "2026-08-28"},
	    {"xai", "grok-4.7", "completion", 2.00, 6.00, "https://docs.x.ai/docs/models",
	     "standard text token pricing for prompts below 200K tokens", "2026-10-08"},

	};
	return prices;
}

void ApplyCurrentModelPrice(ModelPrice &price) {
	if (price.provider == "gemini" &&
	    (price.model == "gemini-3.6-flash" || price.model == "gemini-3.7-flash" || price.model == "gemini-3.8-flash") &&
	    price.operation == "completion" && CurrentTimestamp().compare(0, 10, "2027-01-01") < 0) {
		price.input_token_price_per_million = 0.75;
		price.output_token_price_per_million = 3.75;
		price.source_note = "introductory text token pricing through 2026-12-31";
	}
}

bool TryFindBuiltinModelPrice(const std::string &provider, const std::string &model, const std::string &operation,
                              ModelPrice &result) {
	// The catalog is immutable. Cache the index, but still apply date-dependent rates at lookup time.
	auto key = [](const std::string &p, const std::string &m, const std::string &op) {
		return LowerAscii(p) + '\n' + LowerAscii(op) + '\n' + LowerAscii(m);
	};
	static const auto index = [&]() {
		std::unordered_map<std::string, const ModelPrice *> entries;
		for (auto &price : BuiltinModelPrices()) {
			entries.emplace(key(price.provider, price.model, price.operation), &price);
		}
		return entries;
	}();
	auto entry = index.find(key(provider, model, operation));
	if (entry == index.end()) {
		return false;
	}
	result = *entry->second;
	ApplyCurrentModelPrice(result);
	return true;
}

bool BuiltinModelPricingEnabled(const CompletionOptions &options) {
	if (options.has_use_builtin_model_prices) {
		return options.use_builtin_model_prices;
	}
	auto value = LowerAscii(GetEnv("DUCKDB_AI_USE_BUILTIN_MODEL_PRICES"));
	return value == "1" || value == "true" || value == "yes" || value == "on";
}

bool ResponseCacheEnabled(const CompletionOptions &options) {
	if (options.has_cache) {
		return options.cache;
	}
	return EnvFlagEnabled("DUCKDB_AI_CACHE");
}

bool PromptCacheEnabled(const CompletionOptions &options) {
	if (options.has_prompt_cache) {
		return options.prompt_cache;
	}
	return EnvFlagEnabled("DUCKDB_AI_PROMPT_CACHE");
}

std::string PromptCacheKey(const ProviderConfig &config, const CompletionOptions &options) {
	std::string static_prefix;
	if (!options.system_prompt.empty()) {
		static_prefix += "system:";
		static_prefix += options.system_prompt;
	}
	if (!options.response_schema.empty()) {
		static_prefix += "\nschema:";
		static_prefix += options.response_schema;
	}
	if (static_prefix.empty()) {
		return "";
	}
	auto key_material = config.provider + "\n" + config.model + "\n" + static_prefix;
	return "duckdb-ai-" + std::to_string(StableHash(key_material));
}

void SnapshotEnvironmentOptionsInternal(CompletionOptions &options) {
	if (options.allowed_hosts.empty()) {
		options.allowed_hosts = GetEnv("DUCKDB_AI_ALLOWED_HOSTS");
	}
	if (options.log_endpoint.empty()) {
		options.log_endpoint = GetEnv("DUCKDB_AI_LOG_ENDPOINT");
	}
	if (options.log_format.empty()) {
		options.log_format = GetEnv("DUCKDB_AI_LOG_FORMAT");
	}
	if (options.log_tags.empty()) {
		options.log_tags = GetEnv("DUCKDB_AI_LOG_TAGS");
	}
	if (!options.has_use_builtin_model_prices &&
	    TryReadEnvFlag("DUCKDB_AI_USE_BUILTIN_MODEL_PRICES", options.use_builtin_model_prices)) {
		options.has_use_builtin_model_prices = true;
	}
	if (!options.has_cache && TryReadEnvFlag("DUCKDB_AI_CACHE", options.cache)) {
		options.has_cache = true;
	}
	if (!options.has_prompt_cache && TryReadEnvFlag("DUCKDB_AI_PROMPT_CACHE", options.prompt_cache)) {
		options.has_prompt_cache = true;
	}
	if (!options.has_log_include_text && TryReadEnvFlag("DUCKDB_AI_LOG_INCLUDE_TEXT", options.log_include_text)) {
		options.has_log_include_text = true;
	}
	if (!options.has_log_strict && TryReadEnvFlag("DUCKDB_AI_LOG_STRICT", options.log_strict)) {
		options.has_log_strict = true;
	}
	if (!options.has_timeout_seconds &&
	    TryReadEnvInt64("DUCKDB_AI_TIMEOUT_SECONDS", options.timeout_seconds, 1, 31536000)) {
		options.has_timeout_seconds = true;
	}
	if (!options.has_connect_timeout_seconds &&
	    TryReadEnvInt64("DUCKDB_AI_CONNECT_TIMEOUT_SECONDS", options.connect_timeout_seconds, 1, 31536000)) {
		options.has_connect_timeout_seconds = true;
	}
	if (!options.has_retry_count && TryReadEnvInt64("DUCKDB_AI_RETRY_COUNT", options.retry_count, 0, 10)) {
		options.has_retry_count = true;
	}
	if (!options.has_retry_backoff_ms &&
	    TryReadEnvInt64("DUCKDB_AI_RETRY_BACKOFF_MS", options.retry_backoff_ms, 0, 60000)) {
		options.has_retry_backoff_ms = true;
	}
	if (!options.has_max_concurrent_requests &&
	    TryReadEnvInt64("DUCKDB_AI_MAX_CONCURRENT_REQUESTS", options.max_concurrent_requests, 0,
	                    MAX_PROVIDER_CHUNK_WORKERS)) {
		options.has_max_concurrent_requests = true;
	}
	if (!options.has_min_request_interval_ms &&
	    TryReadEnvInt64("DUCKDB_AI_MIN_REQUEST_INTERVAL_MS", options.min_request_interval_ms, 0, 60000)) {
		options.has_min_request_interval_ms = true;
	}
	if (!options.has_token_limit_per_minute &&
	    TryReadEnvInt64("DUCKDB_AI_TOKEN_LIMIT_PER_MINUTE", options.token_limit_per_minute, 0,
	                    MAX_TOKEN_LIMIT_PER_MINUTE)) {
		options.has_token_limit_per_minute = true;
	}
	if (!options.has_cache_ttl_seconds &&
	    TryReadEnvInt64("DUCKDB_AI_CACHE_TTL_SECONDS", options.cache_ttl_seconds, 0, 31536000)) {
		options.has_cache_ttl_seconds = true;
	}
	if (!options.has_response_cache_max_entries &&
	    TryReadEnvInt64("DUCKDB_AI_CACHE_MAX_ENTRIES", options.response_cache_max_entries, 0, 1000000)) {
		options.has_response_cache_max_entries = true;
	}
	if (!options.has_log_sample_rate && TryReadEnvDouble("DUCKDB_AI_LOG_SAMPLE_RATE", options.log_sample_rate, 0, 1)) {
		options.has_log_sample_rate = true;
	}
}

size_t MaxResponseCacheEntries(const CompletionOptions &options) {
	if (options.has_response_cache_max_entries) {
		return static_cast<size_t>(options.response_cache_max_entries);
	}
	int64_t max_entries = NumericCast<int64_t>(DEFAULT_MAX_RESPONSE_CACHE_ENTRIES);
	TryReadEnvInt64("DUCKDB_AI_CACHE_MAX_ENTRIES", max_entries, 0, 1000000);
	return static_cast<size_t>(max_entries);
}

int64_t ResponseCacheTtlSeconds(const CompletionOptions &options) {
	if (options.has_cache_ttl_seconds) {
		return options.cache_ttl_seconds;
	}
	int64_t ttl_seconds = 0;
	TryReadEnvInt64("DUCKDB_AI_CACHE_TTL_SECONDS", ttl_seconds, 0, 31536000);
	return ttl_seconds;
}

bool ResponseCacheEntryExpired(const CachedHttpResponse &entry, const CompletionOptions &options) {
	auto ttl_seconds = ResponseCacheTtlSeconds(options);
	if (ttl_seconds <= 0) {
		return false;
	}
	return std::chrono::steady_clock::now() - entry.created_at > std::chrono::seconds(ttl_seconds);
}

std::string ResponseCacheKeyPrefix(const std::string &operation, const ProviderConfig &config,
                                   const std::string &endpoint, const CompletionOptions &options) {
	auto api_key_hash =
	    config.api_key.empty() ? std::string() : std::to_string(std::hash<std::string> {}(config.api_key));
	// Length prefixes prevent a newline in a namespace or a model ID from changing field boundaries.
	std::string key;
	auto append = [&](const std::string &value) {
		key += std::to_string(value.size());
		key += ':';
		key += value;
	};
	append(options.cache_namespace);
	append(operation);
	append(config.provider);
	append(config.protocol);
	append(config.model);
	append(endpoint);
	append(api_key_hash);
	return key;
}

void TouchResponseCacheEntry(ProviderRuntimeState &state, CachedHttpResponse &entry) {
	state.response_cache_order.splice(state.response_cache_order.end(), state.response_cache_order, entry.order_entry);
}

//! The caller holds response_cache_mutex for lookup, recency and accounting changes.
void EraseCachedResponse(ProviderRuntimeState &state, const std::string &key, const CachedHttpResponse &entry) {
	state.response_cache_bytes -= 2 * key.size() + entry.response.body.size();
	state.response_cache_order.erase(entry.order_entry);
	state.response_cache.erase(key);
}

void RemoveCachedResponse(ProviderRuntimeState &state, const std::string &cache_key, uint64_t cache_id) {
	std::lock_guard<std::mutex> lock(state.response_cache_mutex);
	auto entry = state.response_cache.find(cache_key);
	if (entry != state.response_cache.end() && entry->second.response.cache_id == cache_id) {
		EraseCachedResponse(state, cache_key, entry->second);
		state.cache_stats.invalidations++;
	}
}

void StoreCachedResponseLocked(ProviderRuntimeState &state, const std::string &cache_key, HttpResponse &response,
                               const CompletionOptions &options) {
	auto max_entries = MaxResponseCacheEntries(options);
	if (max_entries == 0 || cache_key.size() > DEFAULT_MAX_RESPONSE_CACHE_BYTES / 2 ||
	    response.body.size() > DEFAULT_MAX_RESPONSE_CACHE_BYTES - 2 * cache_key.size()) {
		state.cache_stats.storage_skips++;
		return;
	}
	response.cache_id = state.next_cache_id++;
	auto response_bytes = 2 * cache_key.size() + response.body.size();
	CachedHttpResponse cached;
	cached.response = response;
	cached.response.cache_hit = false;
	cached.created_at = std::chrono::steady_clock::now();
	auto entry = state.response_cache.find(cache_key);
	if (entry != state.response_cache.end()) {
		auto previous_bytes = 2 * cache_key.size() + entry->second.response.body.size();
		state.response_cache_bytes =
		    state.response_cache_bytes >= previous_bytes ? state.response_cache_bytes - previous_bytes : 0;
		cached.order_entry = entry->second.order_entry;
		entry->second = std::move(cached);
		state.response_cache_bytes += response_bytes;
		TouchResponseCacheEntry(state, entry->second);
	} else {
		cached.order_entry = state.response_cache_order.insert(state.response_cache_order.end(), cache_key);
		auto order_entry = cached.order_entry;
		try {
			state.response_cache.emplace(cache_key, std::move(cached));
		} catch (...) {
			state.response_cache_order.erase(order_entry);
			throw;
		}
		state.response_cache_bytes += response_bytes;
	}
	while (
	    (state.response_cache.size() > max_entries || state.response_cache_bytes > DEFAULT_MAX_RESPONSE_CACHE_BYTES) &&
	    !state.response_cache_order.empty()) {
		auto oldest = state.response_cache.find(state.response_cache_order.front());
		D_ASSERT(oldest != state.response_cache.end());
		EraseCachedResponse(state, oldest->first, oldest->second);
		state.cache_stats.evictions++;
	}
}

bool ClientInterrupted(ClientContext *context);
void ThrowIfClientInterrupted(ClientContext *context);

//! A lookup either returns a hit, joins an in-flight call, or owns the miss. Reserving the
//! miss under the lookup lock closes the race with a concurrent provider response. An owner
//! must release all waiters even when validation, cancellation or another batch aborts early.
struct ResponseLookup {
	explicit ResponseLookup(ProviderRuntimeState &state_p) : state(state_p) {
	}
	ResponseLookup(const ResponseLookup &) = delete;
	ResponseLookup &operator=(const ResponseLookup &) = delete;
	~ResponseLookup() {
		if (owner) {
			std::lock_guard<std::mutex> lock(state.response_cache_mutex);
			ReleaseLocked(state.response_cache_pending.find(PendingKey()));
		}
	}

	bool Begin(std::string key_p, const CompletionOptions &options, HttpResponse &hit, int64_t dimensions = -1) {
		key = std::move(key_p);
		// A batched owner validates its dimension constraint before publishing. Another
		// profile must not inherit that failure. Completed hits are validated per reader.
		if (dimensions > 0) {
			dimension_key = "d" + std::to_string(dimensions) + ":" + key;
		}
		std::lock_guard<std::mutex> lock(state.response_cache_mutex);
		auto cached = state.response_cache.find(key);
		if (cached != state.response_cache.end()) {
			if (!ResponseCacheEntryExpired(cached->second, options)) {
				hit = AsHit(cached->second.response);
				TouchResponseCacheEntry(state, cached->second);
				state.cache_stats.hits++;
				return true;
			}
			EraseCachedResponse(state, key, cached->second);
			state.cache_stats.expirations++;
		}
		auto existing = state.response_cache_pending.find(PendingKey());
		if (existing != state.response_cache_pending.end()) {
			pending = existing->second;
			pending->has_waiters = true;
			state.cache_stats.coalesced++;
		} else {
			pending = std::make_shared<PendingHttpResponse>();
			state.response_cache_pending.emplace(PendingKey(), pending);
			state.cache_stats.misses++;
			owner = true;
		}
		return false;
	}

	HttpResponse Wait(const CompletionOptions &options) {
		D_ASSERT(!owner && pending);
		std::unique_lock<std::mutex> lock(state.response_cache_mutex);
		while (!pending->cv.wait_for(lock, std::chrono::milliseconds(100), [&]() { return pending->done; })) {
			ThrowIfClientInterrupted(options.client_context);
		}
		if (!pending->error.empty()) {
			throw IOException("%s", pending->error);
		}
		if (!pending->response.status) {
			throw IOException("Shared AI request was cancelled before it completed");
		}
		return AsHit(pending->response);
	}

	void Publish(HttpResponse &response, const CompletionOptions &options) {
		D_ASSERT(owner);
		std::lock_guard<std::mutex> lock(state.response_cache_mutex);
		// ai_clear_cache detaches outstanding requests. Their existing waiters may finish,
		// but a late reply must neither repopulate the cache nor displace a new owner.
		auto entry = state.response_cache_pending.find(PendingKey());
		if (entry != state.response_cache_pending.end() && entry->second == pending && response.status >= 200 &&
		    response.status < 300) {
			StoreCachedResponseLocked(state, key, response, options);
		}
		if (pending->has_waiters) {
			pending->response = response;
		}
		ReleaseLocked(entry);
	}

	void Fail(const std::string &error) {
		if (owner) {
			std::lock_guard<std::mutex> lock(state.response_cache_mutex);
			pending->error = error;
			ReleaseLocked(state.response_cache_pending.find(PendingKey()));
		}
	}

	std::string key;
	bool owner = false;

private:
	static HttpResponse AsHit(HttpResponse response) {
		response.elapsed_ms = 0;
		response.retries = 0;
		response.cache_hit = true;
		return response;
	}

	const std::string &PendingKey() const {
		return dimension_key.empty() ? key : dimension_key;
	}

	void ReleaseLocked(PendingResponses::iterator entry) {
		if (entry != state.response_cache_pending.end() && entry->second == pending) {
			state.response_cache_pending.erase(entry);
		}
		if (pending->has_waiters) {
			pending->done = true;
			pending->cv.notify_all();
		}
		owner = false;
	}

	ProviderRuntimeState &state;
	std::string dimension_key;
	std::shared_ptr<PendingHttpResponse> pending;
};

enum class JsonValueType { NULL_VALUE, BOOLEAN, NUMBER, STRING, ARRAY, OBJECT };

struct JsonValue {
	JsonValueType type = JsonValueType::NULL_VALUE;
	bool boolean_value = false;
	double number_value = 0;
	bool number_is_integer = false;
	//! Preserve the JSON numeric lexeme for exact decimal comparisons and projection.
	std::string number_text;
	std::string string_value;
	std::vector<JsonValue> array_value;
	std::map<std::string, JsonValue> object_value;
	//! Object keys in document order, so schema properties keep the order the user wrote.
	std::vector<std::string> object_keys;
};

int CompareIntegerText(const std::string &left, const std::string &right) {
	auto left_negative = left[0] == '-';
	auto right_negative = right[0] == '-';
	if (left_negative != right_negative) {
		return left_negative ? -1 : 1;
	}
	auto result = left.size() == right.size() ? left.compare(right) : (left.size() < right.size() ? -1 : 1);
	return left_negative ? -result : result;
}

std::string UnsignedDecimalAdd(const std::string &left, const std::string &right) {
	std::string result(std::max(left.size(), right.size()) + 1, '0');
	idx_t l = left.size(), r = right.size(), output = result.size();
	int carry = 0;
	while (l > 0 || r > 0 || carry > 0) {
		auto digit = carry + (l > 0 ? left[--l] - '0' : 0) + (r > 0 ? right[--r] - '0' : 0);
		result[--output] = static_cast<char>('0' + digit % 10);
		carry = digit / 10;
	}
	auto first = result.find_first_not_of('0');
	return first == std::string::npos ? "0" : result.substr(first);
}

// left >= right, with both magnitudes normalized and nonnegative.
std::string UnsignedDecimalSubtract(const std::string &left, const std::string &right) {
	auto result = left;
	idx_t l = left.size(), r = right.size();
	int borrow = 0;
	while (l > 0) {
		auto digit = left[--l] - '0' - borrow - (r > 0 ? right[--r] - '0' : 0);
		borrow = digit < 0 ? 1 : 0;
		result[l] = static_cast<char>('0' + digit + borrow * 10);
	}
	auto first = result.find_first_not_of('0');
	return first == std::string::npos ? "0" : result.substr(first);
}

std::string AddDecimalExponent(std::string exponent, int64_t adjustment) {
	auto negative = !exponent.empty() && exponent[0] == '-';
	auto first = exponent.find_first_not_of("+-0");
	auto magnitude = first == std::string::npos ? std::string("0") : exponent.substr(first);
	if (magnitude == "0") {
		negative = false;
	}
	// adjustment is bounded by the input length, not by the exponent lexeme.
	auto adjustment_negative = adjustment < 0;
	auto other = std::to_string(adjustment_negative ? -adjustment : adjustment);
	if (negative == adjustment_negative) {
		magnitude = UnsignedDecimalAdd(magnitude, other);
	} else if (CompareIntegerText(magnitude, other) >= 0) {
		magnitude = UnsignedDecimalSubtract(magnitude, other);
	} else {
		magnitude = UnsignedDecimalSubtract(other, magnitude);
		negative = adjustment_negative;
	}
	return negative && magnitude != "0" ? "-" + magnitude : magnitude;
}

struct ExactDecimalNumber {
	bool negative;
	std::string digits;
	//! Position of the decimal point relative to the first significant digit.
	std::string order;
};

ExactDecimalNumber ExactDecimal(const JsonValue &value) {
	auto text = value.number_text.empty() ? JsonDoubleExact(value.number_value) : value.number_text;
	ExactDecimalNumber result {text[0] == '-', "", "0"};
	auto exponent_start = text.find_first_of("eE");
	auto coefficient_end = exponent_start == std::string::npos ? text.size() : exponent_start;
	auto point = text.find('.');
	auto fraction_digits = point == std::string::npos ? 0 : coefficient_end - point - 1;
	for (idx_t i = result.negative ? 1 : 0; i < coefficient_end; i++) {
		if (text[i] != '.') {
			result.digits += text[i];
		}
	}
	auto first = result.digits.find_first_not_of('0');
	if (first == std::string::npos) {
		return {false, "0", "0"};
	}
	result.digits.erase(0, first);
	auto exponent = exponent_start == std::string::npos ? std::string("0") : text.substr(exponent_start + 1);
	result.order = AddDecimalExponent(exponent, NumericCast<int64_t>(result.digits.size()) -
	                                                NumericCast<int64_t>(fraction_digits));
	result.digits.erase(result.digits.find_last_not_of('0') + 1);
	return result;
}

std::string ExactIntegerText(const JsonValue &value) {
	auto number = ExactDecimal(value);
	if (number.digits == "0") {
		return "0";
	}
	if (CompareIntegerText(number.order, std::to_string(number.digits.size())) < 0) {
		return "";
	}
	// Nonzero numbers accepted by the parser are finite doubles, so integral
	// values have at most 309 decimal digits. Check before narrowing the exponent.
	if (CompareIntegerText(number.order, "309") > 0) {
		throw InvalidInputException("JSON integer is outside the finite DOUBLE range");
	}
	auto length = static_cast<size_t>(std::stoull(number.order));
	return (number.negative ? "-" : "") + number.digits + std::string(length - number.digits.size(), '0');
}

bool IsExactIntegerMultiple(std::string magnitude, const std::string &divisor) {
	if (magnitude[0] == '-') {
		magnitude.erase(0, 1);
	}
	std::string remainder = "0";
	for (auto digit : magnitude) {
		remainder = remainder == "0" ? std::string(1, digit) : remainder + digit;
		while (CompareIntegerText(remainder, divisor) >= 0) {
			remainder = UnsignedDecimalSubtract(remainder, divisor);
		}
	}
	return remainder == "0";
}

using YyjsonDocPtr = std::unique_ptr<duckdb_yyjson::yyjson_doc, decltype(&duckdb_yyjson::yyjson_doc_free)>;

std::string YyjsonParseError(const duckdb_yyjson::yyjson_read_err &read_error) {
	if (read_error.code == duckdb_yyjson::YYJSON_READ_SUCCESS) {
		return "";
	}
	return "malformed JSON at byte " + std::to_string(read_error.pos) + ": " + read_error.msg;
}

//! Code that walks parsed JSON (conversion, lookups, schema validation) recurses once per nesting level, so a deeply
//! nested reply, which a looping model can produce, would overflow the stack. Such documents are rejected unparsed.
constexpr idx_t MAX_JSON_NESTING_DEPTH = 512;

bool JsonNestingWithinLimitInternal(const std::string &input) {
	idx_t depth = 0;
	bool in_string = false;
	bool escaped = false;
	for (auto c : input) {
		if (in_string) {
			if (escaped) {
				escaped = false;
			} else if (c == '\\') {
				escaped = true;
			} else if (c == '"') {
				in_string = false;
			}
			continue;
		}
		if (c == '"') {
			in_string = true;
		} else if (c == '[' || c == '{') {
			if (++depth > MAX_JSON_NESTING_DEPTH) {
				return false;
			}
		} else if ((c == ']' || c == '}') && depth > 0) {
			depth--;
		}
	}
	return true;
}

YyjsonDocPtr ReadYyjsonDocument(const std::string &input, std::string &error,
                                duckdb_yyjson::yyjson_read_flag flags = duckdb_yyjson::YYJSON_READ_NOFLAG) {
	if (!JsonNestingWithinLimitInternal(input)) {
		error = "JSON is nested more than " + std::to_string(MAX_JSON_NESTING_DEPTH) + " levels deep";
		return YyjsonDocPtr(nullptr, duckdb_yyjson::yyjson_doc_free);
	}
	duckdb_yyjson::yyjson_read_err read_error;
	// No in-situ parsing: yyjson copies this input before processing it.
	auto mutable_input = const_cast<char *>(input.data()); // NOLINT(cppcoreguidelines-pro-type-const-cast)
	auto doc = duckdb_yyjson::yyjson_read_opts(mutable_input, input.size(), flags, nullptr, &read_error);
	if (!doc) {
		error = YyjsonParseError(read_error);
		return YyjsonDocPtr(nullptr, duckdb_yyjson::yyjson_doc_free);
	}
	return YyjsonDocPtr(doc, duckdb_yyjson::yyjson_doc_free);
}

std::string YyjsonString(duckdb_yyjson::yyjson_val *value) {
	return std::string(duckdb_yyjson::yyjson_get_str(value), duckdb_yyjson::yyjson_get_len(value));
}

duckdb_yyjson::yyjson_val *YyjsonObjectGet(duckdb_yyjson::yyjson_val *object, const char *key) {
	if (!object || !duckdb_yyjson::yyjson_is_obj(object)) {
		return nullptr;
	}
	return duckdb_yyjson::yyjson_obj_get(object, key);
}

duckdb_yyjson::yyjson_val *YyjsonArrayGet(duckdb_yyjson::yyjson_val *array, idx_t index) {
	if (!array || !duckdb_yyjson::yyjson_is_arr(array)) {
		return nullptr;
	}
	return duckdb_yyjson::yyjson_arr_get(array, static_cast<size_t>(index));
}

bool YyjsonDirectString(duckdb_yyjson::yyjson_val *object, const char *key, std::string &result) {
	auto value = YyjsonObjectGet(object, key);
	if (!value || !duckdb_yyjson::yyjson_is_str(value)) {
		return false;
	}
	result = YyjsonString(value);
	return true;
}

//! Read only JSON integers representable as int64_t, leaving result unchanged on failure.
bool YyjsonInteger(duckdb_yyjson::yyjson_val *value, int64_t &result) {
	if (!value || !duckdb_yyjson::yyjson_is_int(value)) {
		return false;
	}
	if (duckdb_yyjson::yyjson_is_uint(value)) {
		auto unsigned_value = duckdb_yyjson::yyjson_get_uint(value);
		if (unsigned_value > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
			return false;
		}
		result = static_cast<int64_t>(unsigned_value);
	} else {
		result = duckdb_yyjson::yyjson_get_sint(value);
	}
	return true;
}

bool YyjsonDirectInteger(duckdb_yyjson::yyjson_val *object, const char *key, int64_t &result) {
	return YyjsonInteger(YyjsonObjectGet(object, key), result);
}

bool YyjsonDirectDouble(duckdb_yyjson::yyjson_val *object, const char *key, double &result) {
	auto value = YyjsonObjectGet(object, key);
	if (!value || !duckdb_yyjson::yyjson_is_num(value)) {
		return false;
	}
	result = duckdb_yyjson::yyjson_get_num(value);
	return true;
}

int64_t YyjsonIntegerOrMissing(duckdb_yyjson::yyjson_val *object, const char *key) {
	int64_t result = -1;
	YyjsonDirectInteger(object, key, result);
	return result;
}

bool YyjsonNumericArray(duckdb_yyjson::yyjson_val *value, std::vector<double> &result);

bool YyjsonDirectNumberArray(duckdb_yyjson::yyjson_val *object, const char *key, std::vector<double> &result) {
	auto value = YyjsonObjectGet(object, key);
	return value && YyjsonNumericArray(value, result);
}

bool ConvertYyjsonValue(duckdb_yyjson::yyjson_val *source, JsonValue &target, std::string &error,
                        bool strict_keys = false) {
	if (!source || duckdb_yyjson::yyjson_is_null(source)) {
		target.type = JsonValueType::NULL_VALUE;
		return true;
	}
	if (duckdb_yyjson::yyjson_is_bool(source)) {
		target.type = JsonValueType::BOOLEAN;
		target.boolean_value = duckdb_yyjson::yyjson_get_bool(source);
		return true;
	}
	if (duckdb_yyjson::yyjson_is_raw(source)) {
		target.type = JsonValueType::NUMBER;
		auto text = std::string(duckdb_yyjson::yyjson_get_raw(source), duckdb_yyjson::yyjson_get_len(source));
		// strtod follows the process LC_NUMERIC locale and would stop at the '.' under a comma-decimal locale.
		if (!TryDoubleCast<double>(text.c_str(), text.size(), target.number_value, false)) {
			error = "invalid JSON number";
			return false;
		}
		if (!std::isfinite(target.number_value)) {
			error = "JSON number is outside the finite DOUBLE range";
			return false;
		}
		target.number_text = std::move(text);
		target.number_is_integer = !ExactIntegerText(target).empty();
		return true;
	}
	if (duckdb_yyjson::yyjson_is_num(source)) {
		target.type = JsonValueType::NUMBER;
		target.number_value = duckdb_yyjson::yyjson_get_num(source);
		target.number_is_integer = duckdb_yyjson::yyjson_is_int(source);
		if (target.number_is_integer) {
			target.number_text = duckdb_yyjson::yyjson_is_uint(source)
			                         ? std::to_string(duckdb_yyjson::yyjson_get_uint(source))
			                         : std::to_string(duckdb_yyjson::yyjson_get_sint(source));
		}
		return true;
	}
	if (duckdb_yyjson::yyjson_is_str(source)) {
		target.type = JsonValueType::STRING;
		target.string_value = YyjsonString(source);
		return true;
	}
	if (duckdb_yyjson::yyjson_is_arr(source)) {
		target.type = JsonValueType::ARRAY;
		duckdb_yyjson::yyjson_val *entry;
		size_t index;
		size_t max;
		yyjson_arr_foreach(source, index, max, entry) {
			JsonValue child;
			if (!ConvertYyjsonValue(entry, child, error, strict_keys)) {
				return false;
			}
			target.array_value.push_back(std::move(child));
		}
		return true;
	}
	if (duckdb_yyjson::yyjson_is_obj(source)) {
		target.type = JsonValueType::OBJECT;
		duckdb_yyjson::yyjson_val *key;
		duckdb_yyjson::yyjson_val *value;
		size_t index;
		size_t max;
		yyjson_obj_foreach(source, index, max, key, value) {
			JsonValue child;
			if (!ConvertYyjsonValue(value, child, error, strict_keys)) {
				return false;
			}
			auto name = YyjsonString(key);
			if (target.object_value.find(name) == target.object_value.end()) {
				target.object_keys.push_back(name);
			} else if (strict_keys) {
				error = "Duplicate object key";
				return false;
			}
			target.object_value[name] = std::move(child);
		}
		return true;
	}
	error = "unsupported JSON value type";
	return false;
}

bool FindYyjsonStringField(duckdb_yyjson::yyjson_val *value, const std::string &field, std::string &result) {
	if (!value) {
		return false;
	}
	if (duckdb_yyjson::yyjson_is_obj(value)) {
		duckdb_yyjson::yyjson_val *key;
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_obj_foreach(value, index, max, key, child) {
			if (YyjsonString(key) == field && duckdb_yyjson::yyjson_is_str(child)) {
				result = YyjsonString(child);
				return true;
			}
			if (FindYyjsonStringField(child, field, result)) {
				return true;
			}
		}
		return false;
	}
	if (duckdb_yyjson::yyjson_is_arr(value)) {
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_arr_foreach(value, index, max, child) {
			if (FindYyjsonStringField(child, field, result)) {
				return true;
			}
		}
	}
	return false;
}

bool FindYyjsonIntegerField(duckdb_yyjson::yyjson_val *value, const std::string &field, int64_t &result) {
	if (!value) {
		return false;
	}
	if (duckdb_yyjson::yyjson_is_obj(value)) {
		duckdb_yyjson::yyjson_val *key;
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_obj_foreach(value, index, max, key, child) {
			if (YyjsonString(key) == field && duckdb_yyjson::yyjson_is_int(child)) {
				// A matching unsigned overflow stops this object's search, just like a match.
				return YyjsonInteger(child, result);
			}
			if (FindYyjsonIntegerField(child, field, result)) {
				return true;
			}
		}
		return false;
	}
	if (duckdb_yyjson::yyjson_is_arr(value)) {
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_arr_foreach(value, index, max, child) {
			if (FindYyjsonIntegerField(child, field, result)) {
				return true;
			}
		}
	}
	return false;
}

bool YyjsonNumericArray(duckdb_yyjson::yyjson_val *value, std::vector<double> &result) {
	if (!duckdb_yyjson::yyjson_is_arr(value)) {
		return false;
	}
	duckdb_yyjson::yyjson_val *child;
	size_t index;
	size_t max;
	yyjson_arr_foreach(value, index, max, child) {
		if (!duckdb_yyjson::yyjson_is_num(child)) {
			return false;
		}
		result.push_back(duckdb_yyjson::yyjson_get_num(child));
	}
	return true;
}

bool FindFirstYyjsonNumberArray(duckdb_yyjson::yyjson_val *value, std::vector<double> &result) {
	if (!value) {
		return false;
	}
	if (duckdb_yyjson::yyjson_is_arr(value)) {
		std::vector<double> candidate;
		if (YyjsonNumericArray(value, candidate)) {
			result = std::move(candidate);
			return true;
		}
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_arr_foreach(value, index, max, child) {
			if (FindFirstYyjsonNumberArray(child, result)) {
				return true;
			}
		}
		return false;
	}
	if (duckdb_yyjson::yyjson_is_obj(value)) {
		duckdb_yyjson::yyjson_val *key;
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_obj_foreach(value, index, max, key, child) {
			if (FindFirstYyjsonNumberArray(child, result)) {
				return true;
			}
		}
	}
	return false;
}

bool FindYyjsonNumberArrayField(duckdb_yyjson::yyjson_val *value, const std::string &field,
                                std::vector<double> &result) {
	if (!value) {
		return false;
	}
	if (duckdb_yyjson::yyjson_is_obj(value)) {
		duckdb_yyjson::yyjson_val *key;
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_obj_foreach(value, index, max, key, child) {
			if (YyjsonString(key) == field && FindFirstYyjsonNumberArray(child, result)) {
				return true;
			}
			if (FindYyjsonNumberArrayField(child, field, result)) {
				return true;
			}
		}
		return false;
	}
	if (duckdb_yyjson::yyjson_is_arr(value)) {
		duckdb_yyjson::yyjson_val *child;
		size_t index;
		size_t max;
		yyjson_arr_foreach(value, index, max, child) {
			if (FindYyjsonNumberArrayField(child, field, result)) {
				return true;
			}
		}
	}
	return false;
}

bool ParseJsonValueDocument(const std::string &input, JsonValue &value, std::string &error, bool strict_keys = false) {
	auto doc = ReadYyjsonDocument(input, error, duckdb_yyjson::YYJSON_READ_NUMBER_AS_RAW);
	if (!doc) {
		return false;
	}
	auto root = duckdb_yyjson::yyjson_doc_get_root(doc.get());
	if (!root) {
		error = "empty JSON document";
		return false;
	}
	return ConvertYyjsonValue(root, value, error, strict_keys);
}

const JsonValue *ObjectField(const JsonValue &value, const std::string &field) {
	if (value.type != JsonValueType::OBJECT) {
		return nullptr;
	}
	auto entry = value.object_value.find(field);
	return entry == value.object_value.end() ? nullptr : &entry->second;
}

bool SchemaNumberField(const JsonValue &schema, const std::string &field, double &value) {
	auto field_value = ObjectField(schema, field);
	if (!field_value || field_value->type != JsonValueType::NUMBER) {
		return false;
	}
	value = field_value->number_value;
	return true;
}

bool SchemaNonNegativeIntegerField(const JsonValue &schema, const std::string &field, int64_t &value) {
	auto field_value = ObjectField(schema, field);
	if (!field_value || field_value->type != JsonValueType::NUMBER) {
		return false;
	}
	auto integer = ExactIntegerText(*field_value);
	if (integer.empty() || integer[0] == '-' ||
	    CompareIntegerText(integer, std::to_string(std::numeric_limits<int64_t>::max())) > 0) {
		return false;
	}
	value = std::stoll(integer);
	return true;
}

bool IsJsonInteger(const JsonValue &value) {
	if (value.type != JsonValueType::NUMBER) {
		return false;
	}
	return value.number_is_integer || !ExactIntegerText(value).empty();
}

std::string JsonTypeName(const JsonValue &value) {
	switch (value.type) {
	case JsonValueType::NULL_VALUE:
		return "null";
	case JsonValueType::BOOLEAN:
		return "boolean";
	case JsonValueType::NUMBER:
		return IsJsonInteger(value) ? "integer" : "number";
	case JsonValueType::STRING:
		return "string";
	case JsonValueType::ARRAY:
		return "array";
	case JsonValueType::OBJECT:
		return "object";
	}
	return "unknown";
}

int CompareJsonNumbers(const JsonValue &left, const JsonValue &right) {
	auto l = ExactDecimal(left);
	auto r = ExactDecimal(right);
	if (l.digits == "0" || r.digits == "0") {
		if (l.digits == r.digits) {
			return 0;
		}
		return l.digits == "0" ? (r.negative ? 1 : -1) : (l.negative ? -1 : 1);
	}
	if (l.negative != r.negative) {
		return l.negative ? -1 : 1;
	}
	auto comparison = CompareIntegerText(l.order, r.order);
	if (comparison == 0) {
		for (idx_t i = 0; i < std::max(l.digits.size(), r.digits.size()); i++) {
			auto a = i < l.digits.size() ? l.digits[i] : '0';
			auto b = i < r.digits.size() ? r.digits[i] : '0';
			if (a != b) {
				comparison = a < b ? -1 : 1;
				break;
			}
		}
	}
	return l.negative ? -comparison : comparison;
}

bool JsonValueEquals(const JsonValue &left, const JsonValue &right) {
	if (left.type == JsonValueType::NUMBER && right.type == JsonValueType::NUMBER) {
		return CompareJsonNumbers(left, right) == 0;
	}
	if (left.type != right.type) {
		return false;
	}
	switch (left.type) {
	case JsonValueType::NULL_VALUE:
		return true;
	case JsonValueType::BOOLEAN:
		return left.boolean_value == right.boolean_value;
	case JsonValueType::STRING:
		return left.string_value == right.string_value;
	case JsonValueType::ARRAY:
		if (left.array_value.size() != right.array_value.size()) {
			return false;
		}
		for (idx_t i = 0; i < left.array_value.size(); i++) {
			if (!JsonValueEquals(left.array_value[i], right.array_value[i])) {
				return false;
			}
		}
		return true;
	case JsonValueType::OBJECT:
		if (left.object_value.size() != right.object_value.size()) {
			return false;
		}
		for (auto &entry : left.object_value) {
			auto right_entry = right.object_value.find(entry.first);
			if (right_entry == right.object_value.end() || !JsonValueEquals(entry.second, right_entry->second)) {
				return false;
			}
		}
		return true;
	case JsonValueType::NUMBER:
		break;
	}
	return false;
}

void HashCombine(size_t &seed, size_t value) {
	seed ^= value + 0x9e3779b9 + (seed << 6U) + (seed >> 2U);
}

size_t JsonValueHash(const JsonValue &value) {
	auto hash = std::hash<int> {}(static_cast<int>(value.type));
	switch (value.type) {
	case JsonValueType::NULL_VALUE:
		return hash;
	case JsonValueType::BOOLEAN:
		HashCombine(hash, std::hash<bool> {}(value.boolean_value));
		return hash;
	case JsonValueType::NUMBER:
		// Equivalent decimal spellings, including signed zero, share a hash.
		{
			auto number = ExactDecimal(value);
			HashCombine(hash, std::hash<bool> {}(number.negative));
			HashCombine(hash, std::hash<std::string> {}(number.digits));
			HashCombine(hash, std::hash<std::string> {}(number.order));
		}
		return hash;
	case JsonValueType::STRING:
		HashCombine(hash, std::hash<std::string> {}(value.string_value));
		return hash;
	case JsonValueType::ARRAY:
		for (auto &entry : value.array_value) {
			HashCombine(hash, JsonValueHash(entry));
		}
		return hash;
	case JsonValueType::OBJECT:
		for (auto &entry : value.object_value) {
			HashCombine(hash, std::hash<std::string> {}(entry.first));
			HashCombine(hash, JsonValueHash(entry.second));
		}
		return hash;
	}
	return hash;
}

std::string JsonValueToJson(const JsonValue &value) {
	switch (value.type) {
	case JsonValueType::NULL_VALUE:
		return "null";
	case JsonValueType::BOOLEAN:
		return value.boolean_value ? "true" : "false";
	case JsonValueType::NUMBER:
		return value.number_text.empty() ? JsonDoubleExact(value.number_value) : value.number_text;
	case JsonValueType::STRING:
		return "\"" + JsonEscape(value.string_value) + "\"";
	case JsonValueType::ARRAY: {
		std::string output = "[";
		for (idx_t i = 0; i < value.array_value.size(); i++) {
			if (i > 0) {
				output += ',';
			}
			output += JsonValueToJson(value.array_value[i]);
		}
		output += ']';
		return output;
	}
	case JsonValueType::OBJECT: {
		std::string output = "{";
		bool first = true;
		for (auto &entry : value.object_value) {
			if (!first) {
				output += ',';
			}
			first = false;
			output += "\"" + JsonEscape(entry.first) + "\":" + JsonValueToJson(entry.second);
		}
		output += '}';
		return output;
	}
	}
	return "null";
}

bool SchemaTypeAllows(const JsonValue &type_schema, const JsonValue &value) {
	auto value_type = JsonTypeName(value);
	auto allows_type = [&](const std::string &type_name) {
		return type_name == value_type || (type_name == "number" && value.type == JsonValueType::NUMBER) ||
		       (type_name == "integer" && IsJsonInteger(value));
	};
	if (type_schema.type == JsonValueType::STRING) {
		return allows_type(type_schema.string_value);
	}
	if (type_schema.type == JsonValueType::ARRAY) {
		for (auto &entry : type_schema.array_value) {
			if (entry.type == JsonValueType::STRING && allows_type(entry.string_value)) {
				return true;
			}
		}
		return false;
	}
	return true;
}

std::string JsonPathChild(const std::string &path, const std::string &field) {
	return path + "." + field;
}

std::string JsonPathIndex(const std::string &path, idx_t index) {
	return path + "[" + std::to_string(index) + "]";
}

std::string SchemaTypeName(const JsonValue &schema) {
	auto type_schema = ObjectField(schema, "type");
	if (type_schema && type_schema->type == JsonValueType::STRING) {
		return type_schema->string_value;
	}
	if (type_schema && type_schema->type == JsonValueType::ARRAY) {
		std::set<std::string> types;
		for (auto &entry : type_schema->array_value) {
			if (entry.type == JsonValueType::STRING && entry.string_value != "null") {
				types.insert(entry.string_value);
			}
		}
		if (types.size() == 1) {
			return *types.begin();
		}
		if (types == std::set<std::string> {"integer", "number"}) {
			return "number";
		}
		// Mixed types such as ["string", "integer"] have no single column type, so keep the JSON text.
		return types.empty() ? "null" : "json";
	}
	if (ObjectField(schema, "properties")) {
		return "object";
	}
	if (ObjectField(schema, "items")) {
		return "array";
	}
	return "json";
}

// Resolve the local JSON Pointer subset shared by record binding and response validation.
const JsonValue *ResolveLocalSchemaReference(const JsonValue &root, const std::string &reference,
                                             bool allow_array_elements) {
	if (reference.empty() || reference[0] != '#') {
		return nullptr;
	}
	auto pointer = reference.substr(1);
	const JsonValue *node = &root;
	size_t position = 0;
	while (node && position < pointer.size()) {
		if (pointer[position] != '/') {
			return nullptr;
		}
		auto next = pointer.find('/', position + 1);
		auto token = pointer.substr(position + 1, next == std::string::npos ? std::string::npos : next - position - 1);
		std::string unescaped;
		for (size_t i = 0; i < token.size(); i++) {
			if (token[i] == '~') {
				if (i + 1 >= token.size() || (token[i + 1] != '0' && token[i + 1] != '1')) {
					return nullptr;
				}
				unescaped += token[++i] == '0' ? '~' : '/';
			} else {
				unescaped += token[i];
			}
		}
		if (node->type == JsonValueType::ARRAY && allow_array_elements) {
			if (unescaped.empty() || (unescaped.size() > 1 && unescaped[0] == '0')) {
				return nullptr;
			}
			idx_t index = 0;
			for (auto digit : unescaped) {
				if (digit < '0' || digit > '9' || index >= node->array_value.size()) {
					return nullptr;
				}
				index = index * 10 + static_cast<idx_t>(digit - '0');
			}
			node = index < node->array_value.size() ? &node->array_value[index] : nullptr;
		} else {
			node = ObjectField(*node, unescaped);
		}
		position = next == std::string::npos ? pointer.size() : next;
	}
	return node;
}

//! Follows a local "$ref" (for example "#/$defs/Address") and unwraps an anyOf or oneOf with one non-null branch,
//! so {"anyOf": [{"type": "string"}, {"type": "null"}]} maps like {"type": "string"}.
const JsonValue *ResolveSchemaNode(const JsonValue &root, const JsonValue *schema, idx_t depth = 0) {
	if (depth > 32 || schema->type != JsonValueType::OBJECT) {
		return schema;
	}
	auto ref = ObjectField(*schema, "$ref");
	if (ref && ref->type == JsonValueType::STRING && !ref->string_value.empty() && ref->string_value[0] == '#') {
		// Preserve the existing object-only reference lookup used to choose SQL column types.
		auto node = ResolveLocalSchemaReference(root, ref->string_value, false);
		return node ? ResolveSchemaNode(root, node, depth + 1) : schema;
	}
	if (ObjectField(*schema, "type") || ObjectField(*schema, "properties")) {
		return schema;
	}
	for (auto keyword : {"anyOf", "oneOf"}) {
		auto branches = ObjectField(*schema, keyword);
		if (!branches || branches->type != JsonValueType::ARRAY) {
			continue;
		}
		const JsonValue *only = nullptr;
		idx_t non_null = 0;
		for (auto &branch : branches->array_value) {
			auto resolved = ResolveSchemaNode(root, &branch, depth + 1);
			if (SchemaTypeName(*resolved) != "null") {
				only = resolved;
				non_null++;
			}
		}
		if (non_null == 1) {
			return only;
		}
	}
	return schema;
}

//! Bounds the expansion of a response schema into SQL columns.
struct SchemaExpansion {
	//! Object schemas currently being expanded; a "$ref" back to one of them is a recursive schema.
	std::vector<const JsonValue *> active;
	idx_t properties = 0;
	bool too_large = false;
};

constexpr idx_t MAX_SCHEMA_COLUMN_PROPERTIES = 10000;

void ExtractSchemaPropertyList(const JsonValue &root, const JsonValue &schema_p,
                               std::vector<JsonSchemaProperty> &properties, SchemaExpansion &expansion) {
	auto &schema = *ResolveSchemaNode(root, &schema_p);
	if (schema.type != JsonValueType::OBJECT) {
		return;
	}
	auto properties_schema = ObjectField(schema, "properties");
	if (!properties_schema || properties_schema->type != JsonValueType::OBJECT) {
		return;
	}
	// A recursive schema has no finite column type. Leave the property without children so it maps to JSON text;
	// response validation still follows the reference.
	if (std::find(expansion.active.begin(), expansion.active.end(), &schema) != expansion.active.end()) {
		return;
	}
	expansion.active.push_back(&schema);
	auto required_schema = ObjectField(schema, "required");
	for (auto &name : properties_schema->object_keys) {
		// Shared references are expanded once per use, so nested sharing grows exponentially.
		if (expansion.too_large || ++expansion.properties > MAX_SCHEMA_COLUMN_PROPERTIES) {
			expansion.too_large = true;
			break;
		}
		auto &property_schema = *ResolveSchemaNode(root, &properties_schema->object_value.at(name));
		JsonSchemaProperty property;
		property.name = name;
		property.type = property_schema.type == JsonValueType::OBJECT ? SchemaTypeName(property_schema) : "json";
		property.required = false;
		if (required_schema && required_schema->type == JsonValueType::ARRAY) {
			for (auto &required : required_schema->array_value) {
				if (required.type == JsonValueType::STRING && required.string_value == property.name) {
					property.required = true;
					break;
				}
			}
		}
		if (property.type == "object" && property_schema.type == JsonValueType::OBJECT) {
			ExtractSchemaPropertyList(root, property_schema, property.children, expansion);
		}
		if (property.type == "array" && property_schema.type == JsonValueType::OBJECT) {
			auto items_schema = ObjectField(property_schema, "items");
			if (items_schema && items_schema->type == JsonValueType::OBJECT) {
				auto &item_schema = *ResolveSchemaNode(root, items_schema);
				property.item_type = SchemaTypeName(item_schema);
				if (property.item_type == "object") {
					ExtractSchemaPropertyList(root, item_schema, property.item_children, expansion);
				}
			}
		}
		properties.push_back(std::move(property));
	}
	expansion.active.pop_back();
}

bool RegexMatches(const std::string &value, const std::string &pattern, const std::string &path, std::string &error) {
	static std::mutex regex_cache_mutex;
	static std::unordered_map<std::string, std::shared_ptr<duckdb_re2::RE2>> regex_cache;
	constexpr size_t max_regex_cache_entries = 256;
	try {
		std::shared_ptr<duckdb_re2::RE2> regex;
		{
			std::lock_guard<std::mutex> lock(regex_cache_mutex);
			auto entry = regex_cache.find(pattern);
			if (entry == regex_cache.end()) {
				if (regex_cache.size() >= max_regex_cache_entries) {
					regex_cache.clear();
				}
				regex = std::make_shared<duckdb_re2::RE2>(pattern);
				if (!regex->ok()) {
					error = path + " schema pattern is invalid: " + regex->error();
					return false;
				}
				regex_cache.emplace(pattern, regex);
			} else {
				regex = entry->second;
			}
		}
		return duckdb_re2::RE2::PartialMatch(duckdb_re2::StringPiece(value.data(), value.size()), *regex);
	} catch (std::exception &ex) {
		error = path + " schema pattern is invalid: " + ex.what();
		return false;
	}
}

struct SchemaValidationContext {
	const JsonValue &root;
	std::vector<std::pair<const JsonValue *, const JsonValue *>> references;
	std::string schema_error;
};

bool ValidateJsonValueAgainstSchema(const JsonValue &value, const JsonValue &schema, const std::string &path,
                                    std::string &error, SchemaValidationContext &context) {
	if (schema.type == JsonValueType::BOOLEAN) {
		if (!schema.boolean_value) {
			error = path + " is not allowed by false schema";
		}
		return schema.boolean_value;
	}
	if (schema.type != JsonValueType::OBJECT) {
		return true;
	}
	auto ref = ObjectField(schema, "$ref");
	if (ref) {
		auto target = ref->type == JsonValueType::STRING
		                  ? ResolveLocalSchemaReference(context.root, ref->string_value, true)
		                  : nullptr;
		if (!target || (target->type != JsonValueType::OBJECT && target->type != JsonValueType::BOOLEAN)) {
			context.schema_error = path + " has an unresolved or unsupported schema $ref";
			error = context.schema_error;
			return false;
		}
		auto edge = std::make_pair(&value, &schema);
		if (context.references.size() >= 128 ||
		    std::find(context.references.begin(), context.references.end(), edge) != context.references.end()) {
			context.schema_error = path + " has a cyclic or excessively nested schema $ref";
			error = context.schema_error;
			return false;
		}
		context.references.push_back(edge);
		auto valid = ValidateJsonValueAgainstSchema(value, *target, path, error, context);
		context.references.pop_back();
		if (!valid) {
			return false;
		}
		// A reference and its sibling constraints must both hold.
	}
	auto all_of_schema = ObjectField(schema, "allOf");
	if (all_of_schema && all_of_schema->type == JsonValueType::ARRAY) {
		for (idx_t i = 0; i < all_of_schema->array_value.size(); i++) {
			std::string child_error;
			if (!ValidateJsonValueAgainstSchema(value, all_of_schema->array_value[i], path, child_error, context)) {
				error = path + " failed allOf schema " + std::to_string(i) + ": " + child_error;
				return false;
			}
		}
	}
	auto any_of_schema = ObjectField(schema, "anyOf");
	if (any_of_schema && any_of_schema->type == JsonValueType::ARRAY) {
		auto matched = false;
		for (auto &candidate : any_of_schema->array_value) {
			std::string child_error;
			if (ValidateJsonValueAgainstSchema(value, candidate, path, child_error, context)) {
				matched = true;
				break;
			}
		}
		if (!matched) {
			error = path + " does not match any schema in anyOf";
			return false;
		}
	}
	auto one_of_schema = ObjectField(schema, "oneOf");
	if (one_of_schema && one_of_schema->type == JsonValueType::ARRAY) {
		idx_t matches = 0;
		for (auto &candidate : one_of_schema->array_value) {
			std::string child_error;
			if (ValidateJsonValueAgainstSchema(value, candidate, path, child_error, context)) {
				matches++;
			}
		}
		if (matches != 1) {
			error = path + " matched " + std::to_string(matches) + " schemas in oneOf";
			return false;
		}
	}
	auto not_schema = ObjectField(schema, "not");
	if (not_schema) {
		std::string child_error;
		if (ValidateJsonValueAgainstSchema(value, *not_schema, path, child_error, context)) {
			error = path + " matched schema in not";
			return false;
		}
	}
	auto const_schema = ObjectField(schema, "const");
	if (const_schema && !JsonValueEquals(value, *const_schema)) {
		error = path + " does not match schema const";
		return false;
	}
	auto enum_schema = ObjectField(schema, "enum");
	if (enum_schema && enum_schema->type == JsonValueType::ARRAY) {
		auto matched = false;
		for (auto &allowed : enum_schema->array_value) {
			if (JsonValueEquals(value, allowed)) {
				matched = true;
				break;
			}
		}
		if (!matched) {
			error = path + " does not match any schema enum value";
			return false;
		}
	}
	auto type_schema = ObjectField(schema, "type");
	if (type_schema && !SchemaTypeAllows(*type_schema, value)) {
		error = path + " expected " +
		        (type_schema->type == JsonValueType::STRING ? type_schema->string_value : "one of schema type values") +
		        " but got " + JsonTypeName(value);
		return false;
	}
	if (value.type == JsonValueType::NUMBER) {
		double numeric_bound;
		auto exclusive_minimum = ObjectField(schema, "exclusiveMinimum");
		if (exclusive_minimum && exclusive_minimum->type == JsonValueType::NUMBER &&
		    CompareJsonNumbers(value, *exclusive_minimum) <= 0) {
			error = path + " must be greater than " + JsonDouble(exclusive_minimum->number_value);
			return false;
		}
		if (exclusive_minimum && exclusive_minimum->type == JsonValueType::BOOLEAN &&
		    exclusive_minimum->boolean_value && SchemaNumberField(schema, "minimum", numeric_bound) &&
		    CompareJsonNumbers(value, *ObjectField(schema, "minimum")) <= 0) {
			error = path + " must be greater than " + JsonDouble(numeric_bound);
			return false;
		}
		if (SchemaNumberField(schema, "minimum", numeric_bound) &&
		    CompareJsonNumbers(value, *ObjectField(schema, "minimum")) < 0) {
			error = path + " must be greater than or equal to " + JsonDouble(numeric_bound);
			return false;
		}
		auto exclusive_maximum = ObjectField(schema, "exclusiveMaximum");
		if (exclusive_maximum && exclusive_maximum->type == JsonValueType::NUMBER &&
		    CompareJsonNumbers(value, *exclusive_maximum) >= 0) {
			error = path + " must be less than " + JsonDouble(exclusive_maximum->number_value);
			return false;
		}
		if (exclusive_maximum && exclusive_maximum->type == JsonValueType::BOOLEAN &&
		    exclusive_maximum->boolean_value && SchemaNumberField(schema, "maximum", numeric_bound) &&
		    CompareJsonNumbers(value, *ObjectField(schema, "maximum")) >= 0) {
			error = path + " must be less than " + JsonDouble(numeric_bound);
			return false;
		}
		if (SchemaNumberField(schema, "maximum", numeric_bound) &&
		    CompareJsonNumbers(value, *ObjectField(schema, "maximum")) > 0) {
			error = path + " must be less than or equal to " + JsonDouble(numeric_bound);
			return false;
		}
		if (SchemaNumberField(schema, "multipleOf", numeric_bound) && numeric_bound > 0) {
			auto &divisor = *ObjectField(schema, "multipleOf");
			if (IsJsonInteger(value) && IsJsonInteger(divisor)) {
				auto divisor_text = ExactIntegerText(divisor);
				if (!IsExactIntegerMultiple(ExactIntegerText(value), divisor_text)) {
					error = path + " must be a multiple of " + divisor_text;
					return false;
				}
			} else {
				auto remainder = std::fmod(std::fabs(value.number_value), numeric_bound);
				auto tolerance = std::max(1e-12, std::fabs(numeric_bound) * 1e-12);
				if (remainder > tolerance && std::fabs(remainder - numeric_bound) > tolerance) {
					error = path + " must be a multiple of " + JsonDouble(numeric_bound);
					return false;
				}
			}
		}
	}
	if (value.type == JsonValueType::STRING) {
		// JSON Schema lengths count Unicode code points, including combining marks.
		auto string_length = std::count_if(value.string_value.begin(), value.string_value.end(),
		                                   [](unsigned char c) { return (c & 0xc0U) != 0x80; });
		int64_t string_limit;
		if (SchemaNonNegativeIntegerField(schema, "minLength", string_limit) && string_length < string_limit) {
			error = path + " length must be at least " + std::to_string(string_limit);
			return false;
		}
		if (SchemaNonNegativeIntegerField(schema, "maxLength", string_limit) && string_length > string_limit) {
			error = path + " length must be at most " + std::to_string(string_limit);
			return false;
		}
		auto pattern_schema = ObjectField(schema, "pattern");
		if (pattern_schema && pattern_schema->type == JsonValueType::STRING) {
			std::string pattern_error;
			if (!RegexMatches(value.string_value, pattern_schema->string_value, path, pattern_error)) {
				error = pattern_error.empty() ? path + " does not match schema pattern" : pattern_error;
				return false;
			}
		}
	}
	if (value.type == JsonValueType::OBJECT) {
		auto properties_schema = ObjectField(schema, "properties");
		auto pattern_properties_schema = ObjectField(schema, "patternProperties");
		auto additional_schema = ObjectField(schema, "additionalProperties");
		std::set<std::string> matched_pattern_properties;
		auto required_schema = ObjectField(schema, "required");
		int64_t property_limit;
		if (SchemaNonNegativeIntegerField(schema, "minProperties", property_limit) &&
		    value.object_value.size() < static_cast<idx_t>(property_limit)) {
			error = path + " must have at least " + std::to_string(property_limit) + " properties";
			return false;
		}
		if (SchemaNonNegativeIntegerField(schema, "maxProperties", property_limit) &&
		    value.object_value.size() > static_cast<idx_t>(property_limit)) {
			error = path + " must have at most " + std::to_string(property_limit) + " properties";
			return false;
		}
		if (required_schema && required_schema->type == JsonValueType::ARRAY) {
			for (auto &required : required_schema->array_value) {
				if (required.type != JsonValueType::STRING) {
					continue;
				}
				if (value.object_value.find(required.string_value) == value.object_value.end()) {
					error = JsonPathChild(path, required.string_value) + " is required";
					return false;
				}
			}
		}
		auto property_names_schema = ObjectField(schema, "propertyNames");
		if (property_names_schema) {
			for (auto &property : value.object_value) {
				JsonValue property_name;
				property_name.type = JsonValueType::STRING;
				property_name.string_value = property.first;
				if (!ValidateJsonValueAgainstSchema(property_name, *property_names_schema,
				                                    JsonPathChild(path, property.first), error, context)) {
					return false;
				}
			}
		}
		if (properties_schema && properties_schema->type == JsonValueType::OBJECT) {
			for (auto &property_schema : properties_schema->object_value) {
				auto property = value.object_value.find(property_schema.first);
				if (property != value.object_value.end() &&
				    !ValidateJsonValueAgainstSchema(property->second, property_schema.second,
				                                    JsonPathChild(path, property_schema.first), error, context)) {
					return false;
				}
			}
		}
		if (pattern_properties_schema && pattern_properties_schema->type == JsonValueType::OBJECT) {
			for (auto &property : value.object_value) {
				for (auto &pattern_schema : pattern_properties_schema->object_value) {
					std::string pattern_error;
					if (!RegexMatches(property.first, pattern_schema.first, JsonPathChild(path, property.first),
					                  pattern_error)) {
						if (!pattern_error.empty()) {
							error = pattern_error;
							return false;
						}
						continue;
					}
					if (additional_schema) {
						matched_pattern_properties.insert(property.first);
					}
					if (!ValidateJsonValueAgainstSchema(property.second, pattern_schema.second,
					                                    JsonPathChild(path, property.first), error, context)) {
						return false;
					}
				}
			}
		}
		auto dependent_required_schema = ObjectField(schema, "dependentRequired");
		if (dependent_required_schema && dependent_required_schema->type == JsonValueType::OBJECT) {
			for (auto &dependency : dependent_required_schema->object_value) {
				if (value.object_value.find(dependency.first) == value.object_value.end() ||
				    dependency.second.type != JsonValueType::ARRAY) {
					continue;
				}
				for (auto &required : dependency.second.array_value) {
					if (required.type != JsonValueType::STRING) {
						continue;
					}
					if (value.object_value.find(required.string_value) == value.object_value.end()) {
						error = JsonPathChild(path, required.string_value) + " is required by dependentRequired";
						return false;
					}
				}
			}
		}
		if (additional_schema) {
			for (auto &property : value.object_value) {
				auto declared =
				    properties_schema && properties_schema->type == JsonValueType::OBJECT &&
				    properties_schema->object_value.find(property.first) != properties_schema->object_value.end();
				if (declared || matched_pattern_properties.find(property.first) != matched_pattern_properties.end()) {
					continue;
				}
				if (additional_schema->type == JsonValueType::BOOLEAN && !additional_schema->boolean_value) {
					error = JsonPathChild(path, property.first) + " is not allowed by additionalProperties";
					return false;
				}
				if (!ValidateJsonValueAgainstSchema(property.second, *additional_schema,
				                                    JsonPathChild(path, property.first), error, context)) {
					return false;
				}
			}
		}
	}
	if (value.type == JsonValueType::ARRAY) {
		int64_t item_limit;
		if (SchemaNonNegativeIntegerField(schema, "minItems", item_limit) &&
		    value.array_value.size() < static_cast<idx_t>(item_limit)) {
			error = path + " must have at least " + std::to_string(item_limit) + " items";
			return false;
		}
		if (SchemaNonNegativeIntegerField(schema, "maxItems", item_limit) &&
		    value.array_value.size() > static_cast<idx_t>(item_limit)) {
			error = path + " must have at most " + std::to_string(item_limit) + " items";
			return false;
		}
		auto unique_items_schema = ObjectField(schema, "uniqueItems");
		if (unique_items_schema && unique_items_schema->type == JsonValueType::BOOLEAN &&
		    unique_items_schema->boolean_value) {
			std::unordered_map<size_t, std::vector<const JsonValue *>> seen_items;
			seen_items.reserve(value.array_value.size());
			for (idx_t i = 0; i < value.array_value.size(); i++) {
				auto &same_hash_items = seen_items[JsonValueHash(value.array_value[i])];
				for (auto earlier : same_hash_items) {
					if (JsonValueEquals(*earlier, value.array_value[i])) {
						error = JsonPathIndex(path, i) + " duplicates an earlier item";
						return false;
					}
				}
				same_hash_items.push_back(&value.array_value[i]);
			}
		}
		auto items_schema = ObjectField(schema, "items");
		if (items_schema && items_schema->type != JsonValueType::ARRAY) {
			for (idx_t i = 0; i < value.array_value.size(); i++) {
				if (!ValidateJsonValueAgainstSchema(value.array_value[i], *items_schema, JsonPathIndex(path, i), error,
				                                    context)) {
					return false;
				}
			}
		}
		auto contains_schema = ObjectField(schema, "contains");
		if (contains_schema) {
			idx_t matches = 0;
			for (auto &item : value.array_value) {
				std::string child_error;
				if (ValidateJsonValueAgainstSchema(item, *contains_schema, path, child_error, context)) {
					matches++;
				}
			}
			int64_t contains_limit = 1;
			SchemaNonNegativeIntegerField(schema, "minContains", contains_limit);
			if (matches < static_cast<idx_t>(contains_limit)) {
				error = path + " must contain at least " + std::to_string(contains_limit) + " matching items";
				return false;
			}
			if (SchemaNonNegativeIntegerField(schema, "maxContains", contains_limit) &&
			    matches > static_cast<idx_t>(contains_limit)) {
				error = path + " must contain at most " + std::to_string(contains_limit) + " matching items";
				return false;
			}
		}
	}
	return true;
}

int64_t FindYyjsonIntegerValue(duckdb_yyjson::yyjson_val *root, const std::string &key) {
	int64_t value = -1;
	if (FindYyjsonIntegerField(root, key, value)) {
		return value;
	}
	return -1;
}

size_t MaxHttpResponseBytes() {
	auto configured = GetEnv("DUCKDB_AI_MAX_RESPONSE_BYTES");
	if (configured.empty()) {
		return DEFAULT_MAX_HTTP_RESPONSE_BYTES;
	}
	try {
		size_t parsed = 0;
		auto value = std::stoull(configured, &parsed);
		if (parsed != configured.size() || value == 0 || value > MAX_HTTP_RESPONSE_BYTES_LIMIT) {
			throw InvalidInputException("DUCKDB_AI_MAX_RESPONSE_BYTES must be between 1 and %llu",
			                            static_cast<unsigned long long>(MAX_HTTP_RESPONSE_BYTES_LIMIT));
		}
		return static_cast<size_t>(value);
	} catch (InvalidInputException &) {
		throw;
	} catch (...) {
		throw InvalidInputException("DUCKDB_AI_MAX_RESPONSE_BYTES must be an integer between 1 and %llu",
		                            static_cast<unsigned long long>(MAX_HTTP_RESPONSE_BYTES_LIMIT));
	}
}

struct ResponseWriteState {
	explicit ResponseWriteState(size_t max_bytes_p) : max_bytes(max_bytes_p) {
	}

	std::string body;
	size_t max_bytes;
	bool limit_exceeded = false;
};

size_t WriteCallback(char *ptr, size_t size, size_t nmemb, void *userdata) {
	auto response = reinterpret_cast<ResponseWriteState *>(userdata);
	if (size != 0 && nmemb > std::numeric_limits<size_t>::max() / size) {
		response->limit_exceeded = true;
		return 0;
	}
	auto incoming_bytes = size * nmemb;
	if (incoming_bytes > response->max_bytes || response->body.size() > response->max_bytes - incoming_bytes) {
		response->limit_exceeded = true;
		return 0;
	}
	// An exception must not unwind through libcurl's C frames.
	try {
		response->body.append(ptr, incoming_bytes);
	} catch (std::exception &) {
		response->limit_exceeded = true;
		return 0;
	}
	return incoming_bytes;
}

void ValidateHttpHeader(const std::string &header) {
	if (header.find('\r') != std::string::npos || header.find('\n') != std::string::npos ||
	    header.find('\0') != std::string::npos) {
		throw InvalidInputException("AI HTTP header value contains prohibited control characters");
	}
}

//! A cancelled query and one past DuckDB's max_execution_time both stop provider work: waits, retries and requests in
//! flight. The checks read the clock, since a single model call can outlast the deadline on its own.
bool ClientInterrupted(ClientContext *context) {
	if (!context) {
		return false;
	}
	try {
		context->BlockingInterruptCheck();
	} catch (InterruptException &) {
		return true;
	}
	return false;
}

//! Throws the interrupt with DuckDB's own message, which says whether the query was cancelled or timed out.
void ThrowIfClientInterrupted(ClientContext *context) {
	if (context) {
		context->BlockingInterruptCheck();
	}
}

struct CurlHeaderCapture {
	long retry_after_ms = -1;
};

long ParseRetryAfterMs(const std::string &value) {
	auto trimmed = TrimAscii(value);
	if (trimmed.empty()) {
		return -1;
	}
	try {
		size_t parsed = 0;
		auto seconds = std::stol(trimmed, &parsed);
		if (parsed == trimmed.size() && seconds >= 0) {
			return seconds > 3600 ? 3600000 : seconds * 1000;
		}
	} catch (...) {
	}
	auto retry_time = curl_getdate(trimmed.c_str(), nullptr);
	if (retry_time < 0) {
		return -1;
	}
	auto now = std::time(nullptr);
	if (retry_time <= now) {
		return 0;
	}
	auto seconds = retry_time - now;
	return seconds > 3600 ? 3600000 : static_cast<long>(seconds * 1000);
}

size_t HeaderCallback(char *buffer, size_t size, size_t nitems, void *userdata) {
	auto total = size * nitems;
	auto capture = reinterpret_cast<CurlHeaderCapture *>(userdata);
	// An exception must not unwind through libcurl's C frames; a header that cannot be read is skipped.
	try {
		std::string header(buffer, total);
		auto lower_header = LowerAscii(header);
		const std::string prefix = "retry-after:";
		if (lower_header.compare(0, prefix.size(), prefix) == 0) {
			capture->retry_after_ms = ParseRetryAfterMs(header.substr(prefix.size()));
		}
	} catch (std::exception &) {
	}
	return total;
}

struct CurlProgressState {
	ClientContext *client_context;
};

int CurlProgressCallback(void *clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
	auto state = reinterpret_cast<CurlProgressState *>(clientp);
	return ClientInterrupted(state ? state->client_context : nullptr) ? 1 : 0;
}

// The fallbacks below read the environment for options that were not snapshotted at bind time. They use the same
// strict parsing and ranges as SnapshotEnvironmentOptionsInternal so both paths accept and reject the same values.
long TimeoutSeconds() {
	int64_t timeout = 120;
	TryReadEnvInt64("DUCKDB_AI_TIMEOUT_SECONDS", timeout, 1, 31536000);
	return static_cast<long>(timeout);
}

long TimeoutSeconds(const CompletionOptions &options) {
	if (!options.has_timeout_seconds) {
		return TimeoutSeconds();
	}
	if (options.timeout_seconds <= 0) {
		throw InvalidInputException("AI timeout must be a positive integer");
	}
	return static_cast<long>(options.timeout_seconds);
}

long ConnectTimeoutSeconds(long timeout_seconds) {
	int64_t timeout = 0;
	if (!TryReadEnvInt64("DUCKDB_AI_CONNECT_TIMEOUT_SECONDS", timeout, 1, 31536000)) {
		return std::max<long>(1, std::min<long>(10, timeout_seconds));
	}
	if (timeout > timeout_seconds) {
		throw InvalidInputException("DUCKDB_AI_CONNECT_TIMEOUT_SECONDS must be between 1 and the total timeout");
	}
	return static_cast<long>(timeout);
}

long ConnectTimeoutSeconds(const CompletionOptions &options, long timeout_seconds) {
	if (!options.has_connect_timeout_seconds) {
		return ConnectTimeoutSeconds(timeout_seconds);
	}
	auto connect_timeout_seconds = static_cast<long>(options.connect_timeout_seconds);
	if (connect_timeout_seconds <= 0 || connect_timeout_seconds > timeout_seconds) {
		throw InvalidInputException("AI connect timeout must be between 1 and the total timeout");
	}
	return connect_timeout_seconds;
}

long RetryCount(const CompletionOptions &options) {
	if (options.has_retry_count) {
		return static_cast<long>(options.retry_count);
	}
	int64_t retry_count = 0;
	TryReadEnvInt64("DUCKDB_AI_RETRY_COUNT", retry_count, 0, 10);
	return static_cast<long>(retry_count);
}

long RetryBackoffMs(const CompletionOptions &options) {
	if (options.has_retry_backoff_ms) {
		return static_cast<long>(options.retry_backoff_ms);
	}
	int64_t retry_backoff_ms = 1000;
	TryReadEnvInt64("DUCKDB_AI_RETRY_BACKOFF_MS", retry_backoff_ms, 0, 60000);
	return static_cast<long>(retry_backoff_ms);
}

int64_t MaxConcurrentRequests(const CompletionOptions &options) {
	if (options.has_max_concurrent_requests) {
		return options.max_concurrent_requests;
	}
	int64_t max_concurrent_requests = 0;
	TryReadEnvInt64("DUCKDB_AI_MAX_CONCURRENT_REQUESTS", max_concurrent_requests, 0, MAX_PROVIDER_CHUNK_WORKERS);
	return max_concurrent_requests;
}

int64_t MinRequestIntervalMs(const CompletionOptions &options) {
	if (options.has_min_request_interval_ms) {
		return options.min_request_interval_ms;
	}
	int64_t min_request_interval_ms = 0;
	TryReadEnvInt64("DUCKDB_AI_MIN_REQUEST_INTERVAL_MS", min_request_interval_ms, 0, 60000);
	return min_request_interval_ms;
}

int64_t TokenLimitPerMinute(const CompletionOptions &options) {
	if (options.has_token_limit_per_minute) {
		return options.token_limit_per_minute;
	}
	int64_t token_limit_per_minute = 0;
	TryReadEnvInt64("DUCKDB_AI_TOKEN_LIMIT_PER_MINUTE", token_limit_per_minute, 0, MAX_TOKEN_LIMIT_PER_MINUTE);
	return token_limit_per_minute;
}

void PruneProviderTokenWindow(ProviderRuntimeState &state, std::chrono::steady_clock::time_point now) {
	auto cutoff = now - std::chrono::minutes(1);
	while (!state.provider_token_window.empty() && state.provider_token_window.front().first <= cutoff) {
		state.provider_token_window_tokens -= state.provider_token_window.front().second;
		state.provider_token_window.pop_front();
	}
	if (state.provider_token_window_tokens < 0) {
		state.provider_token_window_tokens = 0;
	}
}

int64_t ProfileTokenEstimate(const std::string &text, double multiplier) {
	auto estimate = std::ceil(static_cast<double>(EstimateTokenCount(text)) * multiplier);
	if (!std::isfinite(estimate) || estimate > static_cast<double>(MAX_TOKEN_LIMIT_PER_MINUTE)) {
		throw InvalidInputException("Estimated request token count is too large");
	}
	return static_cast<int64_t>(estimate);
}

int64_t EstimatedCompletionInputTokens(const std::string &prompt, const CompletionOptions &options, double multiplier) {
	return ProfileTokenEstimate(prompt, multiplier) + ProfileTokenEstimate(options.system_prompt, multiplier) +
	       ProfileTokenEstimate(options.response_schema, multiplier);
}

bool IsDecisionFunction(const std::string &function_name) {
	return function_name == "ai_eval_decision" || function_name == "ai_auto_decision" || function_name == "ai_decide" ||
	       function_name == "ai_jev" || function_name == "ai_decision_request_json" ||
	       function_name == "ai_decision_plan";
}

int64_t EstimatedOutputTokens(const CompletionOptions &options, const std::string &protocol) {
	// ai_classify and ai_filter can also use Jev. Only the resolved protocol
	// tells us whether these wrappers generate text or return a typed decision.
	if (IsDecisionProtocol(protocol)) {
		return 0;
	}
	return options.has_max_tokens ? options.max_tokens : DEFAULT_COMPLETION_OUTPUT_TOKEN_ESTIMATE;
}

int64_t EstimatedCompletionTokens(const std::string &prompt, const CompletionOptions &options) {
	auto capabilities = GetProviderCapabilities(options);
	auto output_estimate = EstimatedOutputTokens(options, capabilities.protocol);
	auto input_estimate = EstimatedCompletionInputTokens(prompt, options, capabilities.token_estimate_multiplier);
	// Pacing caps reservations at the configured window. Keep a large positive
	// output limit positive even when the combined estimate cannot fit in BIGINT.
	if (output_estimate > std::numeric_limits<int64_t>::max() - input_estimate) {
		return std::numeric_limits<int64_t>::max();
	}
	return input_estimate + output_estimate;
}

int64_t TokenReservation(int64_t estimated_tokens, int64_t token_limit_per_minute) {
	if (estimated_tokens <= 0 || token_limit_per_minute <= 0) {
		return 0;
	}
	return std::min(estimated_tokens, token_limit_per_minute);
}

//! One counter per statement, shared by every vector, function and provider worker.
//! Load settings on the first attempt so prepared statements use the current limits.
class QueryRequestLimits : public ClientContextState {
public:
	explicit QueryRequestLimits(ClientContext &context)
	    : max_requests(ReadLimit(context, "duckdb_ai_max_requests_per_query", -1)),
	      stop_after(ReadLimit(context, "duckdb_ai_stop_after_failures", 0)) {
	}

	static shared_ptr<QueryRequestLimits> Get(ClientContext *context) {
		if (!context) {
			return nullptr;
		}
		auto limits = context->registered_state->GetOrCreate<QueryRequestLimits>(KEY, *context);
		return limits->max_requests >= 0 || limits->stop_after > 0 ? limits : nullptr;
	}

	void QueryEnd(ClientContext &context) override {
		context.registered_state->Remove(KEY);
	}

	void Check(bool reserve = false) {
		std::lock_guard<std::mutex> lock(mutex);
		if (stop_after && failures >= stop_after) {
			throw InvalidInputException(
			    "Stopped after %lld consecutive provider failures (duckdb_ai_stop_after_failures)",
			    static_cast<long long>(stop_after));
		}
		if (max_requests >= 0 && attempts >= max_requests) {
			throw InvalidInputException("Reached duckdb_ai_max_requests_per_query (%lld)",
			                            static_cast<long long>(max_requests));
		}
		if (reserve) {
			attempts++;
		}
	}

	void Finish(long status) {
		if (!stop_after) {
			return;
		}
		// Count terminal outages and auth failures, never intermediate retries, 413 splits or local validation.
		std::lock_guard<std::mutex> lock(mutex);
		if (failures < stop_after) {
			failures =
			    status == 0 || status == 401 || status == 403 || status == 429 || status >= 500 ? failures + 1 : 0;
		}
	}

private:
	static constexpr const char *KEY = "duckdb_ai_query_request_limits";

	static int64_t ReadLimit(ClientContext &context, const char *name, int64_t minimum) {
		Value value;
		if (!context.TryGetCurrentSetting(Identifier(name), value) || value.IsNull()) {
			return minimum;
		}
		auto limit = BigIntValue::Get(value);
		if (limit < minimum) {
			throw InvalidInputException("%s must be at least %lld", name, static_cast<long long>(minimum));
		}
		return limit;
	}

	const int64_t max_requests;
	const int64_t stop_after;
	std::mutex mutex;
	int64_t attempts = 0;
	int64_t failures = 0;
};

class ProviderRequestGuard {
public:
	ProviderRequestGuard(const CompletionOptions &options, int64_t estimated_tokens, QueryRequestLimits *limits)
	    : state(RuntimeState(options)), max_concurrent_requests(MaxConcurrentRequests(options)),
	      min_request_interval_ms(MinRequestIntervalMs(options)), token_limit_per_minute(TokenLimitPerMinute(options)),
	      request_tokens(TokenReservation(estimated_tokens, token_limit_per_minute)),
	      client_context(options.client_context) {
		if (max_concurrent_requests <= 0 && min_request_interval_ms <= 0 && token_limit_per_minute <= 0) {
			if (limits) {
				limits->Check(true);
			}
			return;
		}

		std::unique_lock<std::mutex> lock(state.provider_control_mutex);
		while (true) {
			ThrowIfClientInterrupted(client_context);
			auto now = std::chrono::steady_clock::now();
			PruneProviderTokenWindow(state, now);
			auto concurrency_ready =
			    max_concurrent_requests <= 0 || state.active_provider_requests < max_concurrent_requests;
			auto rate_ready =
			    min_request_interval_ms <= 0 || !state.has_last_provider_request_start ||
			    now >= state.last_provider_request_start + std::chrono::milliseconds(min_request_interval_ms);
			auto token_ready = token_limit_per_minute <= 0 ||
			                   state.provider_token_window_tokens + request_tokens <= token_limit_per_minute;
			auto ready = concurrency_ready && rate_ready && token_ready;
			if (limits) {
				// Check while waiting too. Exhausted queries should not wait for a token refill.
				limits->Check(ready);
			}
			if (ready) {
				break;
			}
			if (!concurrency_ready) {
				state.provider_control_cv.wait_for(lock, std::chrono::milliseconds(100));
			} else {
				std::chrono::steady_clock::time_point wake_at;
				bool has_wake_at = false;
				auto set_wake_at = [&](std::chrono::steady_clock::time_point candidate) {
					if (!has_wake_at || candidate < wake_at) {
						wake_at = candidate;
						has_wake_at = true;
					}
				};
				if (!rate_ready) {
					set_wake_at(state.last_provider_request_start + std::chrono::milliseconds(min_request_interval_ms));
				}
				if (!token_ready && !state.provider_token_window.empty()) {
					set_wake_at(state.provider_token_window.front().first + std::chrono::minutes(1));
				}
				if (has_wake_at) {
					state.provider_control_cv.wait_until(lock, std::min(wake_at, now + std::chrono::milliseconds(100)));
				} else {
					state.provider_control_cv.wait_for(lock, std::chrono::milliseconds(100));
				}
			}
		}
		state.active_provider_requests++;
		auto request_start = std::chrono::steady_clock::now();
		if (min_request_interval_ms > 0) {
			state.last_provider_request_start = request_start;
			state.has_last_provider_request_start = true;
		}
		if (token_limit_per_minute > 0 && request_tokens > 0) {
			state.provider_token_window.emplace_back(request_start, request_tokens);
			state.provider_token_window_tokens += request_tokens;
		}
		acquired = true;
	}

	~ProviderRequestGuard() {
		if (!acquired) {
			return;
		}
		std::lock_guard<std::mutex> lock(state.provider_control_mutex);
		state.active_provider_requests--;
		state.provider_control_cv.notify_all();
	}

private:
	ProviderRuntimeState &state;
	int64_t max_concurrent_requests;
	int64_t min_request_interval_ms;
	int64_t token_limit_per_minute;
	int64_t request_tokens;
	ClientContext *client_context;
	bool acquired = false;
};

bool IsRetryableHttpStatus(long status) {
	return status == 429 || status >= 500;
}

long RetryDelayMs(long base_backoff_ms, long attempt, long retry_after_ms) {
	// A provider may ask for a wait of up to an hour; cap it like computed backoff so a retry never parks the query.
	if (retry_after_ms >= 0) {
		return std::min<long>(retry_after_ms, 60000);
	}
	if (base_backoff_ms <= 0) {
		return 0;
	}
	auto capped_attempt = std::min<long>(attempt, 10);
	auto exponential = base_backoff_ms;
	for (long i = 0; i < capped_attempt; i++) {
		if (exponential >= 60000) {
			exponential = 60000;
			break;
		}
		exponential *= 2;
	}
	exponential = std::min<long>(exponential, 60000);
	static thread_local std::mt19937 generator(std::random_device {}());
	std::uniform_int_distribution<long> jitter(0, std::max<long>(1, exponential / 4));
	return std::min<long>(60000, exponential + jitter(generator));
}

void SleepBeforeRetry(long retry_delay_ms, ClientContext *client_context) {
	if (retry_delay_ms <= 0) {
		return;
	}
	auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(retry_delay_ms);
	while (std::chrono::steady_clock::now() < deadline) {
		ThrowIfClientInterrupted(client_context);
		auto remaining =
		    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
		std::this_thread::sleep_for(std::min<std::chrono::milliseconds>(remaining, std::chrono::milliseconds(100)));
	}
}

constexpr idx_t MAX_ERROR_BODY_BYTES = 4096;

//! Bounds a response body quoted in an error. Bodies can reach the response size limit and errors are kept in the
//! usage log, so quoting one whole would hold it in memory once per failed request.
std::string TruncateErrorBody(const std::string &body) {
	if (body.size() <= MAX_ERROR_BODY_BYTES) {
		return body;
	}
	idx_t cut = MAX_ERROR_BODY_BYTES;
	while (cut > 0 && (static_cast<unsigned char>(body[cut]) & 0xc0U) == 0x80) {
		cut--;
	}
	return body.substr(0, cut) + "... (" + std::to_string(body.size() - cut) + " more bytes)";
}

HttpResponse HttpPost(const std::string &url, const std::string &payload, const std::vector<std::string> &headers,
                      long timeout_seconds, bool throw_http_errors = true, long retry_count = 0,
                      long retry_backoff_ms = 1000, ClientContext *client_context = nullptr,
                      long connect_timeout_seconds = 0, bool get_request = false) {
	EnsureCurlGlobalInit();
	// Resolve this before the header list exists: it throws on a malformed environment value.
	if (connect_timeout_seconds <= 0) {
		connect_timeout_seconds = ConnectTimeoutSeconds(timeout_seconds);
	}
	int64_t total_elapsed_ms = 0;
	for (long attempt = 0; attempt <= retry_count; attempt++) {
		auto curl = ThreadLocalCurlHandle();
		ResponseWriteState response(MaxHttpResponseBytes());
		CurlHeaderCapture header_capture;
		CurlProgressState progress_state {client_context};
		struct curl_slist *header_list = nullptr;
		for (auto &header : headers) {
			ValidateHttpHeader(header);
		}
		for (auto &header : headers) {
			auto appended_headers = curl_slist_append(header_list, header.c_str());
			if (!appended_headers) {
				curl_slist_free_all(header_list);
				throw OutOfMemoryException("Could not allocate AI provider request headers");
			}
			header_list = appended_headers;
		}

		curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
		if (get_request) {
			curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L);
		} else {
			curl_easy_setopt(curl, CURLOPT_POST, 1L);
			curl_easy_setopt(curl, CURLOPT_POSTFIELDS, payload.c_str());
			if (payload.size() > static_cast<size_t>(std::numeric_limits<curl_off_t>::max())) {
				curl_slist_free_all(header_list);
				throw InvalidInputException("AI provider request payload is too large");
			}
			curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(payload.size()));
		}
		curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
		curl_easy_setopt(curl, CURLOPT_SHARE, SharedCurlHandle());
		curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, WriteCallback);
		curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
		curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, HeaderCallback);
		curl_easy_setopt(curl, CURLOPT_HEADERDATA, &header_capture);
		curl_easy_setopt(curl, CURLOPT_TIMEOUT, timeout_seconds);
		curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, connect_timeout_seconds);
		curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
		curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
		curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L);
		curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, CurlProgressCallback);
		curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress_state);
		ConfigureCurlTrustStore(curl);

		auto start = std::chrono::steady_clock::now();
		auto result = curl_easy_perform(curl);
		auto end = std::chrono::steady_clock::now();
		long status = 0;
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

		curl_slist_free_all(header_list);

		total_elapsed_ms += std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
		if (response.limit_exceeded) {
			throw InvalidInputException("AI HTTP response exceeded DUCKDB_AI_MAX_RESPONSE_BYTES (%llu bytes)",
			                            static_cast<unsigned long long>(response.max_bytes));
		}
		if (attempt < retry_count && (result != CURLE_OK || IsRetryableHttpStatus(status))) {
			if (result == CURLE_ABORTED_BY_CALLBACK && ClientInterrupted(client_context)) {
				ThrowIfClientInterrupted(client_context);
			}
			SleepBeforeRetry(RetryDelayMs(retry_backoff_ms, attempt, header_capture.retry_after_ms), client_context);
			continue;
		}
		if (result == CURLE_ABORTED_BY_CALLBACK && ClientInterrupted(client_context)) {
			ThrowIfClientInterrupted(client_context);
		}
		if (result != CURLE_OK) {
			throw IOException("AI provider request failed: %s", curl_easy_strerror(result));
		}
		if (throw_http_errors && (status < 200 || status >= 300)) {
			throw IOException("AI provider returned HTTP %ld: %s", status, TruncateErrorBody(response.body));
		}
		auto http_response =
		    HttpResponse(std::move(response.body), status, total_elapsed_ms, header_capture.retry_after_ms);
		http_response.retries = attempt;
		return http_response;
	}
	throw InternalException("AI provider retry loop exited unexpectedly");
}

void UsageLogWorkerLoop(ProviderRuntimeState *state) {
	while (true) {
		UsageLogJob job;
		{
			std::unique_lock<std::mutex> lock(state->usage_log_mutex);
			state->usage_log_cv.wait(lock,
			                         [&]() { return state->usage_log_shutdown || !state->usage_log_queue.empty(); });
			if (state->usage_log_shutdown) {
				// Non-strict usage logs are best-effort. Draining the queue here would block database
				// shutdown on up to MAX_USAGE_LOG_QUEUE network posts, so drop what is left instead.
				state->usage_log_queue.clear();
				return;
			}
			job = std::move(state->usage_log_queue.front());
			state->usage_log_queue.pop_front();
		}
		try {
			HttpPost(job.url, job.payload, job.headers, job.timeout_seconds, true, job.retry_count,
			         job.retry_backoff_ms);
		} catch (...) {
			// Non-strict usage logs are best-effort and must not fail later queries from the worker thread.
		}
	}
}

void StartUsageLogWorkerLocked(ProviderRuntimeState &state) {
	if (state.usage_log_worker_started) {
		return;
	}
	state.usage_log_worker = std::thread(UsageLogWorkerLoop, &state);
	state.usage_log_worker_started = true;
}

void EnqueueUsageLog(ProviderRuntimeState &state, UsageLogJob job) {
	{
		std::lock_guard<std::mutex> lock(state.usage_log_mutex);
		StartUsageLogWorkerLocked(state);
		if (state.usage_log_queue.size() >= MAX_USAGE_LOG_QUEUE) {
			state.usage_log_queue.pop_front();
			state.dropped_usage_log_events++;
		}
		state.usage_log_queue.push_back(std::move(job));
	}
	state.usage_log_cv.notify_one();
}

void StopUsageLogWorker(ProviderRuntimeState &state) {
	{
		std::lock_guard<std::mutex> lock(state.usage_log_mutex);
		state.usage_log_shutdown = true;
	}
	state.usage_log_cv.notify_all();
	if (state.usage_log_worker_started && state.usage_log_worker.joinable()) {
		state.usage_log_worker.join();
	}
}

ProviderRuntimeState::~ProviderRuntimeState() {
	StopUsageLogWorker(*this);
}

double BudgetLimit(ClientContext *context) {
	Value value;
	if (!context || !context->TryGetCurrentSetting("duckdb_ai_budget_usd", value) || value.IsNull()) {
		return -1;
	}
	return DoubleValue::Get(value);
}

//! A fresh reservation for each HTTP attempt. Cache readers never enter this path.
//! If transport or parsing fails, retain the estimate since billing is unknown.
class SpendReservation {
public:
	SpendReservation(const ProviderConfig &config, const CompletionOptions &options, int64_t estimated_tokens,
	                 bool embedding_p)
	    : runtime(RuntimeState(options)), embedding(embedding_p) {
		auto limit = BudgetLimit(options.client_context);
		if (limit < 0) {
			return;
		}
		auto decision = IsDecisionProtocol(config.protocol);
		auto output = embedding ? 0 : EstimatedOutputTokens(options, config.protocol);
		auto task = embedding ? "embedding" : decision ? "decision" : "completion";
		// Catalog-only pricing prevents a per-row price override from bypassing the budget.
		// Arbitrary native bodies may use different services or tools we cannot price.
		auto amount = options.function_name == "ai_provider_call"
		                  ? -1
		                  : EstimateCatalogCost(config.provider, config.model, task,
		                                        MaxValue<int64_t>(1, estimated_tokens - output), output, 0, 0);
		std::lock_guard<std::mutex> lock(runtime.spend_mutex);
		auto &ledger = runtime.spend;
		if (!std::isfinite(amount) || amount < 0) {
			ledger.rejected++;
			throw InvalidInputException("duckdb_ai_budget_usd requires a priced model and a typed or standard request");
		}
		if (limit == 0 || ledger.reported_usd + ledger.estimated_usd + ledger.reserved_usd + amount > limit) {
			ledger.rejected++;
			throw InvalidInputException("Request exceeds the remaining duckdb_ai_budget_usd");
		}
		reserved = amount;
		ledger.reserved_usd += reserved;
		ledger.in_flight++;
	}

	SpendReservation(const SpendReservation &) = delete;
	SpendReservation &operator=(const SpendReservation &) = delete;
	~SpendReservation() {
		// A query limit or cancellation before dispatch cannot incur a charge.
		Settle(sent ? -1 : 0);
	}

	void MarkSent() {
		sent = true;
	}

	void Complete(const ProviderConfig &config, const HttpResponse &response);

private:
	void Settle(double amount) {
		if (reserved < 0) {
			return;
		}
		std::lock_guard<std::mutex> lock(runtime.spend_mutex);
		auto &ledger = runtime.spend;
		ledger.in_flight--;
		ledger.reserved_usd = ledger.in_flight ? MaxValue<double>(0, ledger.reserved_usd - reserved) : 0;
		if (amount >= 0 && std::isfinite(amount)) {
			ledger.reported_usd += amount;
		} else {
			ledger.estimated_usd += reserved;
			ledger.unconfirmed++;
		}
		reserved = -1;
	}

	ProviderRuntimeState &runtime;
	bool embedding;
	bool sent = false;
	double reserved = -1;
};

HttpResponse ProviderHttpPost(const ProviderConfig &config, bool embedding, const std::string &url,
                              const std::string &payload, const std::vector<std::string> &headers,
                              const CompletionOptions &options, int64_t estimated_tokens, int64_t &retries_out) {
	auto limits = QueryRequestLimits::Get(options.client_context);
	auto retry_count = RetryCount(options);
	auto retry_backoff_ms = RetryBackoffMs(options);
	auto timeout_seconds = TimeoutSeconds(options);
	auto connect_timeout_seconds = ConnectTimeoutSeconds(options, timeout_seconds);
	int64_t total_elapsed_ms = 0;
	for (long attempt = 0; attempt <= retry_count; attempt++) {
		try {
			HttpResponse response;
			{
				SpendReservation spend(config, options, estimated_tokens, embedding);
				ProviderRequestGuard request_guard(options, estimated_tokens, limits.get());
				spend.MarkSent();
				{
					auto &runtime = RuntimeState(options);
					std::lock_guard<std::mutex> lock(runtime.usage_mutex);
					runtime.usage_totals.request_attempts++;
				}
				// Preserve the owner's attempted retries even when HttpPost throws instead of
				// returning a response. Cache waiters do not make these attempts.
				retries_out = attempt;
				response = HttpPost(url, payload, headers, timeout_seconds, false, 0, retry_backoff_ms,
				                    options.client_context, connect_timeout_seconds);
				spend.Complete(config, response);
				if (limits) {
					if (attempt < retry_count && IsRetryableHttpStatus(response.status)) {
						limits->Check();
					} else {
						limits->Finish(response.status);
					}
				}
			}
			total_elapsed_ms += response.elapsed_ms;
			response.elapsed_ms = total_elapsed_ms;
			response.retries = attempt;
			if (attempt < retry_count && IsRetryableHttpStatus(response.status)) {
				SleepBeforeRetry(RetryDelayMs(retry_backoff_ms, attempt, response.retry_after_ms),
				                 options.client_context);
				continue;
			}
			return response;
		} catch (InterruptException &) {
			throw;
		} catch (InvalidInputException &) {
			throw;
		} catch (std::exception &) {
			if (attempt >= retry_count) {
				if (limits) {
					limits->Finish(0);
				}
				throw;
			}
			if (limits) {
				limits->Check();
			}
			SleepBeforeRetry(RetryDelayMs(retry_backoff_ms, attempt, -1), options.client_context);
		}
	}
	throw InternalException("AI provider retry loop exited unexpectedly");
}

std::string RedactValue(std::string input, const std::string &secret) {
	if (secret.empty()) {
		return input;
	}
	size_t pos = 0;
	while ((pos = input.find(secret, pos)) != std::string::npos) {
		input.replace(pos, secret.size(), "[redacted]");
		pos += 10;
	}
	return input;
}

std::string RedactProviderSecrets(const ProviderConfig &config, const std::string &input) {
	return RedactValue(input, config.api_key);
}

//! A response body as it may appear in an error: without the provider key, and bounded.
std::string ErrorBodySnippet(const ProviderConfig &config, const std::string &body) {
	return TruncateErrorBody(RedactProviderSecrets(config, body));
}

std::string ProviderErrorDetail(const ProviderConfig &config, const HttpResponse &response) {
	auto body = RedactProviderSecrets(config, response.body);
	std::string parse_error;
	auto doc = ReadYyjsonDocument(body, parse_error);
	auto root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
	std::string message;
	std::string error_type;
	std::string error_code;
	FindYyjsonStringField(root, "message", message);
	if (message.empty()) {
		FindYyjsonStringField(root, "error", message);
	}
	if (message.empty()) {
		FindYyjsonStringField(root, "detail", message);
	}
	FindYyjsonStringField(root, "type", error_type);
	FindYyjsonStringField(root, "code", error_code);

	std::string detail = "AI provider \"" + config.provider + "\" (" + config.protocol + ", model \"" + config.model +
	                     "\") returned HTTP " + std::to_string(response.status);
	if (!error_type.empty() || !error_code.empty()) {
		detail += " [";
		bool wrote = false;
		if (!error_type.empty()) {
			detail += "type=" + error_type;
			wrote = true;
		}
		if (!error_code.empty()) {
			if (wrote) {
				detail += ", ";
			}
			detail += "code=" + error_code;
		}
		detail += ']';
	}
	if (!message.empty()) {
		detail += ": " + message;
	} else if (!body.empty()) {
		detail += ": " + TruncateErrorBody(body);
	}
	return detail;
}

void ThrowIfProviderHttpError(const ProviderConfig &config, const HttpResponse &response) {
	if (response.status >= 200 && response.status < 300) {
		return;
	}
	throw IOException("%s", ProviderErrorDetail(config, response));
}

std::string ProviderSpecificEnvPrefix(const std::string &provider) {
	auto upper = provider;
	std::transform(upper.begin(), upper.end(), upper.begin(),
	               [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
	return upper;
}

const std::vector<ProviderSpec> &ProviderCatalog() {
	static const std::vector<ProviderSpec> providers {
	    {"typesafe", "typesafe_jev", "jev-latest", "", "https://api.typesafe.ai/v1", "TYPESAFE_API_KEY", true},
	    {"systemone", "systemone", "", "", "", "SYSTEMONE_API_KEY", false},
	    {"ollama", "ollama_chat", "llama3.2", "nomic-embed-text", "http://localhost:11434", "OLLAMA_API_KEY", false},
	    {"openai", "openai_chat", "gpt-5.6-luna", "text-embedding-3-small", "https://api.openai.com/v1",
	     "OPENAI_API_KEY", true},
	    {"azure", "openai_chat", "gpt-5.6-luna", "text-embedding-3-small", "", "AZURE_OPENAI_API_KEY", true},
	    {"anthropic", "anthropic_messages", "claude-haiku-5-5", "", "https://api.anthropic.com/v1", "ANTHROPIC_API_KEY",
	     true},
	    {"bedrock", "openai_chat", "openai.gpt-oss-120b", "", "", "AWS_BEDROCK_API_KEY", true},
	    {"cerebras", "openai_chat", "gpt-oss-120b", "", "https://api.cerebras.ai/v1", "CEREBRAS_API_KEY", true},
	    {"cloudflare", "openai_chat", "@cf/zai-org/glm-4.7-flash", "@cf/baai/bge-base-en-v1.5", "",
	     "CLOUDFLARE_API_KEY", true},
	    {"cohere", "openai_chat", "command-a-plus-05-2026", "embed-v4.0", "https://api.cohere.ai/compatibility/v1",
	     "COHERE_API_KEY", true},
	    {"dashscope", "openai_chat", "qwen-plus", "text-embedding-v4",
	     "https://dashscope-intl.aliyuncs.com/compatible-mode/v1", "DASHSCOPE_API_KEY", true},
	    {"databricks", "openai_chat", "databricks-gpt-oss-120b", "", "", "DATABRICKS_TOKEN", true},
	    {"deepinfra", "openai_chat", "meta-llama/Meta-Llama-3.1-8B-Instruct-Turbo", "BAAI/bge-large-en-v1.5",
	     "https://api.deepinfra.com/v1/openai", "DEEPINFRA_API_KEY", true},
	    {"deepseek", "openai_chat", "deepseek-flash", "", "https://api.deepseek.com", "DEEPSEEK_API_KEY", true},
	    {"fireworks", "openai_chat", "accounts/fireworks/models/gpt-oss-120b", "nomic-ai/nomic-embed-text-v1.5",
	     "https://api.fireworks.ai/inference/v1", "FIREWORKS_API_KEY", true},
	    {"gemini", "openai_chat", "gemini-3.8-flash", "gemini-embedding-2",
	     "https://generativelanguage.googleapis.com/v1beta/openai", "GEMINI_API_KEY", true},
	    {"groq", "openai_chat", "openai/gpt-oss-20b", "", "https://api.groq.com/openai/v1", "GROQ_API_KEY", true},
	    {"huggingface", "openai_chat", "openai/gpt-oss-120b", "", "https://router.huggingface.co/v1", "HF_TOKEN", true},
	    {"hunyuan", "openai_chat", "hy3", "", "https://tokenhub.tencentmaas.com/v1", "HUNYUAN_API_KEY", true},
	    {"llamacpp", "openai_chat", "default", "default", "http://localhost:8080/v1", "LLAMACPP_API_KEY", false},
	    {"minimax", "openai_chat", "MiniMax-M2.7", "", "https://api.minimax.io/v1", "MINIMAX_API_KEY", true},
	    {"mimo", "openai_chat", "mimo-v2.6-flash", "", "https://api.xiaomimimo.com/v1", "MIMO_API_KEY", true},
	    {"mistral", "openai_chat", "mistral-small-latest", "mistral-embed", "https://api.mistral.ai/v1",
	     "MISTRAL_API_KEY", true},
	    {"moonshot", "openai_chat", "kimi-k3", "", "https://api.moonshot.ai/v1", "MOONSHOT_API_KEY", true},
	    {"nebius", "openai_chat", "Qwen/Qwen3-30B-A3B-Instruct-2507", "", "https://api.tokenfactory.nebius.com/v1",
	     "NEBIUS_API_KEY", true},
	    {"nvidia", "openai_chat", "nvidia/nemotron-3-super-120b-a12b", "", "https://integrate.api.nvidia.com/v1",
	     "NVIDIA_API_KEY", true},
	    {"openai_privacy_filter", "privacy_filter", "openai/privacy-filter", "", "http://localhost:8080",
	     "OPENAI_PRIVACY_FILTER_API_KEY", false},
	    {"openai_compatible", "openai_chat", "gpt-4o-mini", "text-embedding-3-small", "", "OPENAI_COMPATIBLE_API_KEY",
	     false},
	    {"openrouter", "openai_chat", "openai/gpt-4o-mini", "openai/text-embedding-3-small",
	     "https://openrouter.ai/api/v1", "OPENROUTER_API_KEY", true},
	    {"perplexity", "openai_chat", "sonar", "", "https://api.perplexity.ai", "PERPLEXITY_API_KEY", true},
	    {"poe", "openai_chat", "GPT-5.4", "", "https://api.poe.com/v1", "POE_API_KEY", true},
	    {"qianfan", "openai_chat", "ernie-5.1", "", "https://qianfan.baidubce.com/v2", "QIANFAN_API_KEY", true},
	    {"sambanova", "openai_chat", "Meta-Llama-3.3-70B-Instruct", "", "https://api.sambanova.ai/v1",
	     "SAMBANOVA_API_KEY", true},
	    {"siliconflow", "openai_chat", "Qwen/Qwen2.5-72B-Instruct", "", "https://api.siliconflow.com/v1",
	     "SILICONFLOW_API_KEY", true},
	    {"snowflake", "openai_chat", "claude-sonnet-4-5", "", "", "SNOWFLAKE_PAT", true},
	    {"stepfun", "openai_chat", "step-3.5-flash", "", "https://api.stepfun.com/v1", "STEPFUN_API_KEY", true},
	    {"together", "openai_chat", "meta-llama/Llama-3.3-70B-Instruct-Turbo",
	     "intfloat/multilingual-e5-large-instruct", "https://api.together.xyz/v1", "TOGETHER_API_KEY", true},
	    {"vercel", "openai_chat", "openai/gpt-4o-mini", "openai/text-embedding-3-small",
	     "https://ai-gateway.vercel.sh/v1", "AI_GATEWAY_API_KEY", true},
	    {"vertex", "openai_chat", "google/gemini-3.8-flash", "", "", "VERTEX_AI_ACCESS_TOKEN", true},
	    {"volcengine", "openai_chat", "doubao-seed-2-1-pro-260628", "", "https://ark.cn-beijing.volces.com/api/v3",
	     "VOLCENGINE_API_KEY", true},
	    {"xai", "openai_chat", "grok-4.6", "", "https://api.x.ai/v1", "XAI_API_KEY", true},
	    {"zai", "openai_chat", "glm-4.7-flash", "embedding-3", "https://api.z.ai/api/paas/v4", "ZAI_API_KEY", true},
	};
	return providers;
}

const ProviderSpec *FindProviderSpec(const std::string &provider) {
	for (auto &spec : ProviderCatalog()) {
		if (provider == spec.provider) {
			return &spec;
		}
	}
	return nullptr;
}

std::string SupportedProvidersList() {
	std::string result;
	for (idx_t i = 0; i < ProviderCatalog().size(); i++) {
		if (i > 0) {
			result += ", ";
		}
		result += ProviderCatalog()[i].provider;
	}
	result += ", jev, system_one, claude, gcp, google, zhipu, azure_openai, databricks_ai, local, llama.cpp, "
	          "hugging_face, x.ai, nvidia_nim, aws_bedrock, google_vertex, workers_ai, qwen, alibaba, "
	          "nebius_token_factory, sambanova_ai, silicon_flow, vercel_ai_gateway, kimi, baidu, ernie, "
	          "tencent_hunyuan, step, mini_max, doubao, ark";
	return result;
}

ProviderConfig ProviderDefaults(const std::string &provider_input) {
	auto provider =
	    NormalizeProviderNameInternal(provider_input.empty() ? GetEnv("DUCKDB_AI_PROVIDER") : provider_input);
	if (provider.empty()) {
		provider = "ollama";
	}

	auto spec = FindProviderSpec(provider);
	if (spec) {
		return {spec->provider,        spec->protocol, spec->default_model, "", spec->base_url, spec->api_key_env, "",
		        spec->requires_api_key};
	}

	throw InvalidInputException("Unsupported AI provider \"%s\". Supported providers: %s", provider_input,
	                            SupportedProvidersList());
}

std::string ResolveBaseUrl(const ProviderConfig &config) {
	auto provider_prefix = ProviderSpecificEnvPrefix(config.provider);
	auto provider_base_url = GetEnv(provider_prefix + "_BASE_URL");
	auto generic_base_url = GetEnv("DUCKDB_AI_BASE_URL");
	if (config.provider == "azure") {
		auto azure_base_url = GetEnv("AZURE_OPENAI_BASE_URL");
		auto azure_endpoint = GetEnv("AZURE_OPENAI_ENDPOINT");
		if (!azure_base_url.empty()) {
			return AzureOpenAIBaseUrl(azure_base_url);
		}
		if (!azure_endpoint.empty()) {
			return AzureOpenAIBaseUrl(azure_endpoint);
		}
	}
	if (config.provider == "bedrock") {
		auto aws_bedrock_base_url = GetEnv("AWS_BEDROCK_BASE_URL");
		if (!aws_bedrock_base_url.empty()) {
			return BedrockBaseUrl(aws_bedrock_base_url);
		}
	}
	if (config.provider == "cloudflare") {
		auto cloudflare_workers_ai_base_url = GetEnv("CLOUDFLARE_WORKERS_AI_BASE_URL");
		if (!cloudflare_workers_ai_base_url.empty()) {
			return CloudflareWorkersAiBaseUrl(cloudflare_workers_ai_base_url);
		}
		auto cloudflare_ai_base_url = GetEnv("CLOUDFLARE_AI_BASE_URL");
		if (!cloudflare_ai_base_url.empty()) {
			return CloudflareWorkersAiBaseUrl(cloudflare_ai_base_url);
		}
	}
	if (config.provider == "dashscope") {
		auto alibaba_model_studio_base_url = GetEnv("ALIBABA_MODEL_STUDIO_BASE_URL");
		if (!alibaba_model_studio_base_url.empty()) {
			return DashScopeBaseUrl(alibaba_model_studio_base_url);
		}
		auto qwen_base_url = GetEnv("QWEN_BASE_URL");
		if (!qwen_base_url.empty()) {
			return DashScopeBaseUrl(qwen_base_url);
		}
	}
	if (config.provider == "hunyuan") {
		auto tencent_tokenhub_base_url = GetEnv("TENCENT_TOKENHUB_BASE_URL");
		if (!tencent_tokenhub_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, tencent_tokenhub_base_url);
		}
		auto tokenhub_base_url = GetEnv("TOKENHUB_BASE_URL");
		if (!tokenhub_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, tokenhub_base_url);
		}
		auto tencent_hunyuan_base_url = GetEnv("TENCENT_HUNYUAN_BASE_URL");
		if (!tencent_hunyuan_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, tencent_hunyuan_base_url);
		}
	}
	if (config.provider == "moonshot") {
		auto kimi_base_url = GetEnv("KIMI_BASE_URL");
		if (!kimi_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, kimi_base_url);
		}
	}
	if (config.provider == "nebius") {
		auto token_factory_base_url = GetEnv("TOKEN_FACTORY_BASE_URL");
		if (!token_factory_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, token_factory_base_url);
		}
	}
	if (config.provider == "qianfan") {
		auto baidu_qianfan_base_url = GetEnv("BAIDU_QIANFAN_BASE_URL");
		if (!baidu_qianfan_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, baidu_qianfan_base_url);
		}
	}
	if (config.provider == "sambanova") {
		auto sambanova_url = GetEnv("SAMBANOVA_URL");
		if (!sambanova_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, sambanova_url);
		}
	}
	if (config.provider == "stepfun") {
		auto step_base_url = GetEnv("STEP_BASE_URL");
		if (!step_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, step_base_url);
		}
	}
	if (config.provider == "vercel") {
		auto ai_gateway_base_url = GetEnv("AI_GATEWAY_BASE_URL");
		if (!ai_gateway_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, ai_gateway_base_url);
		}
		auto vercel_ai_gateway_base_url = GetEnv("VERCEL_AI_GATEWAY_BASE_URL");
		if (!vercel_ai_gateway_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, vercel_ai_gateway_base_url);
		}
	}
	if (config.provider == "volcengine") {
		auto ark_base_url = GetEnv("ARK_BASE_URL");
		if (!ark_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, ark_base_url);
		}
		auto doubao_base_url = GetEnv("DOUBAO_BASE_URL");
		if (!doubao_base_url.empty()) {
			return NormalizeBaseUrlForProvider(config.provider, doubao_base_url);
		}
	}
	if (config.provider == "vertex") {
		auto vertex_ai_base_url = GetEnv("VERTEX_AI_BASE_URL");
		if (!vertex_ai_base_url.empty()) {
			return VertexBaseUrl(vertex_ai_base_url);
		}
		auto google_vertex_base_url = GetEnv("GOOGLE_VERTEX_BASE_URL");
		if (!google_vertex_base_url.empty()) {
			return VertexBaseUrl(google_vertex_base_url);
		}
	}
	if (!provider_base_url.empty()) {
		return NormalizeBaseUrlForProvider(config.provider, provider_base_url);
	}
	if (!generic_base_url.empty()) {
		return NormalizeBaseUrlForProvider(config.provider, generic_base_url);
	}
	if (config.provider == "bedrock") {
		auto aws_bedrock_region = GetEnv("AWS_BEDROCK_REGION");
		if (!aws_bedrock_region.empty()) {
			return BedrockBaseUrl(aws_bedrock_region);
		}
		auto aws_region = GetEnv("AWS_REGION");
		if (!aws_region.empty()) {
			return BedrockBaseUrl(aws_region);
		}
		auto aws_default_region = GetEnv("AWS_DEFAULT_REGION");
		if (!aws_default_region.empty()) {
			return BedrockBaseUrl(aws_default_region);
		}
	}
	if (config.provider == "cloudflare") {
		auto cloudflare_account_id = GetEnv("CLOUDFLARE_ACCOUNT_ID");
		if (cloudflare_account_id.empty()) {
			cloudflare_account_id = GetEnv("CF_ACCOUNT_ID");
		}
		if (!cloudflare_account_id.empty()) {
			return CloudflareWorkersAiBaseUrl(cloudflare_account_id);
		}
	}
	if (config.provider == "vertex") {
		auto project = GetEnv("GOOGLE_CLOUD_PROJECT");
		if (project.empty()) {
			project = GetEnv("VERTEX_AI_PROJECT");
		}
		auto location = GetEnv("GOOGLE_CLOUD_LOCATION");
		if (location.empty()) {
			location = GetEnv("VERTEX_AI_LOCATION");
		}
		if (!project.empty()) {
			return VertexProjectBaseUrl(project, location);
		}
	}
	if (config.provider == "anthropic") {
		auto claude_base_url = GetEnv("CLAUDE_BASE_URL");
		if (!claude_base_url.empty()) {
			return TrimTrailingSlash(claude_base_url);
		}
	}
	if (config.provider == "databricks") {
		auto databricks_host = GetEnv("DATABRICKS_HOST");
		if (!databricks_host.empty()) {
			return DatabricksBaseUrl(databricks_host);
		}
	}
	if (config.provider == "snowflake") {
		auto snowflake_account_url = GetEnv("SNOWFLAKE_ACCOUNT_URL");
		if (!snowflake_account_url.empty()) {
			return SnowflakeCortexBaseUrl(snowflake_account_url);
		}
		auto snowflake_host = GetEnv("SNOWFLAKE_HOST");
		if (!snowflake_host.empty()) {
			return SnowflakeCortexBaseUrl(snowflake_host);
		}
		auto snowflake_account = GetEnv("SNOWFLAKE_ACCOUNT");
		if (!snowflake_account.empty()) {
			return SnowflakeAccountBaseUrl(snowflake_account);
		}
	}
	if (config.provider == "ollama") {
		auto ollama_host = GetEnv("OLLAMA_HOST");
		if (!ollama_host.empty()) {
			return TrimTrailingSlash(ollama_host);
		}
	}
	return TrimTrailingSlash(config.base_url);
}

std::string ResolveApiKey(const ProviderConfig &config) {
	auto provider_prefix = ProviderSpecificEnvPrefix(config.provider);
	auto provider_key = GetEnv(provider_prefix + "_API_KEY");
	auto generic_key = GetEnv("DUCKDB_AI_API_KEY");
	if (config.provider == "azure") {
		auto azure_key = GetEnv("AZURE_OPENAI_API_KEY");
		if (!azure_key.empty()) {
			return azure_key;
		}
	}
	if (config.provider == "bedrock") {
		auto aws_bedrock_key = GetEnv("AWS_BEDROCK_API_KEY");
		if (!aws_bedrock_key.empty()) {
			return aws_bedrock_key;
		}
		auto bedrock_bearer = GetEnv("AWS_BEARER_TOKEN_BEDROCK");
		if (!bedrock_bearer.empty()) {
			return bedrock_bearer;
		}
	}
	if (config.provider == "cloudflare") {
		auto cloudflare_api_key = GetEnv("CLOUDFLARE_API_KEY");
		if (!cloudflare_api_key.empty()) {
			return cloudflare_api_key;
		}
		auto cloudflare_api_token = GetEnv("CLOUDFLARE_API_TOKEN");
		if (!cloudflare_api_token.empty()) {
			return cloudflare_api_token;
		}
		auto cloudflare_auth_token = GetEnv("CLOUDFLARE_AUTH_TOKEN");
		if (!cloudflare_auth_token.empty()) {
			return cloudflare_auth_token;
		}
	}
	if (config.provider == "dashscope") {
		auto dashscope_api_key = GetEnv("DASHSCOPE_API_KEY");
		if (!dashscope_api_key.empty()) {
			return dashscope_api_key;
		}
		auto alibaba_api_key = GetEnv("ALIBABA_API_KEY");
		if (!alibaba_api_key.empty()) {
			return alibaba_api_key;
		}
		auto qwen_api_key = GetEnv("QWEN_API_KEY");
		if (!qwen_api_key.empty()) {
			return qwen_api_key;
		}
	}
	if (config.provider == "hunyuan") {
		auto tencent_tokenhub_api_key = GetEnv("TENCENT_TOKENHUB_API_KEY");
		if (!tencent_tokenhub_api_key.empty()) {
			return tencent_tokenhub_api_key;
		}
		auto tokenhub_api_key = GetEnv("TOKENHUB_API_KEY");
		if (!tokenhub_api_key.empty()) {
			return tokenhub_api_key;
		}
		auto tencent_hunyuan_api_key = GetEnv("TENCENT_HUNYUAN_API_KEY");
		if (!tencent_hunyuan_api_key.empty()) {
			return tencent_hunyuan_api_key;
		}
		auto tencentcloud_hunyuan_api_key = GetEnv("TENCENTCLOUD_HUNYUAN_API_KEY");
		if (!tencentcloud_hunyuan_api_key.empty()) {
			return tencentcloud_hunyuan_api_key;
		}
	}
	if (config.provider == "moonshot") {
		auto kimi_api_key = GetEnv("KIMI_API_KEY");
		if (!kimi_api_key.empty()) {
			return kimi_api_key;
		}
	}
	if (config.provider == "minimax") {
		auto mini_max_api_key = GetEnv("MINI_MAX_API_KEY");
		if (!mini_max_api_key.empty()) {
			return mini_max_api_key;
		}
	}
	if (config.provider == "nebius") {
		auto nebius_api_key = GetEnv("NEBIUS_API_KEY");
		if (!nebius_api_key.empty()) {
			return nebius_api_key;
		}
		auto token_factory_api_key = GetEnv("TOKEN_FACTORY_API_KEY");
		if (!token_factory_api_key.empty()) {
			return token_factory_api_key;
		}
	}
	if (config.provider == "qianfan") {
		auto baidu_qianfan_api_key = GetEnv("BAIDU_QIANFAN_API_KEY");
		if (!baidu_qianfan_api_key.empty()) {
			return baidu_qianfan_api_key;
		}
		auto baidu_api_key = GetEnv("BAIDU_API_KEY");
		if (!baidu_api_key.empty()) {
			return baidu_api_key;
		}
	}
	if (config.provider == "stepfun") {
		auto step_api_key = GetEnv("STEP_API_KEY");
		if (!step_api_key.empty()) {
			return step_api_key;
		}
	}
	if (config.provider == "vercel") {
		auto ai_gateway_api_key = GetEnv("AI_GATEWAY_API_KEY");
		if (!ai_gateway_api_key.empty()) {
			return ai_gateway_api_key;
		}
		auto vercel_ai_gateway_api_key = GetEnv("VERCEL_AI_GATEWAY_API_KEY");
		if (!vercel_ai_gateway_api_key.empty()) {
			return vercel_ai_gateway_api_key;
		}
		auto vercel_oidc_token = GetEnv("VERCEL_OIDC_TOKEN");
		if (!vercel_oidc_token.empty()) {
			return vercel_oidc_token;
		}
	}
	if (config.provider == "volcengine") {
		auto ark_api_key = GetEnv("ARK_API_KEY");
		if (!ark_api_key.empty()) {
			return ark_api_key;
		}
		auto doubao_api_key = GetEnv("DOUBAO_API_KEY");
		if (!doubao_api_key.empty()) {
			return doubao_api_key;
		}
	}
	if (config.provider == "vertex") {
		auto vertex_access_token = GetEnv("VERTEX_AI_ACCESS_TOKEN");
		if (!vertex_access_token.empty()) {
			return vertex_access_token;
		}
		auto google_access_token = GetEnv("GOOGLE_CLOUD_ACCESS_TOKEN");
		if (!google_access_token.empty()) {
			return google_access_token;
		}
		auto google_oauth_token = GetEnv("GOOGLE_OAUTH_ACCESS_TOKEN");
		if (!google_oauth_token.empty()) {
			return google_oauth_token;
		}
		auto vertex_api_key = GetEnv("VERTEX_AI_API_KEY");
		if (!vertex_api_key.empty()) {
			return vertex_api_key;
		}
	}
	if (config.provider == "huggingface") {
		auto hub_token = GetEnv("HUGGING_FACE_HUB_TOKEN");
		if (!hub_token.empty()) {
			return hub_token;
		}
	}
	if (!provider_key.empty()) {
		return provider_key;
	}
	if (!generic_key.empty()) {
		return generic_key;
	}
	if (config.provider == "anthropic") {
		auto claude_key = GetEnv("CLAUDE_API_KEY");
		if (!claude_key.empty()) {
			return claude_key;
		}
	}
	if (config.provider == "databricks") {
		auto databricks_token = GetEnv("DATABRICKS_TOKEN");
		if (!databricks_token.empty()) {
			return databricks_token;
		}
	}
	if (config.provider == "snowflake") {
		auto snowflake_pat = GetEnv("SNOWFLAKE_PAT");
		if (!snowflake_pat.empty()) {
			return snowflake_pat;
		}
		auto snowflake_token = GetEnv("SNOWFLAKE_TOKEN");
		if (!snowflake_token.empty()) {
			return snowflake_token;
		}
	}
	return GetEnv(config.api_key_env);
}

std::string ResolveModel(const ProviderConfig &config, const std::string &model_input) {
	if (!model_input.empty()) {
		return model_input;
	}
	auto provider_prefix = ProviderSpecificEnvPrefix(config.provider);
	auto provider_model = GetEnv(provider_prefix + "_MODEL");
	auto generic_model = GetEnv("DUCKDB_AI_MODEL");
	if (config.provider == "azure") {
		auto azure_model = GetEnv("AZURE_OPENAI_MODEL");
		auto azure_deployment = GetEnv("AZURE_OPENAI_DEPLOYMENT");
		if (!azure_model.empty()) {
			return azure_model;
		}
		if (!azure_deployment.empty()) {
			return azure_deployment;
		}
	}
	if (config.provider == "bedrock") {
		auto aws_bedrock_model = GetEnv("AWS_BEDROCK_MODEL");
		if (!aws_bedrock_model.empty()) {
			return aws_bedrock_model;
		}
		auto bedrock_model = GetEnv("BEDROCK_MODEL");
		if (!bedrock_model.empty()) {
			return bedrock_model;
		}
	}
	if (config.provider == "cloudflare") {
		auto cloudflare_workers_ai_model = GetEnv("CLOUDFLARE_WORKERS_AI_MODEL");
		if (!cloudflare_workers_ai_model.empty()) {
			return cloudflare_workers_ai_model;
		}
	}
	if (config.provider == "dashscope") {
		auto qwen_model = GetEnv("QWEN_MODEL");
		if (!qwen_model.empty()) {
			return qwen_model;
		}
	}
	if (config.provider == "hunyuan") {
		auto tokenhub_model = GetEnv("TOKENHUB_MODEL");
		if (!tokenhub_model.empty()) {
			return tokenhub_model;
		}
		auto tencent_hunyuan_model = GetEnv("TENCENT_HUNYUAN_MODEL");
		if (!tencent_hunyuan_model.empty()) {
			return tencent_hunyuan_model;
		}
	}
	if (config.provider == "moonshot") {
		auto kimi_model = GetEnv("KIMI_MODEL");
		if (!kimi_model.empty()) {
			return kimi_model;
		}
	}
	if (config.provider == "minimax") {
		auto mini_max_model = GetEnv("MINI_MAX_MODEL");
		if (!mini_max_model.empty()) {
			return mini_max_model;
		}
	}
	if (config.provider == "nebius") {
		auto token_factory_model = GetEnv("TOKEN_FACTORY_MODEL");
		if (!token_factory_model.empty()) {
			return token_factory_model;
		}
	}
	if (config.provider == "qianfan") {
		auto baidu_qianfan_model = GetEnv("BAIDU_QIANFAN_MODEL");
		if (!baidu_qianfan_model.empty()) {
			return baidu_qianfan_model;
		}
		auto baidu_model = GetEnv("BAIDU_MODEL");
		if (!baidu_model.empty()) {
			return baidu_model;
		}
	}
	if (config.provider == "stepfun") {
		auto step_model = GetEnv("STEP_MODEL");
		if (!step_model.empty()) {
			return step_model;
		}
	}
	if (config.provider == "vercel") {
		auto ai_gateway_model = GetEnv("AI_GATEWAY_MODEL");
		if (!ai_gateway_model.empty()) {
			return ai_gateway_model;
		}
		auto vercel_ai_gateway_model = GetEnv("VERCEL_AI_GATEWAY_MODEL");
		if (!vercel_ai_gateway_model.empty()) {
			return vercel_ai_gateway_model;
		}
	}
	if (config.provider == "volcengine") {
		auto ark_model = GetEnv("ARK_MODEL");
		if (!ark_model.empty()) {
			return ark_model;
		}
		auto doubao_model = GetEnv("DOUBAO_MODEL");
		if (!doubao_model.empty()) {
			return doubao_model;
		}
	}
	if (config.provider == "vertex") {
		auto vertex_ai_model = GetEnv("VERTEX_AI_MODEL");
		if (!vertex_ai_model.empty()) {
			return vertex_ai_model;
		}
		auto google_vertex_model = GetEnv("GOOGLE_VERTEX_MODEL");
		if (!google_vertex_model.empty()) {
			return google_vertex_model;
		}
	}
	if (config.provider == "huggingface") {
		auto hf_model = GetEnv("HF_MODEL");
		if (!hf_model.empty()) {
			return hf_model;
		}
	}
	if (!provider_model.empty()) {
		return provider_model;
	}
	if (!generic_model.empty()) {
		return generic_model;
	}
	if (config.provider == "anthropic") {
		auto claude_model = GetEnv("CLAUDE_MODEL");
		if (!claude_model.empty()) {
			return claude_model;
		}
	}
	return config.default_model;
}

void ValidateResolvedProviderConfig(const ProviderConfig &config, bool require_api_key) {
	if (require_api_key && config.requires_api_key && config.api_key.empty()) {
		throw InvalidInputException("AI provider \"%s\" requires an API key. Set %s or DUCKDB_AI_API_KEY.",
		                            config.provider, config.api_key_env);
	}
	if (!require_api_key) {
		return;
	}
	if (config.provider == "cloudflare" && config.base_url.empty()) {
		throw InvalidInputException("AI provider \"cloudflare\" requires a base URL. Set duckdb_ai_base_url, "
		                            "CLOUDFLARE_BASE_URL, CLOUDFLARE_WORKERS_AI_BASE_URL, or "
		                            "CLOUDFLARE_ACCOUNT_ID.");
	}
	if (config.provider == "systemone" && config.base_url.empty()) {
		throw InvalidInputException("AI provider \"systemone\" requires a base URL. Pass base_url := ..., set "
		                            "SYSTEMONE_BASE_URL, or add BASE_URL to the duckdb_ai secret.");
	}
	if (config.provider == "databricks" && config.base_url.empty()) {
		throw InvalidInputException(
		    "AI provider \"databricks\" requires a base URL. Set duckdb_ai_base_url, DATABRICKS_BASE_URL, or "
		    "DATABRICKS_HOST.");
	}
	if (config.provider == "snowflake" && config.base_url.empty()) {
		throw InvalidInputException("AI provider \"snowflake\" requires a base URL. Set duckdb_ai_base_url, "
		                            "SNOWFLAKE_BASE_URL, SNOWFLAKE_ACCOUNT_URL, SNOWFLAKE_HOST, or "
		                            "SNOWFLAKE_ACCOUNT.");
	}
	if (config.provider == "bedrock" && config.base_url.empty()) {
		throw InvalidInputException("AI provider \"bedrock\" requires a base URL. Set duckdb_ai_base_url, "
		                            "BEDROCK_BASE_URL, AWS_BEDROCK_BASE_URL, AWS_BEDROCK_REGION, AWS_REGION, or "
		                            "AWS_DEFAULT_REGION.");
	}
	if (config.provider == "vertex" && config.base_url.empty()) {
		throw InvalidInputException("AI provider \"vertex\" requires a base URL. Set duckdb_ai_base_url, "
		                            "VERTEX_BASE_URL, VERTEX_AI_BASE_URL, GOOGLE_VERTEX_BASE_URL, or "
		                            "GOOGLE_CLOUD_PROJECT.");
	}
}

std::string DefaultDecisionModel(const std::string &provider) {
	if (provider == "gemini") {
		return "gemini-decision-1";
	}
	if (provider == "openai") {
		return "gpt-6-luna";
	}
	if (provider == "typesafe") {
		return ProviderDefaults(provider).default_model;
	}
	if (provider == "ollama") {
		return "nimble";
	}
	if (provider == "perplexity") {
		return "pplx-decider-v1.1-27b";
	}
	return provider == "cloudflare" ? "clef" : "";
}

std::string DecisionModel(const ProviderConfig &config, const CompletionOptions &options) {
	if (!options.model.empty()) {
		return options.model;
	}
	// Chat model defaults (for example OLLAMA_MODEL) name text models, so decision models use their own variable.
	auto model = GetEnv(ProviderSpecificEnvPrefix(config.provider) + "_DECISION_MODEL");
	return model.empty() ? DefaultDecisionModel(config.provider) : model;
}

std::string CloudflareDecisionEndpoint(const std::string &base_url, const std::string &route) {
	if (base_url.empty() || base_url.find("/ai/run/") != std::string::npos ||
	    base_url.find("/@cf/") != std::string::npos) {
		return base_url;
	}
	if (EndsWith(base_url, "/ai/v1")) {
		return base_url.substr(0, base_url.size() - 2) + "run/" + route;
	}
	if (EndsWith(base_url, "/workers-ai/v1")) {
		return base_url.substr(0, base_url.size() - 2) + route;
	}
	if (EndsWith(base_url, "/workers-ai")) {
		return base_url + "/" + route;
	}
	return base_url + "/ai/run/" + route;
}

//! Decision models share one request shape (model, state, typed questions) but differ in endpoint, response
//! envelope and default model. Chat providers that also host a decision model switch protocol only for
//! ai_decide/ai_jev, so their completion and embedding behavior is unchanged.
void ApplyDecisionProtocol(ProviderConfig &config, const CompletionOptions &options) {
	if (config.provider == "typesafe") {
		// DUCKDB_AI_MODEL usually names a chat model, so only TypeSafe variables override the default.
		if (options.model.empty()) {
			auto model = GetEnv("TYPESAFE_DECISION_MODEL");
			model = model.empty() ? GetEnv("TYPESAFE_MODEL") : model;
			config.model = model.empty() ? config.default_model : model;
		}
		return;
	}
	if (config.provider == "systemone") {
		// A generic endpoint has no default model, and DUCKDB_AI_MODEL usually names a chat model.
		config.model = options.model.empty() ? GetEnv("SYSTEMONE_MODEL") : options.model;
		if (config.model.empty()) {
			throw InvalidInputException("AI provider \"systemone\" requires a model. Pass model := ..., set "
			                            "SYSTEMONE_MODEL, or add MODEL to the duckdb_ai secret.");
		}
		return;
	}
	if (config.provider == "ollama") {
		config.protocol = "systemone";
		config.model = DecisionModel(config, options);
		return;
	}
	if (config.provider == "perplexity") {
		config.protocol = "perplexity_decisions";
		config.model = DecisionModel(config, options);
		return;
	}
	if (config.provider == "cloudflare") {
		static const std::string prefix = "@cf/cloudflare/";
		auto model = DecisionModel(config, options);
		// The model becomes a path segment of the request URL, so it must not carry a query, a fragment, an
		// escape or a parent-directory step that would send the account token to another route.
		if (model.find_first_of("?#%\\ \t\r\n") != std::string::npos || model.find("..") != std::string::npos) {
			throw InvalidInputException("Cloudflare decision model \"%s\" is not a valid model name", model);
		}
		config.protocol = "cloudflare_decision";
		config.model = StartsWith(model, prefix) ? model.substr(prefix.size()) : model;
		if (config.model == "clairic" || config.model == "clairic-flash") {
			throw InvalidInputException(
			    "Clairic uses fields. Use ai_provider_call with api := 'decisions' and a full base_url");
		}
		config.base_url =
		    CloudflareDecisionEndpoint(config.base_url, StartsWith(model, "@cf/") ? model : prefix + model);
		return;
	}
	if (config.provider == "openai" || config.provider == "gemini") {
		config.protocol = config.provider + "_decisions";
		config.model = DecisionModel(config, options);
		auto supported = DefaultDecisionModel(config.provider);
		if (config.model != supported) {
			throw InvalidInputException("%s decisions require model %s",
			                            config.provider == "openai" ? "OpenAI" : "Gemini", supported);
		}
		return;
	}
	throw InvalidInputException("AI provider \"%s\" has no supported decision model API; ai_decide supports "
	                            "openai, gemini, typesafe, cloudflare, perplexity, ollama, and systemone",
	                            config.provider);
}

ProviderConfig ResolveProviderConfig(const CompletionOptions &options, bool require_api_key) {
	auto config = ProviderDefaults(options.provider);
	config.base_url = options.base_url.empty() ? ResolveBaseUrl(config)
	                                           : NormalizeBaseUrlForProvider(config.provider, options.base_url);
	config.api_key = options.api_key.empty() ? ResolveApiKey(config) : options.api_key;
	config.model = ResolveModel(config, options.model);
	if (!options.api.empty() && options.api != "chat") {
		if (options.function_name != "ai_provider_call") {
			throw InvalidInputException("api is only supported by ai_provider_call");
		}
		if (options.api == "decisions") {
			if (config.provider == "openai" || config.provider == "gemini") {
				config.protocol = config.provider + "_decisions";
			} else if (config.provider == "cloudflare") {
				config.protocol = "cloudflare_decision";
			} else if (config.provider == "perplexity") {
				config.protocol = "perplexity_decisions";
			} else {
				throw InvalidInputException("api decisions requires openai, gemini, cloudflare or perplexity");
			}
		} else if (options.api == "messages") {
			config.protocol = "anthropic_messages";
		} else if (options.api == "responses" || options.api == "embeddings" || options.api == "rerank" ||
		           options.api == "fim") {
			config.protocol = options.api;
		} else {
			throw InvalidInputException("api must be chat, messages, responses, embeddings, rerank, fim, or decisions");
		}
		// Non-chat services can use different regions, workspace paths, and credentials.
		// Require the exact public endpoint rather than guessing from a chat base URL.
		if (options.base_url.empty()) {
			throw InvalidInputException(
			    "ai_provider_call with a non-chat api requires an explicit full base_url endpoint");
		}
		config.base_url = TrimTrailingSlash(options.base_url);
	}
	if (IsDecisionFunction(options.function_name)) {
		ApplyDecisionProtocol(config, options);
	}
	ValidateResolvedProviderConfig(config, require_api_key);
	return config;
}

std::string RequestEndpoint(const ProviderConfig &config) {
	if (config.protocol == "cloudflare_decision") {
		return config.base_url;
	}
	if (config.protocol == "gemini_decisions") {
		// Gemini chat uses the OpenAI compatibility path. Decisions is a sibling API.
		auto base = config.base_url;
		if (EndsWith(base, "/decisions")) {
			return base;
		}
		if (EndsWith(base, "/v1beta/openai")) {
			base.resize(base.size() - std::strlen("/openai"));
		}
		return base + (EndsWith(base, "/v1beta") ? "/decisions" : "/v1beta/decisions");
	}
	if (config.protocol == "perplexity_decisions" || config.protocol == "openai_decisions") {
		if (EndsWith(config.base_url, "/decisions")) {
			return config.base_url;
		}
		if (EndsWith(config.base_url, "/v1")) {
			return config.base_url + "/decisions";
		}
		return config.base_url + "/v1/decisions";
	}
	if (config.protocol == "typesafe_jev" || config.protocol == "systemone") {
		if (EndsWith(config.base_url, "/systemone")) {
			return config.base_url;
		}
		if (EndsWith(config.base_url, "/v1")) {
			return config.base_url + "/systemone";
		}
		return config.base_url + "/v1/systemone";
	}
	if (config.protocol == "privacy_filter") {
		if (EndsWith(config.base_url, "/redact")) {
			return config.base_url;
		}
		return config.base_url + "/redact";
	}
	if (config.protocol == "ollama_chat") {
		return config.base_url + "/api/chat";
	}
	if (config.protocol == "anthropic_messages") {
		return config.base_url + "/messages";
	}
	if (EndsWith(config.base_url, "/chat/completions")) {
		return config.base_url;
	}
	return config.base_url + "/chat/completions";
}

std::string ChatMessagesJson(const std::string &prompt, const std::string &system_prompt,
                             bool explicit_system_cache_breakpoint = false) {
	auto escaped_prompt = JsonEscape(prompt);
	std::string messages = "[";
	if (!system_prompt.empty()) {
		messages += "{\"role\":\"system\",\"content\":";
		if (explicit_system_cache_breakpoint) {
			messages += "[{\"type\":\"text\",\"text\":\"" + JsonEscape(system_prompt) +
			            "\",\"prompt_cache_breakpoint\":{\"mode\":\"explicit\"}}]";
		} else {
			messages += "\"" + JsonEscape(system_prompt) + "\"";
		}
		messages += "},";
	}
	messages += "{\"role\":\"user\",\"content\":\"" + escaped_prompt + "\"}]";
	return messages;
}

bool ValidateJsonDocumentInternal(const std::string &input, std::string &error) {
	JsonValue value;
	return ParseJsonValueDocument(input, value, error);
}

size_t FirstNonWhitespace(const std::string &input) {
	size_t pos = 0;
	while (pos < input.size() && std::isspace(static_cast<unsigned char>(input[pos]))) {
		pos++;
	}
	return pos;
}

std::string NormalizeResponseFormat(const CompletionOptions &options) {
	auto format = LowerAscii(options.response_format);
	if (format.empty()) {
		return "";
	}
	if (format == "text" || format == "json_object" || format == "json_schema") {
		return format;
	}
	throw InvalidInputException("AI option \"response_format\" must be one of: text, json_object, json_schema");
}

void ValidateResponseSchema(const CompletionOptions &options) {
	if (options.response_schema.empty()) {
		return;
	}
	std::string error;
	if (!ValidateJsonDocumentInternal(options.response_schema, error)) {
		throw InvalidInputException("AI option \"response_schema\" must be valid JSON: %s", error);
	}
	auto first = FirstNonWhitespace(options.response_schema);
	if (first == options.response_schema.size() || options.response_schema[first] != '{') {
		throw InvalidInputException("AI option \"response_schema\" must be a JSON object");
	}
}

// Called only after a supplied response schema has been handled by the provider.
bool JsonObjectFormatWithoutSchema(const CompletionOptions &options) {
	auto format = NormalizeResponseFormat(options);
	if (format == "json_schema") {
		throw InvalidInputException(
		    "AI option \"response_schema\" must be provided when response_format is json_schema");
	}
	return format == "json_object";
}

std::string OpenAIResponseFormatJson(const CompletionOptions &options) {
	ValidateResponseSchema(options);
	if (!options.response_schema.empty()) {
		return "\"response_format\":{\"type\":\"json_schema\",\"json_schema\":{\"name\":\"duckdb_ai_response\","
		       "\"schema\":" +
		       options.response_schema + ",\"strict\":true}}";
	}
	if (!JsonObjectFormatWithoutSchema(options)) {
		return "";
	}
	return "\"response_format\":{\"type\":\"json_object\"}";
}

std::string CohereResponseFormatJson(const CompletionOptions &options) {
	ValidateResponseSchema(options);
	if (!options.response_schema.empty()) {
		return "\"response_format\":{\"type\":\"json_object\",\"schema\":" + options.response_schema + "}";
	}
	if (!JsonObjectFormatWithoutSchema(options)) {
		return "";
	}
	return "\"response_format\":{\"type\":\"json_object\"}";
}

std::string LlamaCppResponseFormatJson(const CompletionOptions &options) {
	ValidateResponseSchema(options);
	if (!options.response_schema.empty()) {
		return "\"response_format\":{\"type\":\"json_schema\",\"schema\":" + options.response_schema + "}";
	}
	if (!JsonObjectFormatWithoutSchema(options)) {
		return "";
	}
	return "\"response_format\":{\"type\":\"json_object\"}";
}

bool GeminiOmitsSamplingParameters(const ProviderConfig &config) {
	std::string model;
	if (config.provider == "gemini") {
		model = config.model;
	} else if (config.provider == "vertex" && StartsWith(config.model, "google/")) {
		model = config.model.substr(7);
	} else {
		return false;
	}
	return StartsWith(model, "gemini-4-") || model == "gemini-3.8-flash" || model == "gemini-3.7-flash" ||
	       model == "gemini-3.6-flash" || model == "gemini-3.5-flash-lite";
}

bool OpenAIUsesFivePercentCache(const std::string &model) {
	return model == "gpt-6.3-astra" || model == "gpt-6.2-astra" || model == "gpt-6.2-sol" || model == "gpt-6.1-terra" ||
	       model == "gpt-6.1-sol";
}

bool OpenAIExplicitCacheModel(const std::string &model) {
	return model == "gpt-5.6" || StartsWith(model, "gpt-5.6-") || StartsWith(model, "gpt-6-") ||
	       StartsWith(model, "gpt-6.1-") || OpenAIUsesFivePercentCache(model);
}

bool OpenAIOmitsSamplingParameters(const ProviderConfig &config, const CompletionOptions &options) {
	if (config.provider != "openai" || (config.model != "gpt-6-astra" && !OpenAIUsesFivePercentCache(config.model) &&
	                                    config.model != "gpt-6-sol" && config.model != "gpt-6-luna")) {
		return false;
	}
	if (config.model == "gpt-6-sol" || config.model == "gpt-6-luna" || config.model == "gpt-6.1-terra") {
		std::string error;
		auto doc = ReadYyjsonDocument(options.request_options, error);
		auto root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
		std::string effort;
		if (YyjsonDirectString(root, "reasoning_effort", effort) && effort == "none") {
			return false;
		}
	}
	return true;
}

bool AnthropicOmitsSamplingParameters(const ProviderConfig &config) {
	return config.protocol == "anthropic_messages" &&
	       (config.model == "claude-fable-5-1" || config.model == "claude-fable-5-2" ||
	        config.model == "claude-mythos-5-2" || config.model == "claude-opus-5-5" ||
	        config.model == "claude-sonnet-5-5" || config.model == "claude-haiku-5-5" ||
	        config.model == "claude-sonnet-5");
}

bool DatabricksOmitsSamplingParameters(const ProviderConfig &config) {
	if (config.provider != "databricks") {
		return false;
	}
	auto model = LowerAscii(config.model);
	return EndsWith(model, "claude-sonnet-5") || EndsWith(model, "claude-opus-5") ||
	       EndsWith(model, "claude-sonnet-5-5") || EndsWith(model, "claude-opus-5-5") ||
	       EndsWith(model, "claude-haiku-5-5") || EndsWith(model, "claude-fable-5-1") ||
	       EndsWith(model, "claude-fable-5-2") || EndsWith(model, "claude-mythos-5-2");
}

bool ProviderOmitsSamplingParameters(const ProviderConfig &config, const CompletionOptions &options) {
	return GeminiOmitsSamplingParameters(config) || DatabricksOmitsSamplingParameters(config) ||
	       OpenAIOmitsSamplingParameters(config, options) || AnthropicOmitsSamplingParameters(config);
}

void ValidateProviderResponseFormat(const ProviderConfig &config, const CompletionOptions &options) {
	if (config.provider != "poe") {
		return;
	}
	ValidateResponseSchema(options);
	auto format = NormalizeResponseFormat(options);
	if (!options.response_schema.empty() || (!format.empty() && format != "text")) {
		throw InvalidInputException(
		    "AI provider \"poe\" does not support response_format or response_schema in Chat Completions");
	}
}

bool OpenAIUsesExplicitPromptCache(const ProviderConfig &config, const CompletionOptions &options) {
	auto model = LowerAscii(config.model);
	return config.provider == "openai" && PromptCacheEnabled(options) && !options.system_prompt.empty() &&
	       OpenAIExplicitCacheModel(model);
}

std::string OllamaFormatJson(const CompletionOptions &options) {
	ValidateResponseSchema(options);
	if (!options.response_schema.empty()) {
		return "\"format\":" + options.response_schema;
	}
	if (!JsonObjectFormatWithoutSchema(options)) {
		return "";
	}
	return "\"format\":\"json\"";
}

std::string BasicRequestPayload(const ProviderConfig &config, const std::string &prompt,
                                const CompletionOptions &options) {
	auto escaped_model = JsonEscape(config.model);
	if (config.protocol == "privacy_filter") {
		return "{\"text\":\"" + JsonEscape(prompt) + "\",\"model\":\"" + escaped_model + "\"}";
	}
	if (config.protocol == "anthropic_messages") {
		ValidateResponseSchema(options);
		auto format = NormalizeResponseFormat(options);
		if (format == "json_schema" && options.response_schema.empty()) {
			throw InvalidInputException(
			    "AI option \"response_schema\" must be provided when response_format is json_schema");
		}
		auto max_tokens = options.has_max_tokens ? options.max_tokens : 4096;
		auto payload = "{\"model\":\"" + escaped_model + "\",\"max_tokens\":" + std::to_string(max_tokens);
		if (!options.system_prompt.empty()) {
			if (PromptCacheEnabled(options)) {
				payload += ",\"system\":[{\"type\":\"text\",\"text\":\"" + JsonEscape(options.system_prompt) +
				           "\",\"cache_control\":{\"type\":\"ephemeral\"}}]";
			} else {
				payload += ",\"system\":\"" + JsonEscape(options.system_prompt) + "\"";
			}
		}
		if (options.has_temperature && !ProviderOmitsSamplingParameters(config, options)) {
			payload += ",\"temperature\":" + JsonDouble(options.temperature);
		}
		if (!options.response_schema.empty()) {
			payload +=
			    ",\"output_config\":{\"format\":{\"type\":\"json_schema\",\"schema\":" + options.response_schema + "}}";
		}
		payload += ",\"messages\":[{\"role\":\"user\",\"content\":\"" + JsonEscape(prompt) + "\"}]}";
		return payload;
	}
	if (config.protocol == "ollama_chat") {
		auto payload = "{\"model\":\"" + escaped_model +
		               "\",\"messages\":" + ChatMessagesJson(prompt, options.system_prompt) + ",\"stream\":false";
		auto format = OllamaFormatJson(options);
		if (!format.empty()) {
			payload += "," + format;
		}
		if (options.has_temperature || options.has_max_tokens) {
			payload += ",\"options\":{";
			bool wrote_option = false;
			if (options.has_temperature) {
				payload += "\"temperature\":" + JsonDouble(options.temperature);
				wrote_option = true;
			}
			if (options.has_max_tokens) {
				if (wrote_option) {
					payload += ',';
				}
				payload += "\"num_predict\":" + std::to_string(options.max_tokens);
			}
			payload += '}';
		}
		payload += '}';
		return payload;
	}
	auto explicit_openai_prompt_cache = OpenAIUsesExplicitPromptCache(config, options);
	auto payload = "{\"model\":\"" + escaped_model +
	               "\",\"messages\":" + ChatMessagesJson(prompt, options.system_prompt, explicit_openai_prompt_cache);
	if (options.has_temperature && !ProviderOmitsSamplingParameters(config, options)) {
		payload += ",\"temperature\":" + JsonDouble(options.temperature);
	}
	if (options.has_max_tokens) {
		if (config.provider == "openai" || config.provider == "cloudflare" || config.provider == "minimax" ||
		    config.provider == "moonshot" || config.provider == "snowflake" || config.provider == "mimo") {
			payload += ",\"max_completion_tokens\":" + std::to_string(options.max_tokens);
		} else {
			payload += ",\"max_tokens\":" + std::to_string(options.max_tokens);
		}
	}
	std::string response_format;
	ValidateProviderResponseFormat(config, options);
	if (config.provider == "cohere") {
		response_format = CohereResponseFormatJson(options);
	} else if (config.provider == "llamacpp") {
		response_format = LlamaCppResponseFormatJson(options);
	} else {
		response_format = OpenAIResponseFormatJson(options);
	}
	if (!response_format.empty()) {
		payload += "," + response_format;
	}
	if (config.provider == "openai" && PromptCacheEnabled(options)) {
		auto prompt_cache_key = PromptCacheKey(config, options);
		if (!prompt_cache_key.empty()) {
			payload += ",\"prompt_cache_key\":\"" + JsonEscape(prompt_cache_key) + "\"";
		}
		if (explicit_openai_prompt_cache) {
			payload += ",\"prompt_cache_options\":{\"mode\":\"explicit\"}";
		}
	}
	payload += '}';
	return payload;
}

std::string RequestPayload(const ProviderConfig &config, const std::string &prompt, const CompletionOptions &options) {
	const bool decision = IsDecisionProtocol(config.protocol);
	const bool native = options.function_name == "ai_provider_call" || decision;
	if (config.protocol == "typesafe_jev" && options.function_name != "ai_provider_call" &&
	    options.function_name != "ai_classify" && options.function_name != "ai_filter" &&
	    !IsDecisionFunction(options.function_name)) {
		throw InvalidInputException(
		    "AI provider \"typesafe\" only supports ai_provider_call, ai_classify, ai_filter, ai_decide, and ai_jev");
	}
	if (decision && config.protocol != "typesafe_jev" && options.function_name != "ai_provider_call" &&
	    !IsDecisionFunction(options.function_name)) {
		throw InvalidInputException("AI provider \"%s\" decision API only supports ai_decide and ai_provider_call",
		                            config.provider);
	}
	if (decision && options.function_name != "ai_provider_call" &&
	    (options.has_temperature || options.has_max_tokens || !options.system_prompt.empty() ||
	     !options.response_schema.empty() || !options.response_format.empty())) {
		throw InvalidInputException("Decision models do not support generation options; use classification "
		                            "instructions or native question instructions instead");
	}
	if (options.function_name == "ai_provider_call" &&
	    (options.has_temperature || options.has_max_tokens || !options.system_prompt.empty() ||
	     !options.response_schema.empty() || !options.response_format.empty() || options.explicit_model)) {
		throw InvalidInputException("ai_provider_call takes model and generation options in its JSON body");
	}
	if (native && !options.request_options.empty()) {
		throw InvalidInputException("ai_provider_call takes native options in its JSON body, not request_options");
	}
	auto payload = native ? prompt : BasicRequestPayload(config, prompt, options);
	auto extra = native ? prompt : options.request_options;
	if (extra.empty()) {
		return payload;
	}
	std::string error;
	auto doc = ReadYyjsonDocument(extra, error);
	auto root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
	if (!root || !duckdb_yyjson::yyjson_is_obj(root)) {
		throw InvalidInputException("Provider request must be a JSON object");
	}
	std::unordered_map<std::string, bool> keys;
	duckdb_yyjson::yyjson_val *key;
	duckdb_yyjson::yyjson_val *value;
	size_t index, count;
	yyjson_obj_foreach(root, index, count, key, value) {
		auto name = YyjsonString(key);
		if (!keys.emplace(name, true).second) {
			throw InvalidInputException("Duplicate provider request field: %s", name);
		}
		auto lower_name = LowerAscii(name);
		lower_name.erase(
		    std::remove_if(lower_name.begin(), lower_name.end(), [](char c) { return c == '_' || c == '-'; }),
		    lower_name.end());
		if (lower_name == "apikey" || lower_name == "xapikey" || lower_name == "authorization" ||
		    lower_name == "headers" || lower_name == "accesstoken" || lower_name == "authtoken" ||
		    lower_name == "token" || lower_name == "password" || lower_name == "clientsecret") {
			throw InvalidInputException("Credentials belong in a DuckDB secret or environment variable");
		}
		if (!native && AnthropicOmitsSamplingParameters(config) && (name == "top_p" || name == "top_k")) {
			throw InvalidInputException("Anthropic model %s does not support %s", config.model, name);
		}
		if (!native && config.provider == "openai" && OpenAIOmitsSamplingParameters(config, options) &&
		    (name == "top_p" || name == "logprobs" || name == "top_logprobs")) {
			throw InvalidInputException("OpenAI model %s does not support %s with this reasoning effort", config.model,
			                            name);
		}
		if (!native &&
		    (name == "model" || name == "messages" || name == "input" || name == "stream" || name == "temperature" ||
		     name == "max_tokens" || name == "max_completion_tokens" || name == "response_format" || name == "system" ||
		     name == "prompt_cache_key" || name == "prompt_cache_options" || name == "output_config" ||
		     name == "options" || name == "format" || name == "prompt" || name == "text")) {
			throw InvalidInputException("request_options cannot override extension-owned field: %s", name);
		}
	}
	if (native) {
		std::string model;
		if (!YyjsonDirectString(root, "model", model) || model.empty()) {
			throw InvalidInputException("ai_provider_call requires a non-empty model in its JSON body");
		}
		return payload;
	}
	if (count == 0) {
		return payload;
	}
	// Keep original JSON bytes, including integer precision and provider-specific objects.
	auto first = extra.find('{');
	auto last = extra.rfind('}');
	payload.pop_back();
	return payload + "," + extra.substr(first + 1, last - first - 1) + "}";
}

std::string EmbeddingDefaultModel(const std::string &provider) {
	auto spec = FindProviderSpec(provider);
	if (spec && spec->embedding_model && spec->embedding_model[0] != '\0') {
		return spec->embedding_model;
	}
	throw InvalidInputException("AI provider \"%s\" does not have a configured embedding endpoint. Use provider "
	                            "\"openai\" with base_url for OpenAI-compatible embedding gateways.",
	                            provider);
}

ProviderConfig ResolveEmbeddingProviderConfig(const CompletionOptions &options, bool require_api_key) {
	auto config = ProviderDefaults(options.provider);
	config.default_model = EmbeddingDefaultModel(config.provider);
	config.protocol = config.provider == "ollama" ? "ollama_embed" : "openai_embeddings";
	config.base_url = options.base_url.empty() ? ResolveBaseUrl(config)
	                                           : NormalizeBaseUrlForProvider(config.provider, options.base_url);
	config.api_key = options.api_key.empty() ? ResolveApiKey(config) : options.api_key;
	config.model = ResolveModel(config, options.model);
	ValidateResolvedProviderConfig(config, require_api_key);
	return config;
}

std::string EmbeddingEndpoint(const ProviderConfig &config) {
	if (config.protocol == "ollama_embed") {
		return config.base_url + "/api/embed";
	}
	if (EndsWith(config.base_url, "/embeddings")) {
		return config.base_url;
	}
	return config.base_url + "/embeddings";
}

std::string EmbeddingPayloadPrefix(const ProviderConfig &config) {
	return "{\"model\":\"" + JsonEscape(config.model) + "\",\"input\":";
}

std::string EmbeddingPayload(const ProviderConfig &config, const std::string &input) {
	return EmbeddingPayloadPrefix(config) + "\"" + JsonEscape(input) + "\"}";
}

std::string EmbeddingPayload(const ProviderConfig &config, const std::vector<std::string> &inputs) {
	if (inputs.size() == 1) {
		return EmbeddingPayload(config, inputs[0]);
	}
	std::string payload = EmbeddingPayloadPrefix(config) + "[";
	for (idx_t i = 0; i < inputs.size(); i++) {
		if (i > 0) {
			payload += ',';
		}
		payload += "\"" + JsonEscape(inputs[i]) + "\"";
	}
	payload += "]}";
	return payload;
}

std::vector<double> FindEmbeddingArray(duckdb_yyjson::yyjson_val *root, const std::string &key) {
	std::vector<double> values;
	if (FindYyjsonNumberArrayField(root, key, values)) {
		return values;
	}
	return {};
}

struct ParsedEmbeddingArray {
	std::vector<double> values;
	bool has_index = false;
	int64_t index = -1;
};

std::vector<std::vector<double>> ParseEmbeddingArrays(const ProviderConfig &config, duckdb_yyjson::yyjson_val *root,
                                                      idx_t expected_count) {
	std::vector<std::vector<double>> embeddings;
	if (config.protocol == "ollama_embed") {
		auto embedding_values = YyjsonObjectGet(root, "embeddings");
		if (duckdb_yyjson::yyjson_is_arr(embedding_values)) {
			duckdb_yyjson::yyjson_val *entry;
			size_t index;
			size_t max;
			yyjson_arr_foreach(embedding_values, index, max, entry) {
				std::vector<double> values;
				if (!YyjsonNumericArray(entry, values)) {
					throw IOException("AI provider embedding response contained an invalid vector at position %llu",
					                  static_cast<unsigned long long>(index));
				}
				embeddings.push_back(std::move(values));
			}
		}
		return embeddings;
	}
	auto data = YyjsonObjectGet(root, "data");
	if (duckdb_yyjson::yyjson_is_arr(data)) {
		std::vector<ParsedEmbeddingArray> parsed_embeddings;
		duckdb_yyjson::yyjson_val *entry;
		size_t index;
		size_t max;
		yyjson_arr_foreach(data, index, max, entry) {
			ParsedEmbeddingArray parsed;
			if (!YyjsonDirectNumberArray(entry, "embedding", parsed.values)) {
				throw IOException("AI provider embedding response contained an invalid vector at position %llu",
				                  static_cast<unsigned long long>(index));
			}
			parsed.has_index = YyjsonObjectGet(entry, "index") != nullptr;
			if (parsed.has_index && !YyjsonDirectInteger(entry, "index", parsed.index)) {
				throw IOException("AI provider embedding response contained a non-integer index");
			}
			parsed_embeddings.push_back(std::move(parsed));
		}
		bool has_index = false;
		bool has_unindexed = false;
		for (auto &parsed : parsed_embeddings) {
			has_index = has_index || parsed.has_index;
			has_unindexed = has_unindexed || !parsed.has_index;
		}
		if (has_index && has_unindexed) {
			throw IOException("AI provider embedding response mixed indexed and unindexed entries");
		}
		if (!has_index) {
			for (auto &parsed : parsed_embeddings) {
				embeddings.push_back(std::move(parsed.values));
			}
			return embeddings;
		}
		if (parsed_embeddings.size() != expected_count) {
			throw IOException("AI provider embedding response returned %llu embeddings for %llu input%s",
			                  static_cast<unsigned long long>(parsed_embeddings.size()),
			                  static_cast<unsigned long long>(expected_count), expected_count == 1 ? "" : "s");
		}
		embeddings.resize(expected_count);
		std::vector<bool> seen_indexes(expected_count, false);
		for (auto &parsed : parsed_embeddings) {
			if (parsed.index < 0 || static_cast<uint64_t>(parsed.index) >= static_cast<uint64_t>(expected_count)) {
				throw IOException("AI provider embedding response index %lld is outside the expected range [0, %llu)",
				                  static_cast<long long>(parsed.index),
				                  static_cast<unsigned long long>(expected_count));
			}
			auto result_index = static_cast<idx_t>(parsed.index);
			if (seen_indexes[result_index]) {
				throw IOException("AI provider embedding response contained duplicate index %lld",
				                  static_cast<long long>(parsed.index));
			}
			seen_indexes[result_index] = true;
			embeddings[result_index] = std::move(parsed.values);
		}
	}
	return embeddings;
}

std::vector<EmbeddingResult> ParseEmbeddingResults(const ProviderConfig &config, const HttpResponse &response,
                                                   idx_t expected_count) {
	// Keep one document alive for all array and usage lookups, including scalar fallback.
	std::string error;
	auto doc = ReadYyjsonDocument(response.body, error);
	auto root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
	// Standard responses must match the request even for one input. Only use the permissive
	// single-vector lookup for providers without a standard batch envelope.
	std::vector<std::vector<double>> values;
	auto ollama = config.protocol == "ollama_embed";
	auto envelope = YyjsonObjectGet(root, ollama ? "embeddings" : "data");
	if (expected_count == 1 && ollama && duckdb_yyjson::yyjson_is_num(duckdb_yyjson::yyjson_arr_get_first(envelope))) {
		std::vector<double> flat;
		if (!YyjsonNumericArray(envelope, flat)) {
			throw IOException("AI provider embedding response contained an invalid vector");
		}
		values.push_back(std::move(flat));
	} else if (expected_count == 1 && !duckdb_yyjson::yyjson_is_arr(envelope)) {
		auto embedding = FindEmbeddingArray(root, ollama ? "embeddings" : "embedding");
		if (embedding.empty() && !ollama) {
			embedding = FindEmbeddingArray(root, "embeddings");
		}
		values.push_back(std::move(embedding));
	} else {
		values = ParseEmbeddingArrays(config, root, expected_count);
	}
	if (expected_count == 1 && (values.empty() || values.front().empty())) {
		throw IOException("AI provider embedding response contained an empty embedding: %s",
		                  ErrorBodySnippet(config, response.body));
	}
	if (values.size() != expected_count) {
		throw IOException("AI provider embedding response returned %llu embeddings for %llu input%s",
		                  static_cast<unsigned long long>(values.size()),
		                  static_cast<unsigned long long>(expected_count), expected_count == 1 ? "" : "s");
	}
	for (auto &embedding : values) {
		if (embedding.empty()) {
			throw IOException("AI provider embedding response contained an empty embedding");
		}
	}
	auto prompt_tokens = FindYyjsonIntegerValue(root, "prompt_tokens");
	auto total_tokens = FindYyjsonIntegerValue(root, "total_tokens");
	std::vector<EmbeddingResult> results;
	results.reserve(values.size());
	auto distribute_tokens = [&](int64_t tokens, idx_t index) {
		if (tokens < 0) {
			return int64_t(-1);
		}
		auto count = NumericCast<int64_t>(std::max<idx_t>(1, values.size()));
		return tokens / count + (NumericCast<int64_t>(index) < tokens % count ? 1 : 0);
	};
	for (idx_t i = 0; i < values.size(); i++) {
		EmbeddingResult result;
		result.values = std::move(values[i]);
		if (i == 0) {
			result.raw_response = response.body;
		}
		result.http_status = response.status;
		result.elapsed_ms = response.elapsed_ms;
		result.retries = response.retries;
		result.cache_hit = response.cache_hit;
		result.prompt_tokens = distribute_tokens(prompt_tokens, i);
		result.total_tokens = distribute_tokens(total_tokens, i);
		results.push_back(std::move(result));
	}
	return results;
}

//! scheme://host:port with the scheme's default port filled in, so origins compare by value.
std::string UrlOrigin(const std::string &url) {
	auto host = UrlHost(url);
	auto scheme_end = url.find("://");
	auto scheme = LowerAscii(url.substr(0, scheme_end));
	auto host_start = scheme_end + 3;
	auto path_start = url.find_first_of("/?#", host_start);
	auto authority =
	    url.substr(host_start, path_start == std::string::npos ? std::string::npos : path_start - host_start);
	auto bracketed = !authority.empty() && authority.front() == '[';
	auto port_separator = bracketed ? authority.find("]:") : authority.rfind(':');
	std::string port;
	if (port_separator != std::string::npos) {
		port = authority.substr(port_separator + (bracketed ? 2 : 1));
	}
	auto first_digit = port.find_first_not_of('0');
	port = first_digit == std::string::npos ? std::string() : port.substr(first_digit);
	if (port.empty()) {
		port = scheme == "https" ? "443" : "80";
	}
	return scheme + "://" + (bracketed ? "[" + host + "]" : host) + ":" + port;
}

std::string ConfiguredOrigin(const std::string &provider, const std::string &base_url) {
	if (base_url.empty()) {
		return "";
	}
	try {
		auto normalized = NormalizeBaseUrlForProvider(provider, base_url);
		return normalized.empty() ? "" : UrlOrigin(normalized);
	} catch (InvalidInputException &) {
		// A malformed configured URL trusts no origin; the request URL check reports the real error.
		return "";
	}
}

//! Stored credentials only go to the origin they were configured for: same scheme, host and port.
//! Otherwise any session that can set base_url, such as a remote client of a Quack server, could send
//! the owner's API key elsewhere, including to another listener on the configured host.
void EnforceCredentialHost(const ProviderConfig &config, const std::string &endpoint,
                           const CompletionOptions &options) {
	if (config.api_key.empty()) {
		return;
	}
	auto origin = UrlOrigin(endpoint);
	// Environment base URLs and the provider's built-in endpoint are set by the process owner.
	auto credential_origin = options.api_key.empty() || options.api_key_base_url.empty()
	                             ? ConfiguredOrigin(config.provider, ResolveBaseUrl(ProviderDefaults(config.provider)))
	                             : ConfiguredOrigin(config.provider, options.api_key_base_url);
	if (origin == credential_origin) {
		return;
	}
	auto operator_hosts = GetEnv("DUCKDB_AI_ALLOWED_HOSTS");
	if (!operator_hosts.empty() && HostAllowedByList(UrlHost(endpoint), operator_hosts)) {
		return;
	}
	auto source = options.api_key.empty() ? std::string("the API key from the environment")
	                                      : std::string("the API key from the duckdb_ai secret");
	throw InvalidInputException(
	    "AI provider endpoint \"%s\" is not the origin %s is configured for (%s). Store base_url in the "
	    "duckdb_ai secret, set it through the provider's base URL environment variable, or add the host to the "
	    "DUCKDB_AI_ALLOWED_HOSTS environment variable.",
	    origin, source, credential_origin.empty() ? std::string("none") : credential_origin);
}

//! Every provider request gets its credential headers here, so the credential origin check cannot be skipped.
std::vector<std::string> RequestHeaders(const ProviderConfig &config, const std::string &endpoint,
                                        const CompletionOptions &options) {
	EnforceCredentialHost(config, endpoint, options);
	std::vector<std::string> headers {"Content-Type: application/json", "User-Agent: " + ExtensionUserAgent()};
	if (config.protocol == "gemini_decisions") {
		headers.push_back("x-goog-api-key: " + config.api_key);
		return headers;
	}
	if (config.provider == "mimo") {
		headers.push_back("api-key: " + config.api_key);
		if (config.protocol == "anthropic_messages") {
			headers.emplace_back("anthropic-version: 2023-06-01");
		}
		return headers;
	}
	if (config.protocol == "anthropic_messages") {
		headers.emplace_back("anthropic-version: 2023-06-01");
		if (config.provider == "moonshot" || config.provider == "zai") {
			headers.push_back("Authorization: Bearer " + config.api_key);
		} else {
			headers.push_back("x-api-key: " + config.api_key);
		}
		return headers;
	}
	if (config.provider == "azure") {
		if (!config.api_key.empty()) {
			headers.push_back("api-key: " + config.api_key);
		}
		return headers;
	}
	if (!config.api_key.empty()) {
		headers.push_back("Authorization: Bearer " + config.api_key);
	}
	if (config.provider == "openrouter") {
		auto referer = GetEnv("OPENROUTER_HTTP_REFERER");
		auto title = GetEnv("OPENROUTER_X_TITLE");
		if (!referer.empty()) {
			headers.push_back("HTTP-Referer: " + referer);
		}
		if (!title.empty()) {
			headers.push_back("X-OpenRouter-Title: " + title);
		}
	}
	if (config.provider == "xai" && PromptCacheEnabled(options)) {
		auto prompt_cache_key = PromptCacheKey(config, options);
		if (!prompt_cache_key.empty()) {
			headers.push_back("x-grok-conv-id: " + prompt_cache_key);
		}
	}
	return headers;
}

bool ExtractMessageContentText(duckdb_yyjson::yyjson_val *message, std::string &result) {
	auto content = YyjsonObjectGet(message, "content");
	if (content && duckdb_yyjson::yyjson_is_str(content)) {
		result = YyjsonString(content);
		return true;
	}
	if (!content || !duckdb_yyjson::yyjson_is_arr(content)) {
		return false;
	}

	std::string combined;
	bool found_text = false;
	duckdb_yyjson::yyjson_val *entry;
	size_t index;
	size_t max;
	yyjson_arr_foreach(content, index, max, entry) {
		std::string type;
		if (YyjsonDirectString(entry, "type", type) && type != "text") {
			continue;
		}
		std::string text;
		if (YyjsonDirectString(entry, "text", text)) {
			combined += text;
			found_text = true;
		}
	}
	if (!found_text) {
		return false;
	}
	result = std::move(combined);
	return true;
}

//! Whether the provider cut the response at the token limit: Anthropic reports "max_tokens", Ollama and
//! OpenAI-compatible APIs report "length".
bool ResponseStoppedAtTokenLimit(const ProviderConfig &config, duckdb_yyjson::yyjson_val *root) {
	std::string reason;
	if (config.protocol == "anthropic_messages") {
		return YyjsonDirectString(root, "stop_reason", reason) && reason == "max_tokens";
	}
	if (config.protocol == "ollama_chat") {
		return YyjsonDirectString(root, "done_reason", reason) && reason == "length";
	}
	auto first_choice = YyjsonArrayGet(YyjsonObjectGet(root, "choices"), 0);
	return YyjsonDirectString(first_choice, "finish_reason", reason) && reason == "length";
}

std::string ExtractCompletionText(const ProviderConfig &config, duckdb_yyjson::yyjson_val *root,
                                  const std::string &body) {
	std::string value;
	if (root) {
		if (config.protocol == "privacy_filter") {
			if (YyjsonDirectString(root, "redacted_text", value) || YyjsonDirectString(root, "masked_text", value) ||
			    YyjsonDirectString(root, "text", value) || YyjsonDirectString(root, "output", value)) {
				return value;
			}
		} else if (config.protocol == "anthropic_messages") {
			if (ExtractMessageContentText(root, value)) {
				return value;
			}
		} else if (config.protocol == "ollama_chat") {
			auto message = YyjsonObjectGet(root, "message");
			if (YyjsonDirectString(message, "content", value)) {
				return value;
			}
		} else {
			auto first_choice = YyjsonArrayGet(YyjsonObjectGet(root, "choices"), 0);
			auto message = YyjsonObjectGet(first_choice, "message");
			if (ExtractMessageContentText(message, value)) {
				return value;
			}
			if (YyjsonDirectString(message, "refusal", value)) {
				throw IOException("AI provider response contained a refusal instead of completion text: %s", value);
			}
		}
		// Fallback for gateways with non-standard response shapes: recursive search over the
		// already-parsed document.
		if (config.protocol == "privacy_filter") {
			if (FindYyjsonStringField(root, "redacted_text", value) ||
			    FindYyjsonStringField(root, "masked_text", value) || FindYyjsonStringField(root, "text", value) ||
			    FindYyjsonStringField(root, "output", value)) {
				return value;
			}
		} else if (config.protocol == "anthropic_messages") {
			if (FindYyjsonStringField(root, "text", value)) {
				return value;
			}
		} else if (FindYyjsonStringField(root, "content", value)) {
			return value;
		}
	}
	if (root && ResponseStoppedAtTokenLimit(config, root)) {
		// Nothing but reasoning fit in the token limit. Return no text so the caller reports the limit and keeps
		// the token counts, instead of failing here as an unreadable response.
		return std::string();
	}
	throw IOException("AI provider response did not contain a supported completion text field: %s",
	                  ErrorBodySnippet(config, body));
}

//! Reasoning models served by llama.cpp, vLLM, LM Studio and some gateways put their reasoning inline as a leading
//! <think>...</think> block. It is not part of the answer, so it is removed. An unclosed block means the reply was
//! all reasoning (usually cut off by max_tokens), which leaves no answer text.
std::string StripLeadingReasoning(const std::string &text) {
	static const std::pair<const char *, const char *> tags[] = {
	    {"<think>", "</think>"}, {"<thinking>", "</thinking>"}, {"<reasoning>", "</reasoning>"}};
	auto start = text.find_first_not_of(" \t\r\n");
	if (start == std::string::npos) {
		return text;
	}
	for (auto &tag : tags) {
		if (text.compare(start, std::strlen(tag.first), tag.first) != 0) {
			continue;
		}
		auto end = text.find(tag.second, start);
		if (end == std::string::npos) {
			return std::string();
		}
		auto answer = text.find_first_not_of(" \t\r\n", end + std::strlen(tag.second));
		return answer == std::string::npos ? std::string() : text.substr(answer);
	}
	return text;
}

std::string NativeResponseJson(const std::string &body) {
	std::string error;
	auto doc = ReadYyjsonDocument(body, error);
	if (doc) {
		return body;
	}
	// Buffer SSE for SQL callers; preserve event objects and reasoning/tool deltas.
	std::string line, data, events = "[";
	bool first = true, done = false;
	auto flush = [&]() {
		if (data.empty()) {
			return;
		}
		if (data == "[DONE]") {
			done = true;
			data.clear();
			return;
		}
		auto event_doc = ReadYyjsonDocument(data, error);
		auto root = event_doc ? duckdb_yyjson::yyjson_doc_get_root(event_doc.get()) : nullptr;
		if (!root || !duckdb_yyjson::yyjson_is_obj(root)) {
			throw IOException("Invalid JSON in provider event stream");
		}
		std::string type;
		YyjsonDirectString(root, "type", type);
		auto event_error = YyjsonObjectGet(root, "error");
		if (type == "error" || type == "response.failed" ||
		    (event_error && !duckdb_yyjson::yyjson_is_null(event_error))) {
			throw IOException("Provider event stream returned an error");
		}
		if (type == "message_stop" || type == "response.completed" || type == "response.incomplete") {
			done = true;
		}
		if (!first) {
			events += ',';
		}
		first = false;
		events += data;
		data.clear();
	};
	size_t position = 0;
	while (position < body.size()) {
		auto end = body.find_first_of("\r\n", position);
		line = body.substr(position, end - position);
		if (line.empty()) {
			flush();
		} else if (StartsWith(line, "data:")) {
			auto value = line.substr(5);
			if (!value.empty() && value.front() == ' ') {
				value.erase(0, 1);
			}
			if (!data.empty()) {
				data += '\n';
			}
			data += value;
		}
		if (end == std::string::npos) {
			break;
		}
		position = end + 1;
		if (body[end] == '\r' && position < body.size() && body[position] == '\n') {
			position++;
		}
	}
	flush();
	if (!done || first) {
		throw IOException("Provider event stream ended without a complete response");
	}
	return "{\"events\":" + events + "]}";
}

bool ValidateJevProbabilityObject(duckdb_yyjson::yyjson_val *object) {
	if (!object || !duckdb_yyjson::yyjson_is_obj(object)) {
		return false;
	}
	duckdb_yyjson::yyjson_val *key;
	duckdb_yyjson::yyjson_val *value;
	size_t index, count;
	bool saw_probability = false;
	yyjson_obj_foreach(object, index, count, key, value) {
		saw_probability = true;
		double probability;
		if (!duckdb_yyjson::yyjson_is_num(value) ||
		    !YyjsonDirectDouble(object, YyjsonString(key).c_str(), probability) || !std::isfinite(probability) ||
		    probability < 0 || probability > 1) {
			return false;
		}
	}
	return saw_probability;
}

bool ValidateJevResponse(duckdb_yyjson::yyjson_val *root) {
	std::string model;
	if (!YyjsonDirectString(root, "model", model) || model.empty()) {
		return false;
	}
	auto answers = YyjsonObjectGet(root, "answers");
	if (!answers || !duckdb_yyjson::yyjson_is_obj(answers)) {
		return false;
	}
	duckdb_yyjson::yyjson_val *key;
	duckdb_yyjson::yyjson_val *answer;
	size_t index, count;
	bool saw_answer = false;
	yyjson_obj_foreach(answers, index, count, key, answer) {
		saw_answer = true;
		if (!answer || !duckdb_yyjson::yyjson_is_obj(answer)) {
			return false;
		}
		std::string type;
		if (!YyjsonDirectString(answer, "type", type)) {
			return false;
		}
		if (type == "noul") {
			double value;
			if (!YyjsonDirectDouble(answer, "noul", value) || !std::isfinite(value) || value < 0 || value > 1) {
				return false;
			}
		} else if (type == "choice") {
			std::string choice;
			if (!YyjsonDirectString(answer, "choice", choice) || choice.empty() ||
			    !ValidateJevProbabilityObject(YyjsonObjectGet(answer, "probabilities"))) {
				return false;
			}
			double confidence;
			auto confidence_value = YyjsonObjectGet(answer, "confidence");
			if (confidence_value && !duckdb_yyjson::yyjson_is_null(confidence_value) &&
			    (!YyjsonDirectDouble(answer, "confidence", confidence) || !std::isfinite(confidence) ||
			     confidence < 0 || confidence > 1)) {
				return false;
			}
		} else if (type == "score") {
			double score;
			if (!YyjsonDirectDouble(answer, "score", score) || !std::isfinite(score) || score < 0 || score > 9 ||
			    !ValidateJevProbabilityObject(YyjsonObjectGet(answer, "probabilities"))) {
				return false;
			}
		} else {
			return false;
		}
	}
	return saw_answer;
}

//! Adds non-negative token counts. Each count fits BIGINT but their sum may not; -1 marks the total as unknown.
int64_t CheckedTokenSum(std::initializer_list<int64_t> counts) {
	int64_t total = 0;
	for (auto count : counts) {
		if (count > std::numeric_limits<int64_t>::max() - total) {
			return -1;
		}
		total += count;
	}
	return total;
}

CompletionResult ParseCompletionResult(const ProviderConfig &config, const HttpResponse &response,
                                       bool native = false) {
	std::string error;
	auto body = native ? NativeResponseJson(response.body) : response.body;
	auto doc = ReadYyjsonDocument(body, error);
	auto root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;

	CompletionResult result;
	if (native && (!root || !duckdb_yyjson::yyjson_is_obj(root))) {
		throw IOException("Provider response must be a JSON object");
	}
	if (native && config.protocol == "cloudflare_decision") {
		// Workers AI wraps model output in {"result": ..., "success": ..., "errors": [...]}.
		auto success = YyjsonObjectGet(root, "success");
		if (success && duckdb_yyjson::yyjson_is_false(success)) {
			throw IOException("Cloudflare Workers AI response reported success=false");
		}
		auto inner = YyjsonObjectGet(root, "result");
		if (inner && duckdb_yyjson::yyjson_is_obj(inner)) {
			size_t length = 0;
			auto json = duckdb_yyjson::yyjson_val_write(inner, 0, &length);
			if (!json) {
				throw IOException("Cloudflare Workers AI result could not be serialized");
			}
			body.assign(json, length);
			free(json);
			doc = ReadYyjsonDocument(body, error);
			root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
		}
	}
	if (native && config.protocol == "typesafe_jev" && !ValidateJevResponse(root)) {
		throw IOException("TypeSafe Jev response must contain valid model and answers");
	}
	if (native && IsDecisionProtocol(config.protocol)) {
		auto answers = YyjsonObjectGet(root, "answers");
		if (config.protocol == "openai_decisions") {
			if (!duckdb_yyjson::yyjson_is_arr(answers)) {
				throw IOException("OpenAI decision response must contain an answers array");
			}
		} else if (!duckdb_yyjson::yyjson_is_obj(answers)) {
			throw IOException("Decision model response must contain an answers object");
		}
	}
	auto response_error = YyjsonObjectGet(root, "error");
	if (native && response_error && !duckdb_yyjson::yyjson_is_null(response_error)) {
		throw IOException("Provider returned an error object");
	}
	if (native) {
		result.text = body;
	} else {
		auto text = ExtractCompletionText(config, root, response.body);
		result.text = StripLeadingReasoning(text);
		if (result.text.empty() && !text.empty()) {
			result.finish_reason = "reasoning_only";
		}
	}
	result.raw_response = response.body;
	result.http_status = response.status;
	result.elapsed_ms = response.elapsed_ms;
	result.retries = response.retries;
	result.cache_hit = response.cache_hit;
	result.prompt_tokens = -1;
	result.completion_tokens = -1;
	result.total_tokens = -1;
	result.cached_prompt_tokens = -1;
	result.cache_creation_prompt_tokens = -1;
	if (IsDecisionProtocol(config.protocol)) {
		auto usage = YyjsonObjectGet(root, "usage");
		auto gemini = config.protocol == "gemini_decisions";
		result.prompt_tokens = YyjsonIntegerOrMissing(usage, gemini ? "total_input_tokens" : "input_tokens");
		result.completion_tokens = YyjsonIntegerOrMissing(usage, gemini ? "total_output_tokens" : "output_tokens");
		if (gemini) {
			result.total_tokens = YyjsonIntegerOrMissing(usage, "total_tokens");
		}
		if (config.protocol == "openai_decisions") {
			auto details = YyjsonObjectGet(usage, "input_tokens_details");
			result.cached_prompt_tokens = YyjsonIntegerOrMissing(details, "cached_tokens");
			result.cache_creation_prompt_tokens = YyjsonIntegerOrMissing(details, "cache_write_tokens");
		}
		if (result.prompt_tokens >= 0 && result.completion_tokens >= 0) {
			result.total_tokens = CheckedTokenSum({result.prompt_tokens, result.completion_tokens});
		}
		return result;
	}

	if (config.protocol == "anthropic_messages") {
		auto usage = YyjsonObjectGet(root, "usage");
		result.prompt_tokens = YyjsonIntegerOrMissing(usage, "input_tokens");
		result.completion_tokens = YyjsonIntegerOrMissing(usage, "output_tokens");
		result.cached_prompt_tokens = YyjsonIntegerOrMissing(usage, "cache_read_input_tokens");
		result.cache_creation_prompt_tokens = YyjsonIntegerOrMissing(usage, "cache_creation_input_tokens");
		if (result.prompt_tokens >= 0 && result.completion_tokens >= 0) {
			result.total_tokens = CheckedTokenSum({result.prompt_tokens, result.completion_tokens,
			                                       std::max<int64_t>(0, result.cached_prompt_tokens),
			                                       std::max<int64_t>(0, result.cache_creation_prompt_tokens)});
		}
		YyjsonDirectString(root, "stop_reason", result.finish_reason);
		return result;
	}
	if (config.protocol == "ollama_chat") {
		result.prompt_tokens = YyjsonIntegerOrMissing(root, "prompt_eval_count");
		result.completion_tokens = YyjsonIntegerOrMissing(root, "eval_count");
		result.cached_prompt_tokens = YyjsonIntegerOrMissing(root, "prompt_eval_cached_count");
		if (result.prompt_tokens >= 0 && result.completion_tokens >= 0) {
			result.total_tokens = CheckedTokenSum({result.prompt_tokens, result.completion_tokens});
		}
		YyjsonDirectString(root, "done_reason", result.finish_reason);
		return result;
	}
	auto usage = YyjsonObjectGet(root, "usage");
	result.prompt_tokens = YyjsonIntegerOrMissing(usage, "prompt_tokens");
	result.completion_tokens = YyjsonIntegerOrMissing(usage, "completion_tokens");
	result.total_tokens = YyjsonIntegerOrMissing(usage, "total_tokens");
	auto prompt_token_details = YyjsonObjectGet(usage, "prompt_tokens_details");
	result.cached_prompt_tokens = YyjsonIntegerOrMissing(prompt_token_details, "cached_tokens");
	result.cache_creation_prompt_tokens = YyjsonIntegerOrMissing(prompt_token_details, "cache_write_tokens");
	if (config.provider == "deepseek") {
		auto cached = YyjsonIntegerOrMissing(usage, "prompt_cache_hit_tokens");
		if (cached >= 0) {
			result.cached_prompt_tokens = cached;
		}
	}
	if (config.protocol == "responses") {
		result.prompt_tokens = YyjsonIntegerOrMissing(usage, "input_tokens");
		result.completion_tokens = YyjsonIntegerOrMissing(usage, "output_tokens");
		result.cached_prompt_tokens =
		    YyjsonIntegerOrMissing(YyjsonObjectGet(usage, "input_tokens_details"), "cached_tokens");
		result.cache_creation_prompt_tokens =
		    YyjsonIntegerOrMissing(YyjsonObjectGet(usage, "input_tokens_details"), "cache_write_tokens");
		YyjsonDirectString(root, "status", result.finish_reason);
	}
	auto first_choice = YyjsonArrayGet(YyjsonObjectGet(root, "choices"), 0);
	YyjsonDirectString(first_choice, "finish_reason", result.finish_reason);
	return result;
}

//! A reply cut off by the output limit, or one that holds only reasoning, has no usable answer. It is reported as an
//! error after parsing so the usage event keeps the tokens the provider charged for.
void RequireCompleteAnswer(const CompletionResult &result, bool native) {
	if (native) {
		return;
	}
	// OpenAI-compatible APIs and Ollama report "length"; Anthropic reports "max_tokens".
	if (result.finish_reason == "length" || result.finish_reason == "max_tokens") {
		throw IOException("AI provider response stopped because max_tokens was reached; raise max_tokens or request a "
		                  "shorter response");
	}
	if (result.finish_reason == "reasoning_only") {
		throw IOException("AI provider response contained only reasoning and no answer; raise max_tokens or lower the "
		                  "model's reasoning effort");
	}
}

double EstimateCompletionCostUsd(const ProviderConfig &config, const CompletionOptions &options,
                                 const CompletionResult &result) {
	if (result.cache_hit) {
		return 0;
	}
	auto has_input_price = options.has_input_token_price_per_million;
	auto input_price = options.input_token_price_per_million;
	auto has_output_price = options.has_output_token_price_per_million;
	auto output_price = options.output_token_price_per_million;
	if (BuiltinModelPricingEnabled(options)) {
		ModelPrice price;
		auto operation = (config.protocol == "openai_decisions" || config.protocol == "gemini_decisions")
		                     ? "decision"
		                     : "completion";
		if (config.protocol == "cloudflare_decision" &&
		    (config.model == "clairic" || config.model == "clairic-flash")) {
			operation = "fields";
		}
		if (TryFindBuiltinModelPrice(config.provider, config.model, operation, price)) {
			// Long-context rates apply to the whole request. Leave explicit per-call prices untouched.
			if (config.provider == "openai" && OpenAIExplicitCacheModel(LowerAscii(config.model)) &&
			    result.prompt_tokens > 272000) {
				price.input_token_price_per_million *= 2;
				price.output_token_price_per_million *= 1.5;
			}
			if (price.provider == "anthropic" && price.model == "claude-haiku-5-5" &&
			    (result.prompt_tokens > 100000 ||
			     std::max<int64_t>(0, result.cached_prompt_tokens) > 100000 - result.prompt_tokens ||
			     std::max<int64_t>(0, result.cache_creation_prompt_tokens) >
			         100000 - result.prompt_tokens - std::max<int64_t>(0, result.cached_prompt_tokens))) {
				price.input_token_price_per_million *= 5;
				price.output_token_price_per_million *= 5;
			}
			if (!has_input_price) {
				input_price = price.input_token_price_per_million;
				has_input_price = input_price >= 0;
			}
			if (!has_output_price) {
				output_price = price.output_token_price_per_million;
				has_output_price = output_price >= 0;
			}
		}
	}
	if (!has_input_price || !has_output_price || result.prompt_tokens < 0 || result.completion_tokens < 0) {
		return -1;
	}
	auto cached_prompt_tokens = std::max<int64_t>(0, result.cached_prompt_tokens);
	auto cache_creation_prompt_tokens = std::max<int64_t>(0, result.cache_creation_prompt_tokens);
	// Anthropic reports uncached input separately; OpenAI includes cached tokens in prompt_tokens.
	auto billable_prompt_tokens =
	    config.protocol == "anthropic_messages"
	        ? result.prompt_tokens
	        : std::max<int64_t>(0, std::max<int64_t>(0, result.prompt_tokens - cached_prompt_tokens) -
	                                   cache_creation_prompt_tokens);
	auto model = LowerAscii(config.model);
	auto cached_input_multiplier = config.protocol == "anthropic_messages" ? 0.1 : 0.5;
	if (config.provider == "anthropic" &&
	    (model == "claude-fable-5-1" || model == "claude-fable-5-2" || model == "claude-mythos-5-2")) {
		cached_input_multiplier = 0.025;
	} else if (config.provider == "anthropic" && (model == "claude-opus-5-5" || model == "claude-sonnet-5-5")) {
		cached_input_multiplier = 0.05;
	} else if (config.provider == "gemini" && StartsWith(model, "gemini-4-")) {
		cached_input_multiplier = 0.05;
	} else if (config.provider == "minimax" && model == "minimax-m4") {
		cached_input_multiplier = 0.0625;
	} else if (config.provider == "minimax" && model == "minimax-m3.1-flash") {
		cached_input_multiplier = 0.1;
	} else if (config.provider == "openai" && OpenAIExplicitCacheModel(model)) {
		cached_input_multiplier = OpenAIUsesFivePercentCache(model) ? 0.05 : 0.1;
	}
	auto cache_creation_multiplier =
	    config.protocol == "anthropic_messages" || (config.provider == "openai" && OpenAIExplicitCacheModel(model))
	        ? 1.25
	        : 1.0;
	auto input_cost = static_cast<double>(billable_prompt_tokens) * input_price;
	input_cost += static_cast<double>(cached_prompt_tokens) * input_price * cached_input_multiplier;
	input_cost += static_cast<double>(cache_creation_prompt_tokens) * input_price * cache_creation_multiplier;
	auto output_cost = static_cast<double>(result.completion_tokens) * output_price;
	auto cost = (input_cost + output_cost) / 1000000.0;
	return HasEstimatedCost(cost) ? cost : -1;
}

double EstimateEmbeddingCostUsd(const ProviderConfig &config, const CompletionOptions &options,
                                const EmbeddingResult &result) {
	if (result.cache_hit) {
		return 0;
	}
	auto has_input_price = options.has_input_token_price_per_million;
	auto input_price = options.input_token_price_per_million;
	if (BuiltinModelPricingEnabled(options)) {
		ModelPrice price;
		if (TryFindBuiltinModelPrice(config.provider, config.model, "embedding", price) && !has_input_price) {
			input_price = price.input_token_price_per_million;
			has_input_price = input_price >= 0;
		}
	}
	if (!has_input_price || result.prompt_tokens < 0) {
		return -1;
	}
	auto cost = static_cast<double>(result.prompt_tokens) * input_price / 1000000.0;
	return HasEstimatedCost(cost) ? cost : -1;
}

void SpendReservation::Complete(const ProviderConfig &config, const HttpResponse &response) {
	if (reserved < 0 || response.status < 200 || response.status >= 300) {
		return;
	}
	CompletionOptions pricing;
	pricing.has_use_builtin_model_prices = true;
	pricing.use_builtin_model_prices = true;
	try {
		if (embedding) {
			std::string error;
			auto doc = ReadYyjsonDocument(response.body, error);
			auto root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
			auto usage = YyjsonObjectGet(root, "usage");
			EmbeddingResult result {};
			result.prompt_tokens = YyjsonIntegerOrMissing(usage, "prompt_tokens");
			if (result.prompt_tokens < 0) {
				result.prompt_tokens = YyjsonIntegerOrMissing(usage, "total_tokens");
			}
			Settle(EstimateEmbeddingCostUsd(config, pricing, result));
		} else {
			auto result = ParseCompletionResult(config, response, IsDecisionProtocol(config.protocol));
			Settle(EstimateCompletionCostUsd(config, pricing, result));
		}
	} catch (std::exception &) {
		// Preserve the usual parser error and never retry a successful HTTP request for accounting.
		Settle(-1);
	}
}

void PushUsageEvent(ProviderRuntimeState &state, UsageEvent event) {
	std::lock_guard<std::mutex> lock(state.usage_mutex);
	if (event.provider != "local") {
		state.usage_totals.provider_events++;
		state.usage_totals.failures += event.status == "error" ? 1 : 0;
		state.usage_totals.cache_hits += event.cache_hit ? 1 : 0;
		if (event.total_tokens >= 0) {
			auto tokens = static_cast<uint64_t>(event.total_tokens);
			state.usage_totals.known_total_tokens += MinValue<uint64_t>(
			    tokens, std::numeric_limits<uint64_t>::max() - state.usage_totals.known_total_tokens);
		} else {
			state.usage_totals.unknown_token_events++;
		}
	}
	event.event_id = state.next_usage_event_id++;
	state.usage_events.push_back(std::move(event));
	if (state.usage_events.size() > MAX_USAGE_EVENTS) {
		state.usage_events.pop_front();
		state.dropped_usage_events++;
	}
}

//! Usage character counts are Unicode characters, not UTF-8 bytes.
int64_t Utf8Length(const std::string &text) {
	int64_t count = 0;
	for (auto c : text) {
		count += (static_cast<unsigned char>(c) & 0xC0U) != 0x80;
	}
	return count;
}

UsageEvent BaseProviderUsageEvent(const ProviderConfig &config, const CompletionOptions &options,
                                  const std::string &event_name, int64_t prompt_chars, int64_t input_chars) {
	UsageEvent event {};
	event.created_at = CurrentTimestamp();
	event.event = event_name;
	event.function_name = options.function_name;
	event.query_id = options.query_id;
	event.operation_id = options.operation_id;
	event.parent_operation_id = options.parent_operation_id;
	event.provider = config.provider;
	event.protocol = config.protocol;
	event.model = config.model;
	event.prompt_chars = prompt_chars;
	event.response_chars = 0;
	event.input_chars = input_chars;
	event.dimensions = -1;
	event.prompt_tokens = -1;
	event.completion_tokens = -1;
	event.total_tokens = -1;
	event.cached_prompt_tokens = -1;
	event.cache_creation_prompt_tokens = -1;
	event.elapsed_ms = -1;
	event.estimated_cost_usd = -1;
	return event;
}

void RecordUsageEvent(const ProviderConfig &config, const std::string &prompt, const CompletionResult &result,
                      const CompletionOptions &options, const char *error = nullptr) {
	auto event = BaseProviderUsageEvent(config, options, "ai_completion", Utf8Length(prompt), -1);
	event.response_chars = Utf8Length(result.text);
	event.prompt_tokens = result.prompt_tokens;
	event.completion_tokens = result.completion_tokens;
	event.total_tokens = result.total_tokens;
	event.cached_prompt_tokens = result.cached_prompt_tokens;
	event.cache_creation_prompt_tokens = result.cache_creation_prompt_tokens;
	event.elapsed_ms = result.elapsed_ms;
	event.retries = result.retries;
	event.http_status = result.http_status;
	event.cache_hit = result.cache_hit;
	event.status = error ? "error" : "ok";
	event.error = error ? error : "";
	event.estimated_cost_usd = EstimateCompletionCostUsd(config, options, result);
	PushUsageEvent(RuntimeState(options), std::move(event));
}

//! Usage rows hold the plain error message, not DuckDB's serialized exception JSON.
std::string UsageErrorMessage(const std::exception &ex) {
	return ErrorData(ex).RawMessage();
}

void RecordFailedUsageEvent(const ProviderConfig &config, const std::string &prompt, const CompletionOptions &options,
                            long http_status, const std::string &error, int64_t retries) {
	auto event = BaseProviderUsageEvent(config, options, "ai_completion", Utf8Length(prompt), -1);
	event.retries = retries;
	event.http_status = http_status;
	event.status = "error";
	event.error = error;
	PushUsageEvent(RuntimeState(options), std::move(event));
}

void RecordEmbeddingUsageEvent(const ProviderConfig &config, const std::string &input, const EmbeddingResult &result,
                               const CompletionOptions &options, int64_t dimensions = -1) {
	auto input_chars = Utf8Length(input);
	auto event = BaseProviderUsageEvent(config, options, "ai_embedding", input_chars, input_chars);
	event.dimensions = dimensions >= 0 ? dimensions : static_cast<int64_t>(result.values.size());
	event.prompt_tokens = result.prompt_tokens;
	event.total_tokens = result.total_tokens;
	event.elapsed_ms = result.elapsed_ms;
	event.retries = result.retries;
	event.http_status = result.http_status;
	event.cache_hit = result.cache_hit;
	event.status = "ok";
	event.error = "";
	event.estimated_cost_usd = EstimateEmbeddingCostUsd(config, options, result);
	PushUsageEvent(RuntimeState(options), std::move(event));
}

void RecordFailedEmbeddingUsageEvent(const ProviderConfig &config, const std::string &input,
                                     const CompletionOptions &options, long http_status, const std::string &error,
                                     int64_t retries) {
	auto input_chars = Utf8Length(input);
	auto event = BaseProviderUsageEvent(config, options, "ai_embedding", input_chars, input_chars);
	event.retries = retries;
	event.http_status = http_status;
	event.status = "error";
	event.error = error;
	PushUsageEvent(RuntimeState(options), std::move(event));
}

double LogSampleRate(const CompletionOptions &options) {
	if (options.has_log_sample_rate) {
		if (!std::isfinite(options.log_sample_rate) || options.log_sample_rate < 0 || options.log_sample_rate > 1) {
			throw InvalidInputException("DUCKDB_AI_LOG_SAMPLE_RATE must be between 0 and 1");
		}
		return options.log_sample_rate;
	}
	auto configured = GetEnv("DUCKDB_AI_LOG_SAMPLE_RATE");
	if (configured.empty()) {
		return 1.0;
	}
	try {
		double rate = 0;
		if (!TryDoubleCast<double>(configured.c_str(), configured.size(), rate, false)) {
			throw std::invalid_argument("not a number");
		}
		if (!std::isfinite(rate) || rate < 0 || rate > 1) {
			throw InvalidInputException("DUCKDB_AI_LOG_SAMPLE_RATE must be between 0 and 1");
		}
		return rate;
	} catch (InvalidInputException &) {
		throw;
	} catch (...) {
		throw InvalidInputException("DUCKDB_AI_LOG_SAMPLE_RATE must be a number between 0 and 1");
	}
}

uint64_t StableHash(const std::string &input) {
	uint64_t hash = 1469598103934665603ULL;
	for (auto c : input) {
		hash ^= static_cast<unsigned char>(c);
		hash *= 1099511628211ULL;
	}
	return hash;
}

bool ShouldPostLog(const CompletionOptions &options, const std::string &sample_key) {
	auto rate = LogSampleRate(options);
	if (rate >= 1) {
		return true;
	}
	if (rate <= 0) {
		return false;
	}
	auto bucket = static_cast<double>(StableHash(sample_key) % 1000000) / 1000000.0;
	return bucket < rate;
}

std::string LogTags(const CompletionOptions &options) {
	return options.log_tags.empty() ? GetEnv("DUCKDB_AI_LOG_TAGS") : options.log_tags;
}

std::string LogFormat(const CompletionOptions &options) {
	auto format = LowerAscii(options.log_format.empty() ? GetEnv("DUCKDB_AI_LOG_FORMAT") : options.log_format);
	if (format.empty() || format == "generic" || format == "json" || format == "generic_json") {
		return "generic_json";
	}
	if (format == "otlp" || format == "otlp_json") {
		return "otlp_json";
	}
	throw InvalidInputException("DUCKDB_AI_LOG_FORMAT must be one of: generic, json, generic_json, otlp, otlp_json");
}

bool LogStrict(const CompletionOptions &options) {
	return options.has_log_strict ? options.log_strict : EnvFlagEnabled("DUCKDB_AI_LOG_STRICT");
}

void SubmitUsageLog(const CompletionOptions &options, const std::string &log_endpoint, std::string payload,
                    const std::string &error_prefix) {
	auto log_strict = LogStrict(options);
	try {
		EnforceAllowedHost(log_endpoint, options);
		if (log_strict) {
			HttpPost(log_endpoint, payload, {"Content-Type: application/json"}, TimeoutSeconds(options), true,
			         RetryCount(options), RetryBackoffMs(options), options.client_context);
			return;
		}
		UsageLogJob job;
		job.url = log_endpoint;
		job.payload = std::move(payload);
		job.headers = {"Content-Type: application/json"};
		job.timeout_seconds = TimeoutSeconds(options);
		job.retry_count = RetryCount(options);
		job.retry_backoff_ms = RetryBackoffMs(options);
		EnqueueUsageLog(RuntimeState(options), std::move(job));
	} catch (InterruptException &) {
		// A strict log POST runs inside the query, so a cancellation or timeout during it stops the query.
		throw;
	} catch (std::exception &ex) {
		if (log_strict) {
			throw IOException("%s: %s", error_prefix, ex.what());
		}
	}
}

void AppendJsonAttribute(std::string &payload, bool &wrote, const std::string &attribute) {
	if (wrote) {
		payload += ',';
	}
	payload += attribute;
	wrote = true;
}

std::string OtlpStringAttribute(const std::string &key, const std::string &value) {
	return "{\"key\":\"" + JsonEscape(key) + "\",\"value\":{\"stringValue\":\"" + JsonEscape(value) + "\"}}";
}

std::string OtlpIntAttribute(const std::string &key, int64_t value) {
	return "{\"key\":\"" + JsonEscape(key) + "\",\"value\":{\"intValue\":\"" + std::to_string(value) + "\"}}";
}

std::string OtlpDoubleAttribute(const std::string &key, double value) {
	return "{\"key\":\"" + JsonEscape(key) + "\",\"value\":{\"doubleValue\":" + JsonDouble(value) + "}}";
}

std::string OtlpLogPayload(const std::string &event, const std::string &function_name, const std::string &query_id,
                           const std::string &provider, const std::string &protocol, const std::string &model,
                           const std::string &log_tags, const std::string &text_name, const std::string &text_value,
                           const std::string &extra_text_name, const std::string &extra_text_value, bool include_text,
                           const std::vector<std::pair<std::string, int64_t>> &metrics, double estimated_cost_usd) {
	std::string attributes;
	bool wrote_attribute = false;
	AppendJsonAttribute(attributes, wrote_attribute, OtlpStringAttribute("ai.event", event));
	if (!function_name.empty()) {
		AppendJsonAttribute(attributes, wrote_attribute, OtlpStringAttribute("ai.function_name", function_name));
	}
	if (!query_id.empty()) {
		AppendJsonAttribute(attributes, wrote_attribute, OtlpStringAttribute("ai.query_id", query_id));
	}
	AppendJsonAttribute(attributes, wrote_attribute, OtlpStringAttribute("ai.provider", provider));
	AppendJsonAttribute(attributes, wrote_attribute, OtlpStringAttribute("ai.protocol", protocol));
	AppendJsonAttribute(attributes, wrote_attribute, OtlpStringAttribute("ai.model", model));
	for (auto &metric : metrics) {
		AppendJsonAttribute(attributes, wrote_attribute, OtlpIntAttribute(metric.first, metric.second));
	}
	if (HasEstimatedCost(estimated_cost_usd)) {
		AppendJsonAttribute(attributes, wrote_attribute,
		                    OtlpDoubleAttribute("ai.estimated_cost_usd", estimated_cost_usd));
	}
	if (!log_tags.empty()) {
		AppendJsonAttribute(attributes, wrote_attribute, OtlpStringAttribute("ai.tags", log_tags));
	}
	if (include_text) {
		AppendJsonAttribute(attributes, wrote_attribute, OtlpStringAttribute(text_name, text_value));
		if (!extra_text_name.empty()) {
			AppendJsonAttribute(attributes, wrote_attribute, OtlpStringAttribute(extra_text_name, extra_text_value));
		}
	}

	return std::string("{\"resourceLogs\":[{\"resource\":{\"attributes\":[") +
	       OtlpStringAttribute("service.name", "duckdb_ai") +
	       "]},\"scopeLogs\":[{\"scope\":{\"name\":\"duckdb_ai\"},\"logRecords\":[{\"severityText\":\"INFO\","
	       "\"body\":{\"stringValue\":\"" +
	       JsonEscape(event) + "\"},\"attributes\":[" + attributes + "]}]}]}]}";
}

void MaybePostUsageLog(const ProviderConfig &config, const std::string &prompt, const CompletionResult &result,
                       const CompletionOptions &options) {
	auto log_endpoint = options.log_endpoint.empty() ? GetEnv("DUCKDB_AI_LOG_ENDPOINT") : options.log_endpoint;
	if (log_endpoint.empty()) {
		return;
	}
	if (!ShouldPostLog(options, "completion|" + config.provider + "|" + config.model + "|" + prompt)) {
		return;
	}

	auto include_text =
	    options.has_log_include_text ? options.log_include_text : EnvFlagEnabled("DUCKDB_AI_LOG_INCLUDE_TEXT");
	auto log_tags = LogTags(options);
	auto estimated_cost_usd = EstimateCompletionCostUsd(config, options, result);
	std::string payload;
	if (LogFormat(options) == "otlp_json") {
		std::vector<std::pair<std::string, int64_t>> metrics {
		    {"ai.prompt_chars", static_cast<int64_t>(prompt.size())},
		    {"ai.response_chars", static_cast<int64_t>(result.text.size())},
		    {"ai.prompt_tokens", result.prompt_tokens},
		    {"ai.completion_tokens", result.completion_tokens},
		    {"ai.total_tokens", result.total_tokens},
		    {"ai.cached_prompt_tokens", result.cached_prompt_tokens},
		    {"ai.cache_creation_prompt_tokens", result.cache_creation_prompt_tokens},
		    {"ai.elapsed_ms", result.elapsed_ms},
		    {"ai.retries", result.retries},
		    {"http.status_code", result.http_status},
		};
		payload = OtlpLogPayload("ai_completion", options.function_name, options.query_id, config.provider,
		                         config.protocol, config.model, log_tags, "ai.prompt", prompt, "ai.response",
		                         result.text, include_text, metrics, estimated_cost_usd);
	} else {
		payload = std::string("{") + "\"extension\":\"duckdb_ai\"," + "\"event\":\"ai_completion\"," +
		          "\"function_name\":\"" + JsonEscape(options.function_name) + "\"," + "\"query_id\":\"" +
		          JsonEscape(options.query_id) + "\"," + "\"provider\":\"" + JsonEscape(config.provider) + "\"," +
		          "\"protocol\":\"" + JsonEscape(config.protocol) + "\"," + "\"model\":\"" + JsonEscape(config.model) +
		          "\"," + "\"prompt_chars\":" + std::to_string(prompt.size()) + "," +
		          "\"response_chars\":" + std::to_string(result.text.size()) + "," +
		          "\"prompt_tokens\":" + std::to_string(result.prompt_tokens) + "," +
		          "\"completion_tokens\":" + std::to_string(result.completion_tokens) + "," +
		          "\"total_tokens\":" + std::to_string(result.total_tokens) + "," +
		          "\"cached_prompt_tokens\":" + std::to_string(result.cached_prompt_tokens) + "," +
		          "\"cache_creation_prompt_tokens\":" + std::to_string(result.cache_creation_prompt_tokens) + "," +
		          "\"elapsed_ms\":" + std::to_string(result.elapsed_ms) + "," +
		          "\"retries\":" + std::to_string(result.retries) + "," +
		          "\"http_status\":" + std::to_string(result.http_status) + "," +
		          "\"cache_hit\":" + std::string(result.cache_hit ? "true" : "false") + "," + "\"status\":\"ok\"";

		if (HasEstimatedCost(estimated_cost_usd)) {
			payload += ",\"estimated_cost_usd\":" + JsonDouble(estimated_cost_usd);
		}
		if (include_text) {
			payload += ",\"prompt\":\"" + JsonEscape(prompt) + "\",\"response\":\"" + JsonEscape(result.text) + "\"";
		}
		if (!log_tags.empty()) {
			payload += ",\"tags\":\"" + JsonEscape(log_tags) + "\"";
		}
		payload += '}';
	}

	SubmitUsageLog(options, log_endpoint, std::move(payload), "AI usage log request failed");
}

void MaybePostEmbeddingLog(const ProviderConfig &config, const std::string &input, const EmbeddingResult &result,
                           const CompletionOptions &options) {
	auto log_endpoint = options.log_endpoint.empty() ? GetEnv("DUCKDB_AI_LOG_ENDPOINT") : options.log_endpoint;
	if (log_endpoint.empty()) {
		return;
	}
	if (!ShouldPostLog(options, "embedding|" + config.provider + "|" + config.model + "|" + input)) {
		return;
	}

	auto include_text =
	    options.has_log_include_text ? options.log_include_text : EnvFlagEnabled("DUCKDB_AI_LOG_INCLUDE_TEXT");
	auto log_tags = LogTags(options);
	auto estimated_cost_usd = EstimateEmbeddingCostUsd(config, options, result);
	std::string payload;
	if (LogFormat(options) == "otlp_json") {
		std::vector<std::pair<std::string, int64_t>> metrics {
		    {"ai.input_chars", static_cast<int64_t>(input.size())},
		    {"ai.dimensions", static_cast<int64_t>(result.values.size())},
		    {"ai.prompt_tokens", result.prompt_tokens},
		    {"ai.total_tokens", result.total_tokens},
		    {"ai.elapsed_ms", result.elapsed_ms},
		    {"ai.retries", result.retries},
		    {"http.status_code", result.http_status},
		};
		payload = OtlpLogPayload("ai_embedding", options.function_name, options.query_id, config.provider,
		                         config.protocol, config.model, log_tags, "ai.input", input, "", "", include_text,
		                         metrics, estimated_cost_usd);
	} else {
		payload = std::string("{") + "\"extension\":\"duckdb_ai\"," + "\"event\":\"ai_embedding\"," +
		          "\"function_name\":\"" + JsonEscape(options.function_name) + "\"," + "\"query_id\":\"" +
		          JsonEscape(options.query_id) + "\"," + "\"provider\":\"" + JsonEscape(config.provider) + "\"," +
		          "\"protocol\":\"" + JsonEscape(config.protocol) + "\"," + "\"model\":\"" + JsonEscape(config.model) +
		          "\"," + "\"input_chars\":" + std::to_string(input.size()) + "," +
		          "\"dimensions\":" + std::to_string(result.values.size()) + "," +
		          "\"prompt_tokens\":" + std::to_string(result.prompt_tokens) + "," +
		          "\"total_tokens\":" + std::to_string(result.total_tokens) + "," +
		          "\"elapsed_ms\":" + std::to_string(result.elapsed_ms) + "," +
		          "\"retries\":" + std::to_string(result.retries) + "," +
		          "\"http_status\":" + std::to_string(result.http_status) + "," +
		          "\"cache_hit\":" + std::string(result.cache_hit ? "true" : "false") + "," + "\"status\":\"ok\"";

		if (HasEstimatedCost(estimated_cost_usd)) {
			payload += ",\"estimated_cost_usd\":" + JsonDouble(estimated_cost_usd);
		}
		if (include_text) {
			payload += ",\"input\":\"" + JsonEscape(input) + "\"";
		}
		if (!log_tags.empty()) {
			payload += ",\"tags\":\"" + JsonEscape(log_tags) + "\"";
		}
		payload += '}';
	}

	SubmitUsageLog(options, log_endpoint, std::move(payload), "AI embedding log request failed");
}

//! Serialize one embedding into a minimal single-input response body so batched results can be
//! stored in the response cache and replayed later through ParseEmbeddingResults.
std::string SerializeEmbeddingCacheBody(const ProviderConfig &config, const EmbeddingResult &result) {
	std::string body = config.protocol == "ollama_embed" ? "{\"embeddings\":[[" : "{\"data\":[{\"embedding\":[";
	// Shortest round-trip formatting parses back to the same doubles and is far cheaper than an ostringstream per
	// value.
	duckdb_fmt::memory_buffer values;
	for (idx_t i = 0; i < result.values.size(); i++) {
		if (i > 0) {
			values.push_back(',');
		}
		duckdb_fmt::format_to(values, "{}", result.values[i]);
	}
	body.append(values.data(), values.size());
	body += config.protocol == "ollama_embed" ? "]]" : "]}]";
	if (result.prompt_tokens >= 0) {
		body += ",\"prompt_tokens\":" + std::to_string(result.prompt_tokens);
	}
	if (result.total_tokens >= 0) {
		body += ",\"total_tokens\":" + std::to_string(result.total_tokens);
	}
	body += '}';
	return body;
}

void ValidateEmbeddingInputLimits(const std::string &input, idx_t request_bytes,
                                  const ProviderCapabilities &capabilities) {
	auto input_tokens = ProfileTokenEstimate(input, capabilities.token_estimate_multiplier);
	if (input_tokens > capabilities.max_batch_tokens) {
		throw InvalidInputException(
		    "AI embedding input has %lld estimated tokens; external model request limit is %lld",
		    static_cast<long long>(input_tokens), static_cast<long long>(capabilities.max_batch_tokens));
	}
	auto limit = capabilities.context_tokens;
	if (capabilities.max_input_tokens > 0 && (limit <= 0 || capabilities.max_input_tokens < limit)) {
		limit = capabilities.max_input_tokens;
	}
	if (limit > 0 && input_tokens > limit) {
		throw InvalidInputException(
		    "AI embedding input has %lld estimated tokens; external model context limit is %lld",
		    static_cast<long long>(input_tokens), static_cast<long long>(limit));
	}
	if (NumericCast<int64_t>(request_bytes) > capabilities.max_request_bytes) {
		throw InvalidInputException("AI embedding request has %llu bytes; external model request limit is %lld",
		                            static_cast<unsigned long long>(request_bytes),
		                            static_cast<long long>(capabilities.max_request_bytes));
	}
}

std::string EmbeddingDimensionError(const EmbeddingResult &result, const ProviderCapabilities &capabilities) {
	if (capabilities.embedding_dimensions <= 0 ||
	    NumericCast<int64_t>(result.values.size()) == capabilities.embedding_dimensions) {
		return "";
	}
	return StringUtil::Format("AI embedding provider returned %llu dimensions; external model expects %lld",
	                          static_cast<unsigned long long>(result.values.size()),
	                          static_cast<long long>(capabilities.embedding_dimensions));
}

//! Scalar responses and cached batch rows share validation and rejected-response cleanup.
//! Preserve exception messages for parse failures and plain diagnostic text for dimension failures.
EmbeddingResult ParseValidatedEmbeddingResult(const ProviderConfig &config, const std::string &input,
                                              const HttpResponse &response, const CompletionOptions &options,
                                              const ProviderCapabilities &capabilities, const std::string &cache_key) {
	auto record_failure = [&](const std::string &error) {
		if (!cache_key.empty()) {
			RemoveCachedResponse(RuntimeState(options), cache_key, response.cache_id);
		}
		RecordFailedEmbeddingUsageEvent(config, input, options, response.status, error, response.retries);
	};
	EmbeddingResult result;
	try {
		auto results = ParseEmbeddingResults(config, response, 1);
		result = std::move(results.front());
	} catch (std::exception &ex) {
		record_failure(UsageErrorMessage(ex));
		throw;
	}
	auto dimension_error = EmbeddingDimensionError(result, capabilities);
	if (!dimension_error.empty()) {
		record_failure(dimension_error);
		throw InvalidInputException("%s", dimension_error);
	}
	return result;
}

void ValidateCompletionRequestLimits(const std::string &prompt, const std::string &payload,
                                     const CompletionOptions &options) {
	auto capabilities = GetProviderCapabilities(options, false);
	auto input_tokens = EstimatedCompletionInputTokens(prompt, options, capabilities.token_estimate_multiplier);
	if (capabilities.context_tokens > 0 && input_tokens > capabilities.context_tokens) {
		throw InvalidInputException(
		    "AI completion input has %lld estimated tokens; external model context limit is %lld",
		    static_cast<long long>(input_tokens), static_cast<long long>(capabilities.context_tokens));
	}
	if (capabilities.context_window_tokens > 0) {
		auto output_tokens = EstimatedOutputTokens(options, capabilities.protocol);
		if (output_tokens > capabilities.context_window_tokens ||
		    input_tokens > capabilities.context_window_tokens - output_tokens) {
			throw InvalidInputException(
			    "AI completion estimated input plus output exceeds external model context window");
		}
	}
	if (capabilities.max_input_tokens > 0 && input_tokens > capabilities.max_input_tokens) {
		throw InvalidInputException("AI completion input exceeds external model max_input_tokens");
	}
	if (NumericCast<int64_t>(payload.size()) > capabilities.max_request_bytes) {
		throw InvalidInputException("AI completion request has %llu bytes; external model request limit is %lld",
		                            static_cast<unsigned long long>(payload.size()),
		                            static_cast<long long>(capabilities.max_request_bytes));
	}
}

//! Fetch a provider response, going through the response cache and in-flight request coalescing
//! when caching is enabled. Sets cache_key_out whenever the response cache is consulted so
//! callers can evict entries that later fail response parsing.
HttpResponse FetchProviderResponse(const std::string &operation, const ProviderConfig &config,
                                   const std::string &endpoint, const std::string &payload,
                                   const CompletionOptions &options, int64_t estimated_tokens,
                                   std::string &cache_key_out, int64_t &retries_out, int64_t dimensions = -1) {
	if (!ResponseCacheEnabled(options)) {
		return ProviderHttpPost(config, operation == "embedding", endpoint, payload,
		                        RequestHeaders(config, endpoint, options), options, estimated_tokens, retries_out);
	}
	ResponseLookup lookup(RuntimeState(options));
	HttpResponse response;
	if (!lookup.Begin(ResponseCacheKeyPrefix(operation, config, endpoint, options) + payload, options, response,
	                  dimensions)) {
		if (lookup.owner) {
			try {
				response =
				    ProviderHttpPost(config, operation == "embedding", endpoint, payload,
				                     RequestHeaders(config, endpoint, options), options, estimated_tokens, retries_out);
				lookup.Publish(response, options);
			} catch (std::exception &ex) {
				lookup.Fail(UsageErrorMessage(ex));
				throw;
			}
		} else {
			response = lookup.Wait(options);
		}
	}
	cache_key_out = std::move(lookup.key);
	return response;
}

//! Issue one batched embedding request and record per-input usage events.
class EmbeddingBatchTooLargeException : public std::runtime_error {
public:
	explicit EmbeddingBatchTooLargeException(const std::string &message) : std::runtime_error(message) {
	}
};

bool IsEmbeddingBatchTooLarge(long status, const std::string &error) {
	if (status == 413) {
		return true;
	}
	auto message = LowerAscii(error);
	return message.find("payload too large") != std::string::npos ||
	       message.find("request too large") != std::string::npos ||
	       message.find("maximum context") != std::string::npos;
}

std::vector<EmbeddingResult> EmbedBatchRequest(const ProviderConfig &config, const std::string &endpoint,
                                               const std::vector<std::string> &inputs,
                                               const CompletionOptions &options) {
	auto payload = EmbeddingPayload(config, inputs);
	auto capabilities = GetProviderCapabilities(options, true);
	auto total_tokens = int64_t(0);
	for (auto &input : inputs) {
		total_tokens += ProfileTokenEstimate(input, capabilities.token_estimate_multiplier);
	}
	HttpResponse response;
	int64_t retries = 0;
	try {
		response = ProviderHttpPost(config, true, endpoint, payload, RequestHeaders(config, endpoint, options), options,
		                            total_tokens, retries);
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &ex) {
		for (auto &input : inputs) {
			RecordFailedEmbeddingUsageEvent(config, input, options, 0, UsageErrorMessage(ex), retries);
		}
		throw;
	}
	if (response.status < 200 || response.status >= 300) {
		auto error = ProviderErrorDetail(config, response);
		if (inputs.size() > 1 && IsEmbeddingBatchTooLarge(response.status, error)) {
			throw EmbeddingBatchTooLargeException(error);
		}
		for (auto &input : inputs) {
			RecordFailedEmbeddingUsageEvent(config, input, options, response.status, error, response.retries);
		}
		throw IOException("%s", error);
	}
	std::vector<EmbeddingResult> results;
	try {
		results = ParseEmbeddingResults(config, response, inputs.size());
	} catch (std::exception &ex) {
		for (auto &input : inputs) {
			RecordFailedEmbeddingUsageEvent(config, input, options, response.status, UsageErrorMessage(ex),
			                                response.retries);
		}
		throw;
	}
	if (capabilities.embedding_dimensions > 0) {
		for (auto &result : results) {
			auto error = EmbeddingDimensionError(result, capabilities);
			if (!error.empty()) {
				for (auto &input : inputs) {
					RecordFailedEmbeddingUsageEvent(config, input, options, response.status, error, response.retries);
				}
				throw InvalidInputException("%s", error);
			}
		}
	}
	for (idx_t i = 0; i < results.size(); i++) {
		RecordEmbeddingUsageEvent(config, inputs[i], results[i], options);
		MaybePostEmbeddingLog(config, inputs[i], results[i], options);
	}
	return results;
}

} // namespace

int64_t EstimateDecisionInputTokens(const std::string &payload, const CompletionOptions &options) {
	ValidateCompletionRequestLimits(payload, payload, options);
	return ProfileTokenEstimate(payload, GetProviderCapabilities(options).token_estimate_multiplier);
}

double EstimateCatalogCost(const std::string &provider, const std::string &model, const std::string &task,
                           int64_t input, int64_t output, int64_t reads, int64_t writes) {
	if (input < 0 || output < 0 || reads < 0 || writes < 0 || reads > input || writes > input - reads) {
		throw InvalidInputException("Expected nonnegative token counts with cache reads plus writes <= input tokens");
	}
	auto operation = LowerAscii(task);
	if (operation != "completion" && operation != "decision" && operation != "fields" && operation != "embedding") {
		throw InvalidInputException("ai_estimate_cost requires task completion, decision, fields or embedding");
	}
	ProviderConfig config {};
	config.provider = NormalizeProviderNameInternal(provider);
	config.model = model;
	if (operation == "decision" && config.provider == "cloudflare" && StartsWith(model, "@cf/cloudflare/")) {
		config.model = model.substr(std::strlen("@cf/cloudflare/"));
	}
	// The original price table classifies legacy decision models as completions.
	// Keep its SQL schema intact, but disambiguate models that also support chat.
	const bool separate_decision_price =
	    operation == "decision" && (config.provider == "openai" || config.provider == "gemini");
	auto lookup = operation == "decision" && !separate_decision_price ? "completion" : operation;
	ModelPrice price;
	if (!TryFindBuiltinModelPrice(config.provider, config.model, lookup, price) ||
	    price.decision != (operation == "decision")) {
		return -1;
	}
	if (operation == "embedding") {
		if (output || reads || writes) {
			throw InvalidInputException("Embedding estimates require zero output, cache read and cache write tokens");
		}
		return static_cast<double>(input) * price.input_token_price_per_million / 1000000.0;
	}
	if (separate_decision_price) {
		if (config.provider == "gemini" && (output || reads || writes)) {
			throw InvalidInputException(
			    "Gemini decision estimates require zero output, cache read and cache write tokens");
		}
		config.protocol = config.provider + "_decisions";
	} else if (operation == "fields") {
		config.protocol = "cloudflare_decision";
		config.model = price.model;
	} else if (config.provider == "anthropic") {
		config.protocol = "anthropic_messages";
	}
	CompletionOptions options;
	options.has_use_builtin_model_prices = true;
	options.use_builtin_model_prices = true;
	CompletionResult result {};
	result.prompt_tokens = config.protocol == "anthropic_messages" ? input - reads - writes : input;
	result.completion_tokens = output;
	result.cached_prompt_tokens = reads;
	result.cache_creation_prompt_tokens = writes;
	return EstimateCompletionCostUsd(config, options, result);
}

int64_t Utf8CharacterCount(const std::string &text) {
	return Utf8Length(text);
}

bool JsonNestingWithinLimit(const std::string &input) {
	return JsonNestingWithinLimitInternal(input);
}

bool ParseJevAnswer(const std::string &response, const std::string &question_key, const std::string &answer_type,
                    std::string &choice, double &probability) {
	std::string error;
	auto doc = ReadYyjsonDocument(response, error);
	auto root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
	auto answers = YyjsonObjectGet(root, "answers");
	auto answer = YyjsonObjectGet(answers, question_key.c_str());
	std::string actual_type;
	if (!answer || !duckdb_yyjson::yyjson_is_obj(answer) || !YyjsonDirectString(answer, "type", actual_type) ||
	    actual_type != answer_type) {
		return false;
	}
	if (answer_type == "choice") {
		return YyjsonDirectString(answer, "choice", choice);
	}
	if (answer_type == "noul") {
		return YyjsonDirectDouble(answer, "noul", probability) && std::isfinite(probability) && probability >= 0 &&
		       probability <= 1;
	}
	return false;
}

std::string NormalizeProviderName(const std::string &provider) {
	return NormalizeProviderNameInternal(provider);
}

ProviderConfig ResolveProvider(const std::string &provider, const std::string &model) {
	CompletionOptions options;
	options.provider = provider;
	options.model = model;
	return ResolveProvider(options);
}

ProviderConfig ResolveProvider(const CompletionOptions &options) {
	return ResolveProviderConfig(options, true);
}

ProviderConfig DescribeEvalProvider(const CompletionOptions &options) {
	return ResolveProviderConfig(options, false);
}

bool EvalJsonMatches(const string &expected, const string *actual) {
	// Reuse the schema validator’s exact numeric comparisons and depth limit.
	JsonValue reference, prediction;
	string error;
	if (expected.find('\0') != string::npos || !ParseJsonValueDocument(expected, reference, error, true)) {
		return false;
	}
	return !actual || (actual->find('\0') == string::npos && ParseJsonValueDocument(*actual, prediction, error, true) &&
	                   JsonValueEquals(reference, prediction));
}

double EvalCost(const ProviderConfig &config, const CompletionOptions &options, const CompletionResult &result) {
	return EstimateCompletionCostUsd(config, options, result);
}

ModelIdentity DescribeModel(const CompletionOptions &options) {
	bool embedding = options.function_name == "ai_embed" || options.function_name == "ai_similarity";
	auto config = embedding ? ResolveEmbeddingProviderConfig(options, false) : ResolveProviderConfig(options, false);
	return {config.provider, config.model};
}

void SnapshotEnvironmentOptions(CompletionOptions &options) {
	SnapshotEnvironmentOptionsInternal(options);
}

std::string ProviderBaseUrl(const std::string &provider) {
	return ResolveBaseUrl(ProviderDefaults(provider));
}

std::string ProviderProtocol(const std::string &provider) {
	return ProviderDefaults(provider).protocol;
}

ProviderCapabilities GetProviderCapabilities(const CompletionOptions &options, bool embedding) {
	auto config = embedding ? ResolveEmbeddingProviderConfig(options, false) : ResolveProviderConfig(options, false);
	if (!config.base_url.empty()) {
		UrlHost(config.base_url);
	}
	ProviderCapabilities capabilities;
	capabilities.provider = config.provider;
	capabilities.protocol = config.protocol;
	// These are deliberately conservative transport limits. Provider account tiers and
	// model-specific limits can be lower, in which case EmbedMany recursively splits a
	// rejected payload instead of failing the whole vector.
	capabilities.max_batch_inputs = 512;
	capabilities.max_batch_tokens = 100000;
	capabilities.max_request_bytes = 8LL * 1024 * 1024;
	capabilities.context_tokens = -1;
	capabilities.embedding_dimensions = -1;
	capabilities.native_batch_jobs = false;
	if (config.protocol == "ollama_embed") {
		capabilities.max_batch_inputs = 128;
		capabilities.max_batch_tokens = 32768;
		capabilities.max_request_bytes = 4LL * 1024 * 1024;
	}
	if (!options.model_options.empty()) {
		std::string error;
		auto document = ReadYyjsonDocument(options.model_options, error);
		auto root = document ? duckdb_yyjson::yyjson_doc_get_root(document.get()) : nullptr;
		if (!root || !duckdb_yyjson::yyjson_is_obj(root)) {
			throw InvalidInputException("External model options must be a JSON object: %s", error);
		}
		auto apply_limit = [&](const char *name, int64_t &target, int64_t maximum) {
			if (!YyjsonObjectGet(root, name)) {
				return false;
			}
			int64_t value;
			if (!YyjsonDirectInteger(root, name, value)) {
				throw InvalidInputException("External model option \"%s\" must be a positive integer", name);
			}
			if (value <= 0 || value > maximum) {
				throw InvalidInputException("External model option \"%s\" must be between 1 and %lld", name,
				                            static_cast<long long>(maximum));
			}
			target = value;
			return true;
		};
		if (!apply_limit("max_batch_inputs", capabilities.max_batch_inputs, 1000000)) {
			apply_limit("max_inputs", capabilities.max_batch_inputs, 1000000);
		}
		apply_limit("max_batch_tokens", capabilities.max_batch_tokens, 1000000000);
		apply_limit("max_request_bytes", capabilities.max_request_bytes,
		            static_cast<int64_t>(MAX_HTTP_RESPONSE_BYTES_LIMIT));
		apply_limit("context_size", capabilities.context_window_tokens, 1000000000);
		apply_limit("max_input_tokens", capabilities.max_input_tokens, 1000000000);
		capabilities.context_tokens =
		    capabilities.context_window_tokens > 0 ? capabilities.context_window_tokens : capabilities.max_input_tokens;
		auto multiplier = YyjsonObjectGet(root, "token_estimate_multiplier");
		if (multiplier) {
			if (!duckdb_yyjson::yyjson_is_num(multiplier)) {
				throw InvalidInputException("token_estimate_multiplier must be a number between 1 and 16");
			}
			auto value = duckdb_yyjson::yyjson_get_num(multiplier);
			if (!std::isfinite(value) || value < 1 || value > 16) {
				throw InvalidInputException("token_estimate_multiplier must be a number between 1 and 16");
			}
			capabilities.token_estimate_multiplier = value;
		}
		apply_limit("embedding_dimensions", capabilities.embedding_dimensions, 1000000);
		auto native_batch = YyjsonObjectGet(root, "native_batch_support");
		if (!native_batch) {
			native_batch = YyjsonObjectGet(root, "native_batch_jobs");
		}
		if (native_batch) {
			if (!duckdb_yyjson::yyjson_is_bool(native_batch)) {
				throw InvalidInputException("External model native_batch_support must be a boolean");
			}
			capabilities.native_batch_jobs = duckdb_yyjson::yyjson_get_bool(native_batch);
		}
	}
	return capabilities;
}

void ApplyModelProfileOptions(CompletionOptions &options) {
	if (options.model_options.empty()) {
		return;
	}
	std::string error;
	auto document = ReadYyjsonDocument(options.model_options, error);
	auto root = document ? duckdb_yyjson::yyjson_doc_get_root(document.get()) : nullptr;
	if (!root || !duckdb_yyjson::yyjson_is_obj(root)) {
		throw InvalidInputException("External model options must be a JSON object: %s", error);
	}
	auto apply_price = [&](const char *name, bool &has_value, double &target) {
		double value;
		if (!YyjsonDirectDouble(root, name, value)) {
			return;
		}
		if (!std::isfinite(value) || value < 0) {
			throw InvalidInputException("External model option \"%s\" must be a finite non-negative number", name);
		}
		if (!has_value) {
			has_value = true;
			target = value;
		}
	};
	apply_price("input_token_price_per_million", options.has_input_token_price_per_million,
	            options.input_token_price_per_million);
	apply_price("output_token_price_per_million", options.has_output_token_price_per_million,
	            options.output_token_price_per_million);
}

int64_t EstimateTokenCount(const std::string &input) {
	return EstimateTokenCount(NumericCast<idx_t>(input.size()));
}

int64_t EstimateTokenCount(idx_t input_bytes) {
	return static_cast<int64_t>((input_bytes + 3) / 4);
}

std::string BuildRequestJson(const std::string &prompt, const std::string &model, const std::string &provider) {
	CompletionOptions options;
	options.model = model;
	options.provider = provider;
	return BuildRequestJson(prompt, options);
}

std::string BuildRequestJson(const std::string &prompt, const CompletionOptions &options) {
	auto config = ResolveProviderConfig(options, false);
	auto payload = RequestPayload(config, prompt, options);
	ValidateCompletionRequestLimits(prompt, payload, options);
	return payload;
}

CompletionResult Complete(const std::string &prompt, const std::string &model, const std::string &provider) {
	CompletionOptions options;
	options.model = model;
	options.provider = provider;
	return Complete(prompt, options);
}

CompletionResult Complete(const std::string &prompt, const CompletionOptions &options,
                          const std::function<void(const CompletionResult &)> &validate_result) {
	if (prompt.empty()) {
		throw InvalidInputException("%s input must not be empty",
		                            options.function_name.empty() ? "ai_complete" : options.function_name);
	}
	auto request_options = RequestOperationOptions(options);
	auto config = ResolveProvider(request_options);
	const bool native = options.function_name == "ai_provider_call" || IsDecisionProtocol(config.protocol);
	auto endpoint = native && !options.api.empty() && options.api != "chat" ? config.base_url : RequestEndpoint(config);
	std::string payload;
	try {
		payload = RequestPayload(config, prompt, request_options);
		if (native) {
			std::string error;
			auto doc = ReadYyjsonDocument(payload, error);
			auto root = duckdb_yyjson::yyjson_doc_get_root(doc.get());
			YyjsonDirectString(root, "model", config.model);
			for (auto field : {"max_tokens", "max_completion_tokens", "max_output_tokens"}) {
				int64_t limit;
				if (YyjsonDirectInteger(root, field, limit) && limit > 0) {
					request_options.has_max_tokens = true;
					request_options.max_tokens = std::max(request_options.max_tokens, limit);
				}
			}
			if (request_options.max_tokens > MAX_TOKEN_LIMIT_PER_MINUTE) {
				throw InvalidInputException("Native output token limit is too large");
			}
		}
		ValidateCompletionRequestLimits(prompt, payload, request_options);
		EnforceAllowedHost(endpoint, request_options);
	} catch (std::exception &ex) {
		RecordFailedUsageEvent(config, prompt, request_options, 0, UsageErrorMessage(ex), 0);
		throw;
	}
	HttpResponse response;
	std::string cache_key;
	int64_t retries = 0;
	try {
		response = FetchProviderResponse("completion", config, endpoint, payload, request_options,
		                                 EstimatedCompletionTokens(prompt, request_options), cache_key, retries);
	} catch (InterruptException &) {
		// Query cancellation is not a provider failure; keep it out of usage error events.
		throw;
	} catch (std::exception &ex) {
		RecordFailedUsageEvent(config, prompt, request_options, 0, UsageErrorMessage(ex), retries);
		throw;
	}
	if (response.status < 200 || response.status >= 300) {
		auto error = ProviderErrorDetail(config, response);
		RecordFailedUsageEvent(config, prompt, request_options, response.status, error, response.retries);
		throw IOException("%s", error);
	}
	CompletionResult result;
	bool parsed = false;
	try {
		result = ParseCompletionResult(config, response, native);
		parsed = true;
		RequireCompleteAnswer(result, native);
		if (validate_result) {
			validate_result(result);
		}
	} catch (std::exception &ex) {
		if (!cache_key.empty()) {
			// Do not keep responses that cannot be parsed (for example truncated output); a
			// poisoned entry would fail every later cache hit until ai_clear_cache().
			RemoveCachedResponse(RuntimeState(request_options), cache_key, response.cache_id);
		}
		if (parsed) {
			// The provider answered and charged for it, so keep its token counts on the error event.
			RecordUsageEvent(config, prompt, result, request_options, UsageErrorMessage(ex).c_str());
		} else {
			RecordFailedUsageEvent(config, prompt, request_options, response.status, UsageErrorMessage(ex),
			                       response.retries);
		}
		throw;
	}
	RecordUsageEvent(config, prompt, result, request_options);
	MaybePostUsageLog(config, prompt, result, request_options);
	return result;
}

CompletionResult Redact(const std::string &text, const CompletionOptions &options) {
	if (text.empty()) {
		throw InvalidInputException("ai_redact text must not be empty");
	}
	auto request_options = RequestOperationOptions(options);
	auto config = ResolveProvider(request_options);
	if (config.protocol != "privacy_filter") {
		throw InvalidInputException("AI provider \"%s\" does not support dedicated Privacy Filter redaction.",
		                            config.provider);
	}
	auto endpoint = RequestEndpoint(config);
	std::string payload;
	try {
		payload = RequestPayload(config, text, request_options);
		ValidateCompletionRequestLimits(text, payload, request_options);
		EnforceAllowedHost(endpoint, request_options);
	} catch (std::exception &ex) {
		RecordFailedUsageEvent(config, text, request_options, 0, UsageErrorMessage(ex), 0);
		throw;
	}
	HttpResponse response;
	std::string cache_key;
	int64_t retries = 0;
	try {
		response = FetchProviderResponse("redaction", config, endpoint, payload, request_options,
		                                 EstimateTokenCount(text), cache_key, retries);
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &ex) {
		RecordFailedUsageEvent(config, text, request_options, 0, UsageErrorMessage(ex), retries);
		throw;
	}
	if (response.status < 200 || response.status >= 300) {
		auto error = ProviderErrorDetail(config, response);
		RecordFailedUsageEvent(config, text, request_options, response.status, error, response.retries);
		throw IOException("%s", error);
	}
	CompletionResult result;
	bool parsed = false;
	try {
		result = ParseCompletionResult(config, response);
		parsed = true;
		RequireCompleteAnswer(result, false);
	} catch (std::exception &ex) {
		if (!cache_key.empty()) {
			RemoveCachedResponse(RuntimeState(request_options), cache_key, response.cache_id);
		}
		if (parsed) {
			RecordUsageEvent(config, text, result, request_options, UsageErrorMessage(ex).c_str());
		} else {
			RecordFailedUsageEvent(config, text, request_options, response.status, UsageErrorMessage(ex),
			                       response.retries);
		}
		throw;
	}
	RecordUsageEvent(config, text, result, request_options);
	MaybePostUsageLog(config, text, result, request_options);
	return result;
}

std::string BuildEmbeddingRequestJson(const std::string &input, const std::string &model, const std::string &provider) {
	CompletionOptions options;
	options.model = model;
	options.provider = provider;
	return BuildEmbeddingRequestJson(input, options);
}

std::string BuildEmbeddingRequestJson(const std::string &input, const CompletionOptions &options) {
	auto config = ResolveEmbeddingProviderConfig(options, false);
	auto payload = EmbeddingPayload(config, input);
	ValidateEmbeddingInputLimits(input, payload.size(), GetProviderCapabilities(options, true));
	return payload;
}

EmbeddingResult Embed(const std::string &input, const std::string &model, const std::string &provider) {
	CompletionOptions options;
	options.model = model;
	options.provider = provider;
	return Embed(input, options);
}

EmbeddingResult Embed(const std::string &input, const CompletionOptions &options) {
	if (input.empty()) {
		throw InvalidInputException("ai_embed input must not be empty");
	}
	auto request_options = RequestOperationOptions(options);
	auto config = ResolveEmbeddingProviderConfig(request_options, true);
	auto capabilities = GetProviderCapabilities(request_options, true);
	auto payload = EmbeddingPayload(config, input);
	try {
		ValidateEmbeddingInputLimits(input, payload.size(), capabilities);
	} catch (std::exception &ex) {
		RecordFailedEmbeddingUsageEvent(config, input, request_options, 0, UsageErrorMessage(ex), 0);
		throw;
	}
	auto endpoint = EmbeddingEndpoint(config);
	EnforceAllowedHost(endpoint, request_options);
	HttpResponse response;
	std::string cache_key;
	int64_t retries = 0;
	try {
		response = FetchProviderResponse("embedding", config, endpoint, payload, request_options,
		                                 ProfileTokenEstimate(input, capabilities.token_estimate_multiplier), cache_key,
		                                 retries, capabilities.embedding_dimensions);
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &ex) {
		RecordFailedEmbeddingUsageEvent(config, input, request_options, 0, UsageErrorMessage(ex), retries);
		throw;
	}
	if (response.status < 200 || response.status >= 300) {
		auto error = ProviderErrorDetail(config, response);
		RecordFailedEmbeddingUsageEvent(config, input, request_options, response.status, error, response.retries);
		throw IOException("%s", error);
	}
	auto result = ParseValidatedEmbeddingResult(config, input, response, request_options, capabilities, cache_key);
	RecordEmbeddingUsageEvent(config, input, result, request_options);
	MaybePostEmbeddingLog(config, input, result, request_options);
	return result;
}

std::vector<EmbeddingResult> EmbedMany(const std::vector<std::string> &inputs, const CompletionOptions &options,
                                       const TaskRunner &run_tasks, EmbeddingErrorMode mode) {
	if (inputs.empty()) {
		return {};
	}
	std::vector<EmbeddingResult> results(inputs.size());
	if (inputs.size() == 1) {
		try {
			results[0] = Embed(inputs[0], options);
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &ex) {
			if (mode == EmbeddingErrorMode::THROW) {
				throw;
			}
			results[0].error = UsageErrorMessage(ex);
		}
		return results;
	}
	auto config = ResolveEmbeddingProviderConfig(options, true);
	auto endpoint = EmbeddingEndpoint(config);
	EnforceAllowedHost(endpoint, options);
	auto capabilities = GetProviderCapabilities(options, true);
	auto cache_enabled = ResponseCacheEnabled(options);
	auto &runtime_state = RuntimeState(options);
	// The empty string and empty array envelopes have the same length.
	auto payload_prefix = EmbeddingPayloadPrefix(config);
	auto envelope_bytes = NumericCast<int64_t>(payload_prefix.size()) + 3;
	struct PendingInput {
		idx_t row;
		int64_t tokens;
		int64_t bytes;
	};
	std::vector<PendingInput> pending;
	pending.reserve(inputs.size());
	// Resolve the common provider fields and credential fingerprint once per option group.
	auto cache_prefix = cache_enabled
	                        ? ResponseCacheKeyPrefix("embedding", config, endpoint, options) + payload_prefix + "\""
	                        : std::string();
	std::vector<std::optional<ResponseLookup>> lookups(cache_enabled ? inputs.size() : 0);
	auto lookup_for = [&](idx_t row) -> ResponseLookup & {
		auto &lookup = lookups[row];
		if (!lookup) {
			throw InternalException("Missing embedding cache lookup");
		}
		return *lookup;
	};
	std::vector<idx_t> waiters;
	std::unordered_map<std::string_view, idx_t> first_rows;
	if (cache_enabled) {
		first_rows.reserve(inputs.size());
	}
	std::vector<std::pair<idx_t, idx_t>> duplicates;
	auto read_hit = [&](idx_t i, const HttpResponse &cached) {
		auto cache_options = ChildOperationOptions(options);
		try {
			if (cached.status < 200 || cached.status >= 300) {
				auto error = ProviderErrorDetail(config, cached);
				RecordFailedEmbeddingUsageEvent(config, inputs[i], cache_options, cached.status, error, 0);
				throw IOException("%s", error);
			}
			results[i] = ParseValidatedEmbeddingResult(config, inputs[i], cached, cache_options, capabilities,
			                                           lookup_for(i).key);
			RecordEmbeddingUsageEvent(config, inputs[i], results[i], cache_options);
			MaybePostEmbeddingLog(config, inputs[i], results[i], cache_options);
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &ex) {
			if (mode == EmbeddingErrorMode::THROW) {
				throw;
			}
			results[i].error = UsageErrorMessage(ex);
		}
	};
	for (idx_t i = 0; i < inputs.size(); i++) {
		auto &input = inputs[i];
		if (cache_enabled) {
			auto inserted = first_rows.emplace(input, i);
			if (!inserted.second) {
				duplicates.emplace_back(i, inserted.first->second);
				continue;
			}
		}
		auto escaped = JsonEscape(input);
		try {
			if (input.empty()) {
				throw InvalidInputException("ai_embed input must not be empty");
			}
			ValidateEmbeddingInputLimits(input, envelope_bytes + escaped.size(), capabilities);
		} catch (InvalidInputException &ex) {
			auto error = UsageErrorMessage(ex);
			RecordFailedEmbeddingUsageEvent(config, input, options, 0, error, 0);
			if (mode == EmbeddingErrorMode::THROW) {
				throw;
			}
			results[i].error = std::move(error);
			continue;
		}
		if (cache_enabled) {
			auto &lookup = lookups[i].emplace(runtime_state);
			HttpResponse cached;
			if (lookup.Begin(cache_prefix + escaped + "\"}", options, cached, capabilities.embedding_dimensions)) {
				read_hit(i, cached);
				continue;
			}
			if (!lookup.owner) {
				waiters.push_back(i);
				continue;
			}
		}
		pending.push_back({i, ProfileTokenEstimate(input, capabilities.token_estimate_multiplier),
		                   NumericCast<int64_t>(escaped.size()) + 2});
	}

	RecordDeduplicatedInputs(options, duplicates.size());
	std::vector<std::pair<idx_t, idx_t>> batches;
	for (idx_t start = 0; start < pending.size();) {
		auto end = start;
		int64_t tokens = 0;
		auto bytes = envelope_bytes;
		while (end < pending.size()) {
			auto &item = pending[end];
			auto next_bytes = bytes + item.bytes + (end > start ? 1 : 0);
			if (end > start &&
			    (NumericCast<int64_t>(end - start) >= capabilities.max_batch_inputs ||
			     tokens + item.tokens > capabilities.max_batch_tokens || next_bytes > capabilities.max_request_bytes)) {
				break;
			}
			tokens += item.tokens;
			bytes = next_bytes;
			end++;
		}
		batches.emplace_back(start, end);
		start = end;
	}

	// Each leaf owns a disjoint range, including after a 413 split. Write through to the
	// original rows so one failed request cannot discard a successful sibling or cache hit.
	std::function<void(idx_t, idx_t)> execute_batch;
	execute_batch = [&](idx_t begin, idx_t end) {
		auto batch_options = ChildOperationOptions(options);
		try {
			if (end - begin == 1 && !cache_enabled) {
				auto row = pending[begin].row;
				results[row] = Embed(inputs[row], batch_options);
				return;
			}
			std::vector<std::string> batch_inputs;
			batch_inputs.reserve(end - begin);
			for (auto i = begin; i < end; i++) {
				batch_inputs.push_back(inputs[pending[i].row]);
			}
			auto batch_results = EmbedBatchRequest(config, endpoint, batch_inputs, batch_options);
			for (auto i = begin; i < end; i++) {
				auto row = pending[i].row;
				auto &result = batch_results[i - begin];
				if (cache_enabled) {
					HttpResponse entry(SerializeEmbeddingCacheBody(config, result), result.http_status, 0, -1);
					lookup_for(row).Publish(entry, options);
				}
				results[row] = std::move(result);
			}
		} catch (EmbeddingBatchTooLargeException &) {
			auto middle = begin + (end - begin) / 2;
			execute_batch(begin, middle);
			execute_batch(middle, end);
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &ex) {
			auto error = UsageErrorMessage(ex);
			for (auto i = begin; i < end; i++) {
				auto row = pending[i].row;
				if (cache_enabled) {
					lookup_for(row).Fail(error);
				}
				results[row].error = error;
			}
			if (mode == EmbeddingErrorMode::THROW) {
				throw;
			}
		}
	};
	auto run_batch = [&](idx_t index) {
		execute_batch(batches[index].first, batches[index].second);
	};
	if (run_tasks && batches.size() > 1) {
		run_tasks(batches.size(), run_batch);
	} else {
		for (idx_t i = 0; i < batches.size(); i++) {
			run_batch(i);
		}
	}
	// Complete every owned input before waiting. Two chunks can overlap in opposite orders.
	for (auto row : waiters) {
		HttpResponse cached;
		try {
			cached = lookup_for(row).Wait(options);
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &ex) {
			results[row].error = UsageErrorMessage(ex);
			RecordFailedEmbeddingUsageEvent(config, inputs[row], options, 0, results[row].error, 0);
			if (mode == EmbeddingErrorMode::THROW) {
				throw;
			}
			continue;
		}
		read_hit(row, cached);
	}
	for (auto &duplicate : duplicates) {
		auto row = duplicate.first;
		auto &first = results[duplicate.second];
		auto &copy = results[row];
		if (!first.error.empty()) {
			copy.error = first.error;
			RecordFailedEmbeddingUsageEvent(config, inputs[row], options, 0, copy.error, 0);
			continue;
		}
		copy.values = first.values;
		copy.http_status = first.http_status;
		copy.prompt_tokens = copy.total_tokens = copy.elapsed_ms = copy.retries = 0;
		copy.cache_hit = true;
		auto replay = options;
		replay.operation_id.clear();
		RecordEmbeddingUsageEvent(config, inputs[row], copy, replay);
		try {
			MaybePostEmbeddingLog(config, inputs[row], copy, replay);
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &ex) {
			if (mode == EmbeddingErrorMode::THROW) {
				throw;
			}
			copy.error = UsageErrorMessage(ex);
		}
	}
	return results;
}

void RecordEmbeddingCacheHit(const std::string &input, int64_t dimensions, const CompletionOptions &options) {
	auto config = ResolveEmbeddingProviderConfig(options, false);
	EmbeddingResult result;
	result.http_status = 200;
	result.prompt_tokens = 0;
	result.total_tokens = 0;
	result.elapsed_ms = 0;
	result.retries = 0;
	result.cache_hit = true;
	auto cache_options = options;
	cache_options.operation_id.clear();
	if (cache_options.parent_operation_id.empty()) {
		cache_options.parent_operation_id = cache_options.query_id;
	}
	RecordEmbeddingUsageEvent(config, input, result, cache_options, MaxValue<int64_t>(0, dimensions));
}

namespace {

void CheckRemoteID(const std::string &id) {
	if (id.empty() || id.size() > 256 ||
	    id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos) {
		throw InvalidInputException("Expected a valid provider batch or file ID");
	}
}

//! Use the normal credential-origin and egress checks. Never follow a URL from a job response.
std::string BatchRequest(const CompletionOptions &options, const std::string &path, const std::string &body = "",
                         const std::string &multipart = "") {
	auto config = ResolveProvider(options);
	if (config.provider != "openai" || config.base_url.find_first_of("?#") != std::string::npos) {
		throw InvalidInputException("Batch jobs require the OpenAI API base URL");
	}
	auto url = config.base_url + path;
	EnforceAllowedHost(url, options);
	auto headers = RequestHeaders(config, url, options);
	if (!multipart.empty()) {
		headers[0] = "Content-Type: multipart/form-data; boundary=" + multipart;
	}
	if (!body.empty() && BudgetLimit(options.client_context) >= 0) {
		throw InvalidInputException("Asynchronous submission is disabled under duckdb_ai_budget_usd");
	}
	auto limits = QueryRequestLimits::Get(options.client_context);
	ProviderRequestGuard guard(options, 0, limits.get());
	auto timeout = TimeoutSeconds(options);
	{
		auto &state = RuntimeState(options);
		std::lock_guard<std::mutex> lock(state.usage_mutex);
		state.usage_totals.request_attempts++;
	}
	auto response = HttpPost(url, body, headers, timeout, false, 0, 0, options.client_context,
	                         ConnectTimeoutSeconds(options, timeout), body.empty());
	if (response.status < 200 || response.status >= 300) {
		throw IOException("%s", ProviderErrorDetail(config, response));
	}
	return response.body;
}

YyjsonDocPtr ReadBatchObject(const std::string &body) {
	std::string error;
	auto doc = ReadYyjsonDocument(body, error);
	if (!doc || !duckdb_yyjson::yyjson_is_obj(duckdb_yyjson::yyjson_doc_get_root(doc.get()))) {
		throw IOException("Invalid batch response object");
	}
	return doc;
}

} // namespace

std::string UploadBatch(const CompletionOptions &options, const std::string &jsonl) {
	// All user text has already been JSON escaped. It cannot introduce CRLF delimiters.
	const std::string boundary = "DuckDB-AI-Batch-JSONL";
	auto body = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"purpose\"\r\n\r\nbatch\r\n--" + boundary +
	            "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"batch.jsonl\"\r\nContent-Type: "
	            "application/jsonl\r\n\r\n" +
	            jsonl + "\r\n--" + boundary + "--\r\n";
	auto doc = ReadBatchObject(BatchRequest(options, "/files", body, boundary));
	std::string id;
	YyjsonDirectString(duckdb_yyjson::yyjson_doc_get_root(doc.get()), "id", id);
	CheckRemoteID(id);
	return id;
}

std::string FindBatch(const CompletionOptions &options, const std::string &file_id) {
	// Recovery after an ambiguous create. Only accept one match on the recent page.
	// Never guess from model, timestamps or ordering, and never retry creation here.
	CheckRemoteID(file_id);
	auto doc = ReadBatchObject(BatchRequest(options, "/batches?limit=100"));
	auto data = YyjsonObjectGet(duckdb_yyjson::yyjson_doc_get_root(doc.get()), "data");
	size_t index, count;
	duckdb_yyjson::yyjson_val *item;
	std::string match;
	yyjson_arr_foreach(data, index, count, item) {
		std::string input_file;
		if (YyjsonDirectString(item, "input_file_id", input_file) && input_file == file_id) {
			if (!match.empty()) {
				throw IOException(
				    "Multiple jobs use this input file. Specify remote_id after checking provider status");
			}
			YyjsonDirectString(item, "id", match);
			CheckRemoteID(match);
		}
	}
	if (match.empty()) {
		throw IOException("No recent batch matches this input file. Check provider status before supplying remote_id");
	}
	return match;
}

BatchState OpenBatch(const CompletionOptions &options, const std::string &file_id, bool embedding,
                     const std::string &id) {
	CheckRemoteID(file_id);
	std::string endpoint = embedding ? "/v1/embeddings" : "/v1/chat/completions";
	std::string response;
	if (id.empty()) {
		response = BatchRequest(options, "/batches",
		                        "{\"input_file_id\":\"" + file_id + "\",\"endpoint\":\"" + endpoint +
		                            "\",\"completion_window\":\"24h\"}");
	} else {
		CheckRemoteID(id);
		response = BatchRequest(options, "/batches/" + id);
	}
	auto doc = ReadBatchObject(response);
	auto root = duckdb_yyjson::yyjson_doc_get_root(doc.get());
	BatchState batch;
	std::string remote_file, remote_endpoint;
	YyjsonDirectString(root, "id", batch.id);
	CheckRemoteID(batch.id);
	if ((!id.empty() && id != batch.id) || !YyjsonDirectString(root, "status", batch.status) || batch.status.empty() ||
	    !YyjsonDirectString(root, "input_file_id", remote_file) || remote_file != file_id ||
	    !YyjsonDirectString(root, "endpoint", remote_endpoint) || remote_endpoint != endpoint) {
		throw IOException("Batch does not match the saved job, input file or endpoint");
	}
	auto read_file = [&](const char *name, std::string &target) {
		auto value = YyjsonObjectGet(root, name);
		if (value && !duckdb_yyjson::yyjson_is_null(value)) {
			YyjsonDirectString(root, name, target);
			CheckRemoteID(target);
		}
	};
	read_file("output_file_id", batch.output_file);
	read_file("error_file_id", batch.error_file);
	return batch;
}

std::vector<BatchAnswer> DownloadBatch(const CompletionOptions &options, const BatchState &batch, bool embedding) {
	auto config = ResolveProvider(options);
	std::vector<BatchAnswer> answers;
	for (auto file : {&batch.output_file, &batch.error_file}) {
		if (file->empty()) {
			continue;
		}
		CheckRemoteID(*file);
		std::istringstream lines(BatchRequest(options, "/files/" + *file + "/content"));
		std::string line;
		while (std::getline(lines, line)) {
			ThrowIfClientInterrupted(options.client_context);
			if (line.empty() || line == "\r") {
				continue;
			}
			auto doc = ReadBatchObject(line);
			auto root = duckdb_yyjson::yyjson_doc_get_root(doc.get());
			BatchAnswer answer;
			if (!YyjsonDirectString(root, "custom_id", answer.id) || answer.id.empty()) {
				throw IOException("Batch result has no custom_id");
			}
			auto response = YyjsonObjectGet(root, "response");
			auto body = YyjsonObjectGet(response, "body");
			auto error = YyjsonObjectGet(root, "error");
			auto status = YyjsonIntegerOrMissing(response, "status_code");
			if ((error && !duckdb_yyjson::yyjson_is_null(error)) || status < 200 || status >= 300) {
				if (!YyjsonDirectString(error, "message", answer.error)) {
					YyjsonDirectString(YyjsonObjectGet(body, "error"), "message", answer.error);
				}
				answer.error = answer.error.empty() ? "Batch item failed" : ErrorBodySnippet(config, answer.error);
			} else if (!duckdb_yyjson::yyjson_is_obj(body)) {
				throw IOException("Batch result has no response body");
			} else {
				if (embedding) {
					auto vectors = ParseEmbeddingArrays(config, body, 1);
					if (vectors.size() != 1 || vectors.front().empty()) {
						throw IOException("Invalid batch embedding");
					}
					answer.embedding = std::move(vectors.front());
				} else {
					auto choice = YyjsonArrayGet(YyjsonObjectGet(body, "choices"), 0);
					std::string finish;
					YyjsonDirectString(choice, "finish_reason", finish);
					if ((!finish.empty() && finish != "stop") ||
					    !YyjsonDirectString(YyjsonObjectGet(choice, "message"), "content", answer.value) ||
					    answer.value.empty()) {
						answer.error = "Missing or incomplete batch completion";
					}
				}
			}
			answers.push_back(std::move(answer));
		}
	}
	return answers;
}

std::string ControlPlaneRequest(const std::string &path, const std::string &payload, const CompletionOptions &options) {
	auto base_url = TrimTrailingSlash(GetEnv("DUCKDB_AI_CONTROL_PLANE_URL"));
	if (base_url.empty()) {
		throw InvalidInputException("DUCKDB_AI_CONTROL_PLANE_URL is required for this operation");
	}
	if (path.empty() || path.front() != '/') {
		throw InvalidInputException("AI control-plane request path must start with /");
	}
	auto endpoint = base_url + path;
	EnforceAllowedHost(endpoint, options);
	std::vector<std::string> headers {"Content-Type: application/json"};
	auto token = GetEnv("DUCKDB_AI_CONTROL_PLANE_TOKEN");
	if (!token.empty()) {
		headers.push_back("Authorization: Bearer " + token);
	}
	auto response = HttpPost(endpoint, payload, headers, TimeoutSeconds(options), false, RetryCount(options),
	                         RetryBackoffMs(options), options.client_context);
	if (response.status < 200 || response.status >= 300) {
		throw IOException("AI control plane returned HTTP %ld: %s", response.status, RedactValue(response.body, token));
	}
	std::string error;
	if (!ValidateJsonDocumentInternal(response.body, error)) {
		throw IOException("AI control plane returned invalid JSON: %s", error);
	}
	return response.body;
}

void InitializeProviderRuntime() {
	EnsureCurlGlobalInit();
}

void AttachProviderRuntimeState(CompletionOptions &options, ClientContext &context) {
	options.client_context = &context;
	options.runtime_state = &RuntimeState(context);
}

int64_t EffectiveMaxConcurrentRequests(const CompletionOptions &options) {
	return MaxConcurrentRequests(options);
}

namespace {

std::vector<UsageEvent> SnapshotUsageEvents(ProviderRuntimeState &state) {
	std::lock_guard<std::mutex> lock(state.usage_mutex);
	return {state.usage_events.begin(), state.usage_events.end()};
}

UsageBufferStats SnapshotUsageStats(ProviderRuntimeState &state) {
	std::unique_lock<std::mutex> usage_lock(state.usage_mutex, std::defer_lock);
	std::unique_lock<std::mutex> log_lock(state.usage_log_mutex, std::defer_lock);
	std::lock(usage_lock, log_lock);
	return {state.usage_events.size(), state.dropped_usage_events, state.usage_log_queue.size(),
	        state.dropped_usage_log_events};
}

void ResetUsageEvents(ProviderRuntimeState &state) {
	std::lock_guard<std::mutex> lock(state.usage_mutex);
	state.usage_events.clear();
	state.dropped_usage_events = 0;
	state.usage_totals = UsageTotals {};
}

void ResetResponseCache(ProviderRuntimeState &state) {
	std::lock_guard<std::mutex> lock(state.response_cache_mutex);
	state.response_cache.clear();
	state.response_cache_order.clear();
	state.response_cache_pending.clear();
	state.cache_stats = ResponseCacheStats {};
	state.response_cache_bytes = 0;
}

} // namespace

std::vector<UsageEvent> UsageEvents() {
	return SnapshotUsageEvents(FallbackRuntimeState());
}

std::vector<UsageEvent> UsageEvents(ClientContext &context) {
	return SnapshotUsageEvents(RuntimeState(context));
}

UsageBufferStats UsageStats() {
	return SnapshotUsageStats(FallbackRuntimeState());
}

UsageBufferStats UsageStats(ClientContext &context) {
	return SnapshotUsageStats(RuntimeState(context));
}

SpendStats GetSpendStats(ClientContext &context) {
	auto limit = BudgetLimit(&context);
	auto &runtime = RuntimeState(context);
	std::lock_guard<std::mutex> lock(runtime.spend_mutex);
	auto result = runtime.spend;
	result.limit_usd = limit;
	return result;
}

UsageTotals GetUsageTotals(ClientContext &context) {
	auto &runtime = RuntimeState(context);
	std::lock_guard<std::mutex> lock(runtime.usage_mutex);
	return runtime.usage_totals;
}

void ClearUsageEvents() {
	ResetUsageEvents(FallbackRuntimeState());
}

void ClearUsageEvents(ClientContext &context) {
	ResetUsageEvents(RuntimeState(context));
}

ResponseCacheStats GetResponseCacheStats(ClientContext &context) {
	auto &state = RuntimeState(context);
	std::lock_guard<std::mutex> lock(state.response_cache_mutex);
	auto stats = state.cache_stats;
	stats.entries = state.response_cache.size();
	stats.bytes = state.response_cache_bytes;
	stats.max_bytes = DEFAULT_MAX_RESPONSE_CACHE_BYTES;
	stats.in_flight = state.response_cache_pending.size();
	return stats;
}

void RecordDeduplicatedInputs(const CompletionOptions &options, idx_t count) {
	if (count) {
		auto &state = RuntimeState(options);
		std::lock_guard<std::mutex> lock(state.response_cache_mutex);
		state.cache_stats.deduplicated_inputs += count;
	}
}

void ClearResponseCache() {
	ResetResponseCache(FallbackRuntimeState());
}

void ClearResponseCache(ClientContext &context) {
	ResetResponseCache(RuntimeState(context));
}

std::vector<ModelPrice> ModelPrices() {
	auto prices = BuiltinModelPrices();
	for (auto &price : prices) {
		ApplyCurrentModelPrice(price);
	}
	return prices;
}

std::vector<CatalogModel> ModelCatalog() {
	std::vector<CatalogModel> models;
	for (auto &price : ModelPrices()) {
		if (price.decision) {
			price.operation = "decision";
		}
		models.push_back({std::move(price), false});
	}
	// Add defaults even if the provider publishes no comparable per-token rate.
	auto add_default = [&](const std::string &provider, const std::string &model, const std::string &task) {
		if (model.empty()) {
			return;
		}
		for (auto &item : models) {
			if (item.price.provider == provider && item.price.model == model && item.price.operation == task) {
				item.is_default = true;
				return;
			}
		}
		models.push_back({{provider, model, task, -1, -1, "", "", ""}, true});
	};
	for (auto model : {"autotrust-jev", "clef", "clef-flash", "d1", "d1-omni", "d3", "kev", "laya", "nimble",
	                   "nimble-v3", "pplx-decider", "pplx-decider-flash", "strands-decider", "tev1", "tev1:0.8b"}) {
		models.push_back({{"ollama", model, "decision", -1, -1, std::string("https://ollama.com/library/") + model,
		                   "Ollama library", "2026-12-12", true},
		                  false});
	}
	// IDs with no verified comparable price are discoverable without implying a zero rate.
	for (auto model : {"embed-v5.0-pro", "embed-v5.0-fast"}) {
		models.push_back(
		    {{"cohere", model, "embedding", -1, -1, "https://docs.cohere.com/docs/models", "", "2026-12-12"}, false});
	}
	models.push_back({{"moonshot", "kimi-k3.1-pro", "completion", -1, -1, "https://platform.kimi.ai/docs/pricing/chat",
	                   "", "2026-12-12"},
	                  false});
	for (auto &spec : ProviderCatalog()) {
		std::string provider = spec.provider;
		if (provider != "typesafe") {
			add_default(provider, spec.default_model, provider == "openai_privacy_filter" ? "redaction" : "completion");
		}
		add_default(provider, spec.embedding_model, "embedding");
		add_default(provider, DefaultDecisionModel(provider), "decision");
	}
	return models;
}

void RecordLocalUsageEvent(ClientContext *context, const std::string &event_name, int64_t input_chars,
                           int64_t response_chars) {
	UsageEvent event;
	event.created_at = CurrentTimestamp();
	event.event = event_name;
	event.function_name = event_name;
	event.query_id = "";
	event.operation_id = "local:op:" + std::to_string(next_operation_id.fetch_add(1));
	event.parent_operation_id = "";
	event.provider = "local";
	event.protocol = "duckdb";
	event.model = "";
	event.prompt_chars = input_chars;
	event.response_chars = response_chars;
	event.input_chars = input_chars;
	event.dimensions = -1;
	event.prompt_tokens = -1;
	event.completion_tokens = -1;
	event.total_tokens = -1;
	event.cached_prompt_tokens = -1;
	event.cache_creation_prompt_tokens = -1;
	event.elapsed_ms = 0;
	event.retries = 0;
	event.http_status = 0;
	event.cache_hit = false;
	event.status = "ok";
	event.error = "";
	event.estimated_cost_usd = -1;
	auto &state = context ? RuntimeState(*context) : FallbackRuntimeState();
	PushUsageEvent(state, std::move(event));
}

void RecordLocalUsageEvent(const std::string &event_name, int64_t input_chars, int64_t response_chars) {
	RecordLocalUsageEvent(nullptr, event_name, input_chars, response_chars);
}

bool ValidateJsonDocument(const std::string &input, std::string &error) {
	return ValidateJsonDocumentInternal(input, error);
}

bool ExtractJsonSchemaProperties(const std::string &schema, std::vector<JsonSchemaProperty> &properties,
                                 std::string &error) {
	JsonValue schema_value;
	if (!ParseJsonValueDocument(schema, schema_value, error)) {
		error = "schema is not valid JSON: " + error;
		return false;
	}
	if (schema_value.type != JsonValueType::OBJECT) {
		error = "schema must be a JSON object";
		return false;
	}
	auto &root_schema = *ResolveSchemaNode(schema_value, &schema_value);
	auto root_type = ObjectField(root_schema, "type");
	JsonValue object_value;
	object_value.type = JsonValueType::OBJECT;
	if (root_type && !SchemaTypeAllows(*root_type, object_value)) {
		error = "schema root type must allow object";
		return false;
	}
	auto properties_schema = ObjectField(root_schema, "properties");
	if (!properties_schema || properties_schema->type != JsonValueType::OBJECT ||
	    properties_schema->object_value.empty()) {
		error = "schema must define at least one top-level object property";
		return false;
	}
	SchemaExpansion expansion;
	ExtractSchemaPropertyList(schema_value, root_schema, properties, expansion);
	if (expansion.too_large) {
		properties.clear();
		error = "schema expands to more than " + std::to_string(MAX_SCHEMA_COLUMN_PROPERTIES) +
		        " properties; reduce nested \"$ref\" reuse";
		return false;
	}
	return true;
}

JsonExtractedValue ExtractJsonValue(const JsonValue &value) {
	JsonExtractedValue extracted;
	extracted.json_value = JsonValueToJson(value);
	switch (value.type) {
	case JsonValueType::NULL_VALUE:
		extracted.kind = JsonExtractedKind::NULL_VALUE;
		break;
	case JsonValueType::BOOLEAN:
		extracted.kind = JsonExtractedKind::BOOLEAN;
		extracted.boolean_value = value.boolean_value;
		break;
	case JsonValueType::NUMBER:
		extracted.kind = JsonExtractedKind::NUMBER;
		extracted.number_value = value.number_value;
		extracted.number_is_integer = IsJsonInteger(value);
		if (extracted.number_is_integer) {
			extracted.json_value = ExactIntegerText(value);
		}
		break;
	case JsonValueType::STRING:
		extracted.kind = JsonExtractedKind::STRING;
		extracted.string_value = value.string_value;
		break;
	case JsonValueType::ARRAY:
		extracted.kind = JsonExtractedKind::ARRAY;
		for (auto &item : value.array_value) {
			auto child = ExtractJsonValue(item);
			if (item.type == JsonValueType::STRING) {
				extracted.string_array.push_back(item.string_value);
			}
			extracted.array_values.push_back(std::move(child));
		}
		if (extracted.string_array.size() != extracted.array_values.size()) {
			extracted.string_array.clear();
		}
		break;
	case JsonValueType::OBJECT:
		extracted.kind = JsonExtractedKind::OBJECT;
		for (auto &entry : value.object_value) {
			extracted.object_values.emplace_back(entry.first, ExtractJsonValue(entry.second));
		}
		break;
	}
	return extracted;
}

bool ExtractJsonObjectFields(const std::string &input, const std::vector<std::string> &field_names,
                             std::vector<JsonExtractedValue> &values, std::string &error) {
	JsonValue value;
	if (!ParseJsonValueDocument(input, value, error)) {
		return false;
	}
	if (value.type != JsonValueType::OBJECT) {
		error = "expected top-level JSON object";
		return false;
	}
	values.clear();
	values.reserve(field_names.size());
	for (auto &field_name : field_names) {
		JsonExtractedValue extracted;
		auto field = value.object_value.find(field_name);
		if (field == value.object_value.end()) {
			values.push_back(std::move(extracted));
			continue;
		}
		extracted = ExtractJsonValue(field->second);
		values.push_back(std::move(extracted));
	}
	return true;
}

bool ExtractJsonStringArray(const std::string &input, std::vector<std::string> &values, std::string &error) {
	JsonValue value;
	if (!ParseJsonValueDocument(input, value, error)) {
		return false;
	}
	if (value.type != JsonValueType::ARRAY) {
		error = "expected top-level JSON array";
		return false;
	}
	values.clear();
	values.reserve(value.array_value.size());
	for (auto &item : value.array_value) {
		if (item.type != JsonValueType::STRING) {
			error = "expected JSON array entries to be strings";
			values.clear();
			return false;
		}
		values.push_back(item.string_value);
	}
	return true;
}

bool ValidateJsonAgainstSchema(const std::string &input, const std::string &schema, std::string &error) {
	JsonValue value;
	JsonValue schema_value;
	if (!ParseJsonValueDocument(input, value, error)) {
		return false;
	}
	if (!ParseJsonValueDocument(schema, schema_value, error)) {
		error = "schema is not valid JSON: " + error;
		return false;
	}
	if (schema_value.type != JsonValueType::OBJECT) {
		error = "schema must be a JSON object";
		return false;
	}
	SchemaValidationContext context {schema_value, {}, {}};
	auto valid = ValidateJsonValueAgainstSchema(value, schema_value, "$", error, context);
	if (!context.schema_error.empty()) {
		error = context.schema_error;
		return false;
	}
	return valid;
}

} // namespace duckdb_ai
} // namespace duckdb
