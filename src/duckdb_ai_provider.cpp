#include "duckdb/common/error_data.hpp"
#include "duckdb_ai_provider.hpp"
#include "duckdb_ai_evals.hpp"
#include "duckdb_ai_json.hpp"
#include "duckdb_ai_provider_catalog.hpp"
#include "duckdb_ai_response_schema.hpp"
#include "duckdb_ai_tenants.hpp"
#include "duckdb_ai_text.hpp"
#include "duckdb_ai_yyjson.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/operator/double_cast_operator.hpp"
#include "duckdb/common/thread_annotation/thread_annotation.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/storage/object_cache.hpp"
#include "utf8proc_wrapper.hpp"
#include "fmt/format.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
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
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#ifndef _WIN32
#include <unistd.h>
#endif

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
	//! False if the provider says that another attempt would fail, too
	bool should_retry = true;
	int64_t retries;
	bool cache_hit;
	//! Where a redirect points
	std::string location;
	//! A late validator must not remove a newer response to the same request.
	uint64_t cache_id = 0;
};

struct CachedHttpResponse {
	HttpResponse response;
	std::chrono::steady_clock::time_point created_at;
	//! Position in ProviderRuntimeState::response_cache_order for O(1) LRU updates.
	std::list<std::string>::iterator order_entry;
};

//! A request that other calls wait for. When it is done with neither a response nor an error, its owner stopped for a
//! reason of its own, such as a cancelled query, and a waiter sends the request instead.
struct PendingHttpResponse {
	std::condition_variable cv;
	bool done = false;
	bool has_waiters = false;
	HttpResponse response;
	std::string error;
	//! The timeout_seconds that ended the request, or 0. A waiter with a longer limit sends the request itself.
	long timed_out_after = 0;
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

struct TenantRequests {
	uint64_t total = 0;
	int64_t active = 0;
};

//! Consecutive outages of one model. Only calls that have a fallback read and update it.
struct ModelHealth {
	int64_t failures = 0;
	std::chrono::steady_clock::time_point retry_at;
};

struct ProviderRuntimeState;
void StopUsageLogWorkers(ProviderRuntimeState &state);

const size_t MAX_USAGE_EVENTS = 1024;
const size_t MAX_USAGE_LOG_QUEUE = 4096;
//! A collector on another server takes about as long as a fast model, so one worker falls behind.
const size_t MAX_USAGE_LOG_WORKERS = 8;
//! How long a database that closes waits for the usage logs in the queue.
constexpr std::chrono::seconds USAGE_LOG_CLOSE_TIMEOUT {5};
//! Bound untrusted provider and telemetry responses before appending them to an
//! in-memory string. This still accommodates large batched embedding responses.
constexpr size_t DEFAULT_MAX_HTTP_RESPONSE_BYTES = 64ULL * 1024ULL * 1024ULL;
constexpr size_t MAX_HTTP_RESPONSE_BYTES_LIMIT = 1024ULL * 1024ULL * 1024ULL;
constexpr int64_t MAX_TOKEN_LIMIT_PER_MINUTE = 10000000000LL;
constexpr int64_t MAX_PROVIDER_CHUNK_WORKERS = 64;
constexpr int64_t MAX_DEADLINE_MS = 86400000;
constexpr int64_t DEFAULT_COMPLETION_OUTPUT_TOKEN_ESTIMATE = 512;
std::once_flag curl_global_init_once;        // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
std::atomic<uint64_t> next_operation_id {1}; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)
// The byte limit bounds memory. A low entry count only makes the rerun of a larger table miss every row, because each
// entry is evicted shortly before it is needed again.
const size_t DEFAULT_MAX_RESPONSE_CACHE_ENTRIES = 100000;
constexpr size_t DEFAULT_MAX_RESPONSE_CACHE_BYTES = 64ULL * 1024ULL * 1024ULL;

class ProviderRequestGuard;

//! A query with requests that wait for a free slot or for a rate limit.
struct WaitingQuery {
	idx_t requests = 0;
	//! The query with the lowest number sends the next request.
	uint64_t turn = 0;
};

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
	std::unordered_map<std::string, SpendStats> tenant_spend;

	std::mutex provider_control_mutex;
	std::condition_variable provider_control_cv;
	//! Requests with a max_concurrent_requests limit.
	int64_t active_provider_requests = 0;
	std::list<const ProviderRequestGuard *> waiting_requests;
	std::unordered_map<const void *, WaitingQuery> waiting_queries;
	uint64_t provider_turns = 0;
	bool has_last_provider_request_start = false;
	std::chrono::steady_clock::time_point last_provider_request_start;
	std::deque<std::pair<std::chrono::steady_clock::time_point, int64_t>> provider_token_window;
	int64_t provider_token_window_tokens = 0;
	std::unordered_map<std::string, TenantRequests> tenant_requests;
	std::unordered_map<std::string, ModelHealth> model_health;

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
	std::vector<std::thread> usage_log_workers;
	size_t idle_usage_log_workers = 0;
	size_t running_usage_log_workers = 0;
	std::condition_variable usage_log_workers_done;
	bool usage_log_shutdown = false;
	std::atomic<bool> usage_log_cancelled {false};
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

CompletionOptions RequestOperationOptions(const CompletionOptions &options) {
	auto result = options;
	if (result.operation_id.empty()) {
		if (result.parent_operation_id.empty()) {
			result.parent_operation_id = result.query_id;
		}
		auto prefix = result.query_id.empty() ? std::string("ai") : result.query_id;
		result.operation_id = prefix + ":op:" + std::to_string(next_operation_id.fetch_add(1));
	}
	if (result.has_deadline_ms && result.deadline == std::chrono::steady_clock::time_point::max()) {
		result.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(result.deadline_ms);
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

//! The part of a URL between the scheme and the path: a host and maybe a port.
std::string UrlAuthority(const std::string &url) {
	auto start = url.find("://") + 3;
	auto end = url.find_first_of("/?#", start);
	return url.substr(start, end == std::string::npos ? end : end - start);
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
	auto authority = UrlAuthority(url);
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

//! The port that an authority names, without leading zeros. Empty when it names none.
std::string AuthorityPort(const std::string &authority) {
	auto separator = authority.rfind(':');
	// The colons of an IPv6 address are inside brackets.
	if (separator == std::string::npos || authority.find(']', separator) != std::string::npos) {
		return "";
	}
	auto port = authority.substr(separator + 1);
	auto first_digit = port.find_first_not_of('0');
	return first_digit == std::string::npos ? port.substr(0, 1) : port.substr(first_digit);
}

//! The port that a request to this URL uses.
std::string UrlPort(const std::string &url) {
	auto port = AuthorityPort(UrlAuthority(url));
	if (!port.empty()) {
		return port;
	}
	return LowerAscii(url.substr(0, url.find("://"))) == "https" ? "443" : "80";
}

struct AllowedHost {
	std::string host;
	//! Empty when the entry allows every port.
	std::string port;

	bool Matches(const std::string &url_host, const std::string &url_port) const {
		if (!port.empty() && port != url_port) {
			return false;
		}
		if (host == "*") {
			return true;
		}
		if (host.size() > 2 && host[0] == '*' && host[1] == '.') {
			auto suffix = host.substr(1);
			return url_host.size() > suffix.size() && StringUtil::EndsWith(url_host, suffix);
		}
		return !host.empty() && url_host == host;
	}
};

AllowedHost ParseAllowedHost(const std::string &entry) {
	AllowedHost result;
	auto is_url = entry.find("://") != std::string::npos;
	auto authority = LowerAscii(is_url ? UrlAuthority(entry) : entry.substr(0, entry.find('/')));
	if (is_url) {
		result.host = UrlHost(entry);
	} else if (StringUtil::StartsWith(authority, "[")) {
		result.host = authority.substr(1, authority.find(']') - 1);
	} else if (authority.find(':') != authority.rfind(':')) {
		// An IPv6 address without brackets. None of its colons starts a port.
		result.host = authority;
		return result;
	} else {
		result.host = authority.substr(0, authority.find(':'));
	}
	auto port = AuthorityPort(authority);
	if (port != "*") {
		result.port = port;
	}
	return result;
}

std::vector<AllowedHost> ParseAllowedHosts(const std::string &input) {
	std::vector<AllowedHost> result;
	for (auto &entry : StringUtil::Split(input, ',')) {
		auto trimmed = TrimAscii(entry);
		if (!trimmed.empty()) {
			result.push_back(ParseAllowedHost(trimmed));
		}
	}
	return result;
}

std::string AllowedHosts(const CompletionOptions &options) {
	if (!options.allowed_hosts.empty()) {
		return options.allowed_hosts;
	}
	return GetEnv("DUCKDB_AI_ALLOWED_HOSTS");
}

//! An empty list allows every URL.
bool UrlAllowedByList(const std::string &url, const std::string &allowed_hosts) {
	auto entries = ParseAllowedHosts(allowed_hosts);
	auto host = UrlHost(url);
	auto port = UrlPort(url);
	return entries.empty() || std::any_of(entries.begin(), entries.end(),
	                                      [&](const AllowedHost &entry) { return entry.Matches(host, port); });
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
	if (!UrlAllowedByList(url, AllowedHosts(options))) {
		throw InvalidInputException("AI provider host \"%s\" is not allowed by duckdb_ai_allowed_hosts",
		                            LowerAscii(UrlAuthority(url)));
	}
	// The environment allowlist belongs to whoever started the process. A session can narrow it with
	// duckdb_ai_allowed_hosts but never widen it, so it holds for remote clients of a shared server.
	if (!UrlAllowedByList(url, GetEnv("DUCKDB_AI_ALLOWED_HOSTS"))) {
		throw InvalidInputException(
		    "AI provider host \"%s\" is not allowed by the DUCKDB_AI_ALLOWED_HOSTS environment variable",
		    LowerAscii(UrlAuthority(url)));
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

//! Connections are not shared: libcurl does not support that between threads and crashes. Each worker thread lives long
//! and keeps its own.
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
		    curl_share_setopt(handle, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS) != CURLSHE_OK ||
		    curl_share_setopt(handle, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION) != CURLSHE_OK) {
			curl_share_cleanup(handle);
			handle = nullptr;
			throw IOException("Could not configure libcurl sharing for AI requests");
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
	~CurlEasyHandle() {
		Close();
	}

	CURL *Get() {
		if (handle) {
			curl_easy_reset(handle);
			return handle;
		}
		EnsureCurlGlobalInit();
		handle = curl_easy_init();
		if (!handle) {
			throw IOException("Could not initialize libcurl for AI request");
		}
		return handle;
	}

	void Close() {
		if (handle) {
			curl_easy_cleanup(handle);
			handle = nullptr;
		}
	}

private:
	CURL *handle = nullptr;
};

CurlEasyHandle &ThreadLocalCurl() {
	thread_local CurlEasyHandle handle;
	return handle;
}

//! The environment variable that names the file with the certificate authorities to trust.
std::string CaBundleVariable() {
	return GetEnv("CURL_CA_BUNDLE").empty() ? "SSL_CERT_FILE" : "CURL_CA_BUNDLE";
}

std::string CurlCaBundlePath() {
	auto ca_bundle = GetEnv(CaBundleVariable());
	if (!ca_bundle.empty()) {
		return ca_bundle;
	}

	// The system bundle does not move while the process runs, so probe the disk once instead of per request.
	static const std::string system_ca_bundle = []() -> std::string {
#ifndef _WIN32
		for (auto path : {
		         "/etc/ssl/certs/ca-certificates.crt",                // Debian, Ubuntu, Alpine
		         "/etc/pki/tls/certs/ca-bundle.crt",                  // Fedora, RHEL
		         "/etc/ssl/ca-bundle.pem",                            // openSUSE
		         "/etc/pki/tls/cacert.pem",                           // OpenELEC
		         "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", // CentOS, RHEL
		         "/etc/ssl/cert.pem",                                 // macOS
		     }) {
			std::ifstream ca_bundle_file(path);
			if (ca_bundle_file.good()) {
				return path;
			}
		}
#endif
		return "";
	}();
	return system_ca_bundle;
}

//! A proxy that uses TLS itself has its own options.
void ConfigureCurlTrustStore(CURL *curl) {
	auto ca_bundle = CurlCaBundlePath();
	if (!ca_bundle.empty()) {
		curl_easy_setopt(curl, CURLOPT_CAINFO, ca_bundle.c_str());
		curl_easy_setopt(curl, CURLOPT_PROXY_CAINFO, ca_bundle.c_str());
	}
	auto ca_path = GetEnv("SSL_CERT_DIR");
	if (!ca_path.empty()) {
		curl_easy_setopt(curl, CURLOPT_CAPATH, ca_path.c_str());
		curl_easy_setopt(curl, CURLOPT_PROXY_CAPATH, ca_path.c_str());
	}
	// Windows looks up whether a certificate was revoked. Those of a company proxy often do not say where, which ends
	// the connection by default. Browsers go on, too.
	auto options = static_cast<long>(CURLSSLOPT_REVOKE_BEST_EFFORT);
	curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, options);
	curl_easy_setopt(curl, CURLOPT_PROXY_SSL_OPTIONS, options);
}

bool IsDecisionProtocol(const std::string &protocol) {
	return protocol == "typesafe_jev" || protocol == "systemone" || protocol == "cloudflare_decision" ||
	       protocol == "perplexity_decisions" || protocol == "openai_decisions" || protocol == "gemini_decisions";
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
	if (options.messages) {
		// Every turn of a conversation shares its first message, and other conversations do not.
		static_prefix += "\nchat:" + options.messages->front().content;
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
	if (!options.has_deadline_ms && TryReadEnvInt64("DUCKDB_AI_DEADLINE_MS", options.deadline_ms, 1, MAX_DEADLINE_MS)) {
		options.has_deadline_ms = true;
	}
	if (options.fallback.empty()) {
		options.fallback = GetEnv("DUCKDB_AI_FALLBACK");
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
	append(options.tenant);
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
long TimeoutSeconds(const CompletionOptions &options);

//! The call used up deadline_ms. This is a failure of the call, so on_error applies, unlike an interrupted query.
class DeadlineException : public IOException {
public:
	explicit DeadlineException(const CompletionOptions &options)
	    : IOException("AI call reached deadline_ms (%lld) while it waited for a free request slot or an identical "
	                  "request. Raise deadline_ms or the request limits.",
	                  static_cast<long long>(options.deadline_ms)) {
	}
};

//! The next moment to look again while waiting: soon enough to notice a cancelled query, and never past the deadline.
std::chrono::steady_clock::time_point NextCheck(const CompletionOptions &options) {
	return std::min(options.deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(100));
}

void ThrowIfDeadlinePassed(const CompletionOptions &options) {
	if (std::chrono::steady_clock::now() >= options.deadline) {
		throw DeadlineException(options);
	}
}

//! A lookup either returns a hit, joins an in-flight call, or owns the miss. Reserving the
//! miss under the lookup lock closes the race with a concurrent provider response. An owner
//! must release all waiters even when validation, cancellation or another batch aborts early.
struct ResponseLookup {
	explicit ResponseLookup(ProviderRuntimeState &state_p) : state(state_p) {
	}
	ResponseLookup(const ResponseLookup &) = delete;
	ResponseLookup &operator=(const ResponseLookup &) = delete;
	~ResponseLookup() {
		Abandon();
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

	//! Waits for the owner of the request. Returns false when the owner stopped for a reason that does not apply to
	//! this call. The caller then starts over with Begin, which makes one of the waiters the new owner.
	bool Wait(const CompletionOptions &options, HttpResponse &response) {
		D_ASSERT(!owner && pending);
		std::unique_lock<std::mutex> lock(state.response_cache_mutex);
		while (!pending->cv.wait_until(lock, NextCheck(options), [&]() { return pending->done; })) {
			ThrowIfClientInterrupted(options.client_context);
			ThrowIfDeadlinePassed(options);
		}
		if (pending->error.empty()) {
			response = AsHit(pending->response);
			return response.status != 0;
		}
		if (pending->timed_out_after > 0 && TimeoutSeconds(options) > pending->timed_out_after) {
			return false;
		}
		throw IOException("%s", pending->error);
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

	//! The provider did not answer. The waiters get the same error, so that they do not repeat a slow failure in turn.
	void Fail(const std::string &error, long timed_out_after = 0) {
		if (owner) {
			std::lock_guard<std::mutex> lock(state.response_cache_mutex);
			pending->error = error;
			pending->timed_out_after = timed_out_after;
			ReleaseLocked(state.response_cache_pending.find(PendingKey()));
		}
	}

	//! This call stops, but the request itself did not fail. One of the waiters sends it instead.
	void Abandon() {
		if (owner) {
			std::lock_guard<std::mutex> lock(state.response_cache_mutex);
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
	//! Sees the body as it arrives. What it throws is rethrown once curl has returned.
	const std::function<void(const char *, size_t)> *on_data = nullptr;
	std::exception_ptr on_data_error;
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
	if (response->on_data) {
		try {
			(*response->on_data)(ptr, incoming_bytes);
		} catch (...) {
			response->on_data_error = std::current_exception();
			return 0;
		}
	}
	return incoming_bytes;
}

void ValidateHttpHeader(const std::string &header) {
	if (header.find('\r') != std::string::npos || header.find('\n') != std::string::npos ||
	    header.find('\0') != std::string::npos) {
		throw InvalidInputException("AI HTTP header value contains prohibited control characters");
	}
}

//! Set by RequestCancelScope for the requests of the current thread.
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
thread_local const std::atomic<bool> *request_cancelled = nullptr;

//! A cancelled query and one past DuckDB's max_execution_time both stop provider work: waits, retries and requests in
//! flight. The checks read the clock, since a single model call can outlast the deadline on its own.
bool ClientInterrupted(ClientContext *context) {
	if (request_cancelled && request_cancelled->load()) {
		return true;
	}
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
	if (request_cancelled && request_cancelled->load()) {
		throw InterruptException();
	}
	if (context) {
		context->BlockingInterruptCheck();
	}
}

struct CurlHeaderCapture {
	long retry_after_ms = -1;
	//! Set by retry-after-ms, which wins over Retry-After in any order
	bool precise = false;
	bool should_retry = true;
	std::string location;
};

//! Seconds or an HTTP date, in milliseconds. -1 when the header does not ask for a wait, so that the backoff applies: a
//! time in the past, for example for a clock that runs ahead, would otherwise use up every retry at once.
long ParseRetryAfterMs(const std::string &value) {
	auto trimmed = TrimAscii(value);
	char *end = nullptr;
	auto seconds = std::strtod(trimmed.c_str(), &end);
	if (*end != '\0') {
		seconds = std::difftime(curl_getdate(trimmed.c_str(), nullptr), std::time(nullptr));
	}
	return seconds > 0 ? static_cast<long>(std::min(std::ceil(seconds * 1000), 3600000.0)) : -1;
}

size_t HeaderCallback(char *buffer, size_t size, size_t nitems, void *userdata) {
	auto total = size * nitems;
	auto capture = reinterpret_cast<CurlHeaderCapture *>(userdata);
	// An exception must not unwind through libcurl's C frames; a header that cannot be read is skipped.
	try {
		std::string header(buffer, total);
		auto lower_header = LowerAscii(header);
		const std::string prefix = "retry-after:";
		const std::string precise_prefix = "retry-after-ms:";
		if (lower_header.compare(0, prefix.size(), prefix) == 0 && !capture->precise) {
			capture->retry_after_ms = ParseRetryAfterMs(header.substr(prefix.size()));
		} else if (lower_header.compare(0, precise_prefix.size(), precise_prefix) == 0) {
			// OpenAI and Azure also send the delay in milliseconds. Retry-After rounds it up to a second.
			auto value = std::strtod(header.c_str() + precise_prefix.size(), nullptr);
			if (value > 0) {
				capture->retry_after_ms = static_cast<long>(std::min(std::ceil(value), 3600000.0));
				capture->precise = true;
			}
		} else if (StartsWith(lower_header, "x-should-retry:")) {
			// OpenAI and Claude
			capture->should_retry = TrimAscii(lower_header.substr(std::strlen("x-should-retry:"))) != "false";
		} else if (StartsWith(lower_header, "location:")) {
			capture->location = TrimAscii(header.substr(std::strlen("location:")));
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

//! Retries when retry_count is not set. Enough for a brief outage or rate limit, as in the provider SDKs.
constexpr long DEFAULT_RETRY_COUNT = 2;

struct RetryPolicy {
	long count;
	//! Not requested by the caller, so only failures that are likely to pass quickly are retried.
	bool automatic;
};

RetryPolicy RetryPolicyFor(const CompletionOptions &options) {
	if (options.has_retry_count) {
		return {static_cast<long>(options.retry_count), false};
	}
	int64_t retry_count = 0;
	if (TryReadEnvInt64("DUCKDB_AI_RETRY_COUNT", retry_count, 0, 10)) {
		return {static_cast<long>(retry_count), false};
	}
	// A native request can run provider-side tools, so repeating it must be the caller's choice.
	return {options.function_name == "ai_provider_call" ? 0 : DEFAULT_RETRY_COUNT, true};
}

//! For requests that are repeated only when retry_count is set: creating an endpoint twice costs money, and a usage
//! log collector that is down must not slow every call.
long ExplicitRetryCount(const CompletionOptions &options) {
	auto policy = RetryPolicyFor(options);
	return policy.automatic ? 0 : policy.count;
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

//! Limits for a config the caller already resolved, so one request reads the environment once.
ProviderCapabilities ProviderLimits(const ProviderConfig &config, const CompletionOptions &options);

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

int64_t EstimatedCompletionTokens(const std::string &prompt, const CompletionOptions &options,
                                  const ProviderCapabilities &capabilities) {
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

//! A limit that the user set stopped the call before it sent a request. Other queries have limits of their own.
class CallLimitException : public InvalidInputException {
public:
	explicit CallLimitException(const std::string &message) : InvalidInputException("%s", message) {
	}
};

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

	//! The same for all connections that share the limits of one query.
	static const void *Identity(ClientContext &context) {
		return context.registered_state->GetOrCreate<QueryRequestLimits>(KEY, context).get();
	}

	static void Share(ClientContext &from, ClientContext &to) {
		auto limits = from.registered_state->GetOrCreate<QueryRequestLimits>(KEY, from);
		to.registered_state->Remove(KEY);
		to.registered_state->Insert(KEY, std::move(limits));
	}

	void QueryEnd(ClientContext &context) override {
		context.registered_state->Remove(KEY);
	}

	void Check(bool reserve = false) {
		std::lock_guard<std::mutex> lock(mutex);
		if (stop_after && failures >= stop_after) {
			throw CallLimitException("Stopped after " + std::to_string(stop_after) +
			                         " consecutive provider failures (duckdb_ai_stop_after_failures)");
		}
		if (max_requests >= 0 && attempts >= max_requests) {
			throw CallLimitException("Reached duckdb_ai_max_requests_per_query (" + std::to_string(max_requests) + ")");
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

} // namespace

void ShareQueryLimits(ClientContext &from, ClientContext &to) {
	QueryRequestLimits::Share(from, to);
}

const void *QueryIdentity(ClientContext &context) {
	return QueryRequestLimits::Identity(context);
}

namespace {

//! Holds one of the request slots while a request runs. Waits until the concurrency and rate limits allow the request.
//! Queries that wait take turns, so the many requests of a long job do not hold up a short query.
class ProviderRequestGuard {
public:
	ProviderRequestGuard(const CompletionOptions &options, int64_t estimated_tokens, QueryRequestLimits *limits)
	    : state(RuntimeState(options)), max_concurrent_requests(MaxConcurrentRequests(options)),
	      min_request_interval_ms(MinRequestIntervalMs(options)), token_limit_per_minute(TokenLimitPerMinute(options)),
	      request_tokens(TokenReservation(estimated_tokens, token_limit_per_minute)) {
		if (max_concurrent_requests <= 0 && min_request_interval_ms <= 0 && token_limit_per_minute <= 0 &&
		    options.tenant.empty()) {
			if (limits) {
				limits->Check(true);
			}
			return;
		}

		std::unique_lock<std::mutex> lock(state.provider_control_mutex);
		if (!options.tenant.empty()) {
			// References to elements of an unordered_map stay valid when it grows.
			tenant_requests = &state.tenant_requests[options.tenant];
			if (options.has_tenant_max_concurrent_requests && options.tenant_max_concurrent_requests > 0) {
				tenant_max_concurrent_requests = options.tenant_max_concurrent_requests;
			}
		}
		WaitForTurn(lock, options, limits);
		if (max_concurrent_requests > 0) {
			state.active_provider_requests++;
		}
		if (tenant_requests) {
			tenant_requests->active++;
			tenant_requests->total++;
		}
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
		if (max_concurrent_requests > 0) {
			state.active_provider_requests--;
		}
		if (tenant_requests) {
			tenant_requests->active--;
		}
		state.provider_control_cv.notify_all();
	}

private:
	using time_point = std::chrono::steady_clock::time_point;

	//! Adds a request to the waiting ones for as long as it exists.
	struct Waiting {
		Waiting(ProviderRequestGuard &guard, const void *query_id) : guard(guard), query_id(query_id) {
			auto &state = guard.state;
			position = state.waiting_requests.insert(state.waiting_requests.end(), &guard);
			auto &query = state.waiting_queries[query_id];
			if (query.requests++ == 0) {
				// After the queries that already wait, and before the one that sent the last request.
				query.turn = 2 * state.provider_turns;
			}
			guard.query = &query;
		}
		~Waiting() {
			auto &state = guard.state;
			state.waiting_requests.erase(position);
			// Another query may have given way to this one.
			if (state.waiting_queries.size() > 1) {
				state.provider_control_cv.notify_all();
			}
			if (--guard.query->requests == 0) {
				state.waiting_queries.erase(query_id);
			}
			guard.query = nullptr;
		}

		ProviderRequestGuard &guard;
		const void *query_id;
		std::list<const ProviderRequestGuard *>::iterator position;
	};

	void WaitForTurn(std::unique_lock<std::mutex> &lock, const CompletionOptions &options, QueryRequestLimits *limits) {
		Waiting waiting(*this, options.client_context ? QueryIdentity(*options.client_context) : this);
		while (true) {
			ThrowIfClientInterrupted(options.client_context);
			ThrowIfDeadlinePassed(options);
			auto now = std::chrono::steady_clock::now();
			PruneProviderTokenWindow(state, now);
			auto ready = Ready(now) && !OtherQueryGoesFirst(now);
			if (limits) {
				// Check while waiting too. Exhausted queries should not wait for a token refill.
				limits->Check(ready);
			}
			if (ready) {
				query->turn = 2 * ++state.provider_turns + 1;
				return;
			}
			state.provider_control_cv.wait_until(lock, std::min(NextCheck(options), NextRefill(now)));
		}
	}

	bool Ready(time_point now) const {
		return HasSlot() && RateReady(now) && TokensReady();
	}

	bool HasSlot() const {
		return (max_concurrent_requests <= 0 || state.active_provider_requests < max_concurrent_requests) &&
		       (tenant_max_concurrent_requests <= 0 || tenant_requests->active < tenant_max_concurrent_requests);
	}

	bool RateReady(time_point now) const {
		return min_request_interval_ms <= 0 || !state.has_last_provider_request_start || now >= NextStart();
	}

	bool TokensReady() const {
		return token_limit_per_minute <= 0 ||
		       state.provider_token_window_tokens + request_tokens <= token_limit_per_minute;
	}

	time_point NextStart() const {
		return state.last_provider_request_start + std::chrono::milliseconds(min_request_interval_ms);
	}

	//! When a rate limit that holds up this request changes. A free slot wakes the request instead.
	time_point NextRefill(time_point now) const {
		auto next = time_point::max();
		if (!HasSlot()) {
			return next;
		}
		if (!RateReady(now)) {
			next = NextStart();
		}
		if (!TokensReady() && !state.provider_token_window.empty()) {
			next = std::min(next, state.provider_token_window.front().first + std::chrono::minutes(1));
		}
		return next;
	}

	bool OtherQueryGoesFirst(time_point now) const {
		if (state.waiting_queries.size() <= 1) {
			return false;
		}
		return std::any_of(
		    state.waiting_requests.begin(), state.waiting_requests.end(),
		    [&](const ProviderRequestGuard *other) { return other->query->turn < query->turn && other->Ready(now); });
	}

	ProviderRuntimeState &state;
	int64_t max_concurrent_requests;
	int64_t tenant_max_concurrent_requests = 0;
	int64_t min_request_interval_ms;
	int64_t token_limit_per_minute;
	int64_t request_tokens;
	TenantRequests *tenant_requests = nullptr;
	//! Set while the request waits.
	WaitingQuery *query = nullptr;
	bool acquired = false;
};

//! Groq answers 498 while its flex tier is at capacity. 501 says that the server never does this, such as embeddings
//! with a chat model at Ollama.
bool IsRetryableHttpStatus(long status) {
	return status == 408 || status == 429 || status == 498 || (status >= 500 && status != 501);
}

bool ContainsAnyOf(const std::string &text, std::initializer_list<const char *> phrases) {
	return std::any_of(phrases.begin(), phrases.end(),
	                   [&](const char *phrase) { return text.find(phrase) != std::string::npos; });
}

//! True if an error says that a text is too long for the model. Each provider words it differently, such as OpenAI's
//! "maximum input length is 8192 tokens" and Mistral's "Input is too long".
bool SaysTextIsTooLong(const std::string &error) {
	return ContainsAnyOf(LowerAscii(error), {"maximum context", "context length", "context size", "input length",
	                                         "input is too long", "too large to process", "token count"});
}

//! True if an error of Ollama says that the vector of a text is not a number, as bge-m3 gives for some texts on a GPU.
bool SaysVectorIsNaN(const std::string &error) {
	return error.find("unsupported value: NaN") != std::string::npos;
}

bool HasNoVectorForText(const std::string &error) {
	return SaysTextIsTooLong(error) || SaysVectorIsNaN(error);
}

//! The server accepted the connection and then dropped it, for example during a restart or on a stale keep-alive.
//! A refused connection or an elapsed timeout is not included: waiting again rarely helps and delays the error.
bool IsDroppedConnection(CURLcode code) {
	return code == CURLE_SEND_ERROR || code == CURLE_RECV_ERROR || code == CURLE_GOT_NOTHING ||
	       code == CURLE_PARTIAL_FILE || code == CURLE_HTTP2 || code == CURLE_HTTP2_STREAM;
}

//! True if an error stands for an empty account or a limit that lasts for a day or longer. Providers report both as
//! 429, like a brief rate limit, and only the name or the text tells them apart.
bool SaysAccountIsExhausted(const ProviderConfig &config, const std::string &error) {
	// Alibaba Cloud also uses OpenAI's name for its limits per second and per minute.
	return (config.provider != "dashscope" && error.find("insufficient_quota") != std::string::npos) ||
	       ContainsAnyOf(error, {// OpenAI and Claude
	                             "credit_balance_exhausted", "billing_not_active", "spend_limit_exceeded",
	                             "organization_usage_limit_exceeded", "enforced_spend_limit_reached",
	                             // Gemini: the quota of a day, such as GenerateRequestsPerDayPerProjectPerModel
	                             "PerDay",
	                             // Cloudflare, Kimi and Z.ai
	                             "daily free allocation", "exceeded_current_quota_error", "\"1113\"",
	                             // Alibaba Cloud
	                             "Free allocated quota exceeded", "BillOverdue", "CommodityNotPurchased",
	                             "BudgetLimitExceeded"});
}

//! The longest wait before a retry, so that a retry never parks the query.
constexpr long MAX_RETRY_DELAY_MS = 60000;

bool ShouldRetryResponse(const ProviderConfig &config, const RetryPolicy &policy, long attempt,
                         const HttpResponse &response) {
	if (attempt >= policy.count || !IsRetryableHttpStatus(response.status)) {
		return false;
	}
	if (!policy.automatic) {
		return true;
	}
	// Another attempt fails, too, if the provider asks for a longer wait than all retries together, if the account is
	// empty, or if the text has no vector, which llama.cpp and Ollama report as 500.
	return response.should_retry && response.retry_after_ms <= (policy.count - attempt) * MAX_RETRY_DELAY_MS &&
	       !SaysAccountIsExhausted(config, response.body) &&
	       !(response.status == 500 && HasNoVectorForText(response.body));
}

long RetryDelayMs(long base_backoff_ms, long attempt, long retry_after_ms) {
	// A provider may ask for a wait of up to an hour.
	if (retry_after_ms >= 0) {
		return std::min(retry_after_ms, MAX_RETRY_DELAY_MS);
	}
	if (base_backoff_ms <= 0) {
		return 0;
	}
	auto capped_attempt = std::min<long>(attempt, 10);
	auto exponential = base_backoff_ms;
	for (long i = 0; i < capped_attempt; i++) {
		if (exponential >= MAX_RETRY_DELAY_MS) {
			exponential = MAX_RETRY_DELAY_MS;
			break;
		}
		exponential *= 2;
	}
	exponential = std::min(exponential, MAX_RETRY_DELAY_MS);
	static thread_local std::mt19937 generator(std::random_device {}());
	std::uniform_int_distribution<long> jitter(0, std::max<long>(1, exponential / 4));
	return std::min(MAX_RETRY_DELAY_MS, exponential + jitter(generator));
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
std::string TruncateErrorBody(std::string body) {
	// A proxy can answer in another encoding. DuckDB rejects such text as a value, so one bad page would otherwise fail
	// the whole query and every later ai_usage() call.
	if (!Utf8Proc::IsValid(body.data(), body.size())) {
		Utf8Proc::MakeValid(&body[0], body.size());
	}
	if (body.size() <= MAX_ERROR_BODY_BYTES) {
		return body;
	}
	idx_t cut = MAX_ERROR_BODY_BYTES;
	while (cut > 0 && (static_cast<unsigned char>(body[cut]) & 0xc0U) == 0x80) {
		cut--;
	}
	return body.substr(0, cut) + "... (" + std::to_string(body.size() - cut) + " more bytes)";
}

//! What keeps this process from opening a connection. curl reports both as a wrong argument or as a server that it
//! cannot reach.
enum class FileLimit : uint8_t {
	NONE,
	//! The process can open no more files.
	PROCESS,
	//! The process can, but libcurl cannot use a connection with such a high number. Before version 8.11, it waits with
	//! select() on macOS.
	CURL
};

FileLimit ReachedFileLimit() {
#ifndef _WIN32
	int files[2];
	if (pipe(files) != 0) {
		return errno == EMFILE || errno == ENFILE ? FileLimit::PROCESS : FileLimit::NONE;
	}
	// The end of the text can be read at once.
	close(files[1]);
	auto readable = 1;
	if (files[0] >= FD_SETSIZE) {
		curl_waitfd connection {files[0], CURL_WAIT_POLLIN, 0};
		auto multi = curl_multi_init();
		readable = 0;
		curl_multi_wait(multi, &connection, 1, 0, &readable);
		curl_multi_cleanup(multi);
	}
	close(files[0]);
	return readable == 0 ? FileLimit::CURL : FileLimit::NONE;
#else
	return FileLimit::NONE;
#endif
}

class TransportException : public IOException {
public:
	TransportException(CURLcode code_p, long proxy_status_p, FileLimit file_limit_p, const std::string &message)
	    : IOException(message), code(code_p), proxy_status(proxy_status_p), file_limit(file_limit_p) {
	}

	bool IsTemporary() const {
		return file_limit != FileLimit::NONE ||
		       (proxy_status == 0 ? IsDroppedConnection(code) : IsRetryableHttpStatus(proxy_status));
	}

	CURLcode code;
	//! The HTTP status of a proxy that refused to connect to the server, or 0.
	long proxy_status;
	FileLimit file_limit;
};

//! curl reports a refusing proxy as a failed read, and says what is wrong with a certificate only in its error buffer.
std::string TransportError(CURLcode code, long proxy_status, const std::string &detail) {
	if (proxy_status != 0) {
		return "the proxy returned HTTP " + std::to_string(proxy_status);
	}
	auto is_tls =
	    code == CURLE_PEER_FAILED_VERIFICATION || code == CURLE_SSL_CACERT_BADFILE || code == CURLE_SSL_CONNECT_ERROR;
	return is_tls && !detail.empty() ? detail : curl_easy_strerror(code);
}

//! scheme://host:port with the scheme's default port filled in, so origins compare by value.
std::string UrlOrigin(const std::string &url) {
	auto host = UrlHost(url);
	auto scheme = LowerAscii(url.substr(0, url.find("://")));
	auto is_ipv6 = host.find(':') != std::string::npos;
	return scheme + "://" + (is_ipv6 ? "[" + host + "]" : host) + ":" + UrlPort(url);
}

HttpResponse HttpPost(const std::string &url, const std::string &payload, const std::vector<std::string> &headers,
                      long timeout_seconds, bool throw_http_errors = true, long retry_count = 0,
                      long retry_backoff_ms = 1000, ClientContext *client_context = nullptr,
                      long connect_timeout_seconds = 0, bool get_request = false,
                      std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
                      const std::function<void(const char *, size_t)> &on_data = nullptr) {
	EnsureCurlGlobalInit();
	// Resolve this before the header list exists: it throws on a malformed environment value.
	if (connect_timeout_seconds <= 0) {
		connect_timeout_seconds = ConnectTimeoutSeconds(timeout_seconds);
	}
	int64_t total_elapsed_ms = 0;
	for (long attempt = 0; attempt <= retry_count; attempt++) {
		auto curl = ThreadLocalCurl().Get();
		ResponseWriteState response(MaxHttpResponseBytes());
		response.on_data = on_data ? &on_data : nullptr;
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
		// Above 1 MB curl first asks for permission to send the body, and waits a second when a server does not reply.
		auto without_expect = curl_slist_append(header_list, "Expect:");
		if (!without_expect) {
			curl_slist_free_all(header_list);
			throw OutOfMemoryException("Could not allocate AI provider request headers");
		}
		header_list = without_expect;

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
		if (deadline != std::chrono::steady_clock::time_point::max()) {
			auto left =
			    std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
			if (left.count() < static_cast<int64_t>(timeout_seconds) * 1000) {
				// Zero means no limit to curl.
				curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(std::max<int64_t>(1, left.count())));
			}
		}
		curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
		// Embedding responses are large and compress well. An empty string offers every encoding curl was built with.
		// A streamed answer is not compressed, because a gateway can hold text back to fill a compressed block.
		curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, on_data ? nullptr : "");
		// A slow model sends nothing for minutes, long enough for a NAT gateway to forget an idle connection.
		curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
		curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
		curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 0L);
		curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
		curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, CurlProgressCallback);
		curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &progress_state);
		ConfigureCurlTrustStore(curl);
		char error_detail[CURL_ERROR_SIZE] = "";
		curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, error_detail);

		auto start = std::chrono::steady_clock::now();
		auto result = curl_easy_perform(curl);
		auto end = std::chrono::steady_clock::now();
		// The handle outlives the buffer.
		curl_easy_setopt(curl, CURLOPT_ERRORBUFFER, nullptr);
		long status = 0;
		curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);

		curl_slist_free_all(header_list);

		total_elapsed_ms += std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
		if (response.on_data_error) {
			std::rethrow_exception(response.on_data_error);
		}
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
			long proxy_status = 0;
			curl_easy_getinfo(curl, CURLINFO_HTTP_CONNECTCODE, &proxy_status);
			if (proxy_status >= 200 && proxy_status < 300) {
				proxy_status = 0;
			}
			auto file_limit = proxy_status == 0 ? ReachedFileLimit() : FileLimit::NONE;
			if (file_limit == FileLimit::CURL) {
				// The handle keeps files with high numbers open.
				ThreadLocalCurl().Close();
			}
			auto reason = file_limit == FileLimit::NONE ? TransportError(result, proxy_status, error_detail)
			                                            : "too many open files";
			throw TransportException(result, proxy_status, file_limit,
			                         "AI provider request failed: " + reason + " (" + UrlOrigin(url) + ")");
		}
		if (throw_http_errors && (status < 200 || status >= 300)) {
			throw IOException("AI provider returned HTTP %ld: %s", status, TruncateErrorBody(response.body));
		}
		auto http_response =
		    HttpResponse(std::move(response.body), status, total_elapsed_ms, header_capture.retry_after_ms);
		http_response.retries = attempt;
		http_response.should_retry = header_capture.should_retry;
		http_response.location = std::move(header_capture.location);
		return http_response;
	}
	throw InternalException("AI provider retry loop exited unexpectedly");
}

void UsageLogWorkerLoop(ProviderRuntimeState *state) {
	request_cancelled = &state->usage_log_cancelled;
	std::unique_lock<std::mutex> lock(state->usage_log_mutex);
	while (true) {
		state->idle_usage_log_workers++;
		state->usage_log_cv.wait(lock, [&]() { return state->usage_log_shutdown || !state->usage_log_queue.empty(); });
		state->idle_usage_log_workers--;
		if (state->usage_log_queue.empty()) {
			break;
		}
		auto job = std::move(state->usage_log_queue.front());
		state->usage_log_queue.pop_front();
		lock.unlock();
		bool sent = false;
		try {
			HttpPost(job.url, job.payload, job.headers, job.timeout_seconds, true, job.retry_count,
			         job.retry_backoff_ms);
			sent = true;
		} catch (...) { // NOLINT: a usage log that is lost must not fail a query
		}
		lock.lock();
		state->dropped_usage_log_events += !sent;
	}
	state->running_usage_log_workers--;
	state->usage_log_workers_done.notify_all();
}

void EnqueueUsageLog(ProviderRuntimeState &state, UsageLogJob job) {
	std::lock_guard<std::mutex> lock(state.usage_log_mutex);
	if (state.idle_usage_log_workers <= state.usage_log_queue.size() &&
	    state.usage_log_workers.size() < MAX_USAGE_LOG_WORKERS) {
		try {
			state.usage_log_workers.emplace_back(UsageLogWorkerLoop, &state);
			state.running_usage_log_workers++;
		} catch (std::system_error &) {
			// The process has no room for another thread. The workers that run take this log too.
			if (state.usage_log_workers.empty()) {
				throw;
			}
		}
	}
	if (state.usage_log_queue.size() >= MAX_USAGE_LOG_QUEUE) {
		state.usage_log_queue.pop_front();
		state.dropped_usage_log_events++;
	}
	state.usage_log_queue.push_back(std::move(job));
	state.usage_log_cv.notify_one();
}

//! A script often ends right after its last call, so the logs in the queue still get a moment to leave.
void StopUsageLogWorkers(ProviderRuntimeState &state) {
	{
		std::unique_lock<std::mutex> lock(state.usage_log_mutex);
		state.usage_log_shutdown = true;
		state.usage_log_cv.notify_all();
		state.usage_log_workers_done.wait_for(lock, USAGE_LOG_CLOSE_TIMEOUT,
		                                      [&]() { return state.running_usage_log_workers == 0; });
		// A collector that does not answer must not keep the database open.
		state.usage_log_queue.clear();
		state.usage_log_cancelled = true;
	}
	for (auto &worker : state.usage_log_workers) {
		worker.join();
	}
}

ProviderRuntimeState::~ProviderRuntimeState() {
	StopUsageLogWorkers(*this);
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
		auto tenant_limit = options.tenant.empty() || !options.has_tenant_budget_usd ? -1 : options.tenant_budget_usd;
		if (limit < 0 && tenant_limit < 0) {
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
		tenant_ledger = options.tenant.empty() ? nullptr : &runtime.tenant_spend[options.tenant];
		auto reject = [&](const std::string &message) {
			runtime.spend.rejected++;
			if (tenant_ledger) {
				tenant_ledger->rejected++;
			}
			throw CallLimitException(message);
		};
		if (!std::isfinite(amount) || amount < 0) {
			reject(std::string(limit < 0 ? "tenant_budget_usd" : "duckdb_ai_budget_usd") +
			       " requires a priced model and a typed or standard request");
		}
		auto exceeds = [&](const SpendStats &ledger, double budget) {
			return budget >= 0 &&
			       (budget == 0 || ledger.reported_usd + ledger.estimated_usd + ledger.reserved_usd + amount > budget);
		};
		if (exceeds(runtime.spend, limit)) {
			reject("Request exceeds the remaining duckdb_ai_budget_usd");
		}
		if (tenant_ledger && exceeds(*tenant_ledger, tenant_limit)) {
			reject("Request exceeds the remaining tenant_budget_usd of tenant \"" + options.tenant +
			       "\". SELECT * FROM ai_tenants() shows what it used.");
		}
		reserved = amount;
		for (auto ledger : {&runtime.spend, tenant_ledger}) {
			if (ledger) {
				ledger->reserved_usd += reserved;
				ledger->in_flight++;
			}
		}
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
		for (auto ledger : {&runtime.spend, tenant_ledger}) {
			if (!ledger) {
				continue;
			}
			ledger->in_flight--;
			ledger->reserved_usd = ledger->in_flight ? MaxValue<double>(0, ledger->reserved_usd - reserved) : 0;
			if (amount >= 0 && std::isfinite(amount)) {
				ledger->reported_usd += amount;
			} else {
				ledger->estimated_usd += reserved;
				ledger->unconfirmed++;
			}
		}
		reserved = -1;
	}

	ProviderRuntimeState &runtime;
	SpendStats *tenant_ledger = nullptr;
	bool embedding;
	bool sent = false;
	double reserved = -1;
};

//! Whether deadline_ms ended a request. curl counts in whole milliseconds and can stop just before the deadline.
bool StoppedByDeadline(const CompletionOptions &options, CURLcode code) {
	return code == CURLE_OPERATION_TIMEDOUT &&
	       options.deadline - std::chrono::steady_clock::now() < std::chrono::milliseconds(50);
}

//! The environment variable that makes curl use a proxy for this URL, or an empty string. curl ignores HTTP_PROXY,
//! because a web server can set that variable from a request header.
std::string ProxyVariable(const std::string &url) {
	std::vector<std::string> names {"http_proxy"};
	if (StringUtil::StartsWith(LowerAscii(url), "https:")) {
		names = {"https_proxy", "HTTPS_PROXY"};
	}
	names.insert(names.end(), {"all_proxy", "ALL_PROXY"});
	for (auto &name : names) {
		if (!GetEnv(name).empty()) {
			return name;
		}
	}
	return "";
}

//! The next step for a connection failure. Local servers are the usual cause: they are not running yet.
std::string TransportHint(const ProviderConfig &config, const CompletionOptions &options, const std::string &url,
                          const TransportException &error) {
	auto code = error.code;
	auto proxy = ProxyVariable(url);
	if (error.file_limit == FileLimit::PROCESS) {
		return "\nThis process has reached its limit of open files. Raise it before you start DuckDB, for example "
		       "with \"ulimit -n 4096\", or run fewer requests at the same time.";
	}
	if (error.file_limit == FileLimit::CURL) {
		return "\nThe libcurl " + std::string(curl_version_info(CURLVERSION_NOW)->version) +
		       " of this build cannot use a connection while the process has " + std::to_string(FD_SETSIZE) +
		       " open files. Run fewer requests at the same time, or use a build with libcurl 8.11 or later, such as "
		       "the published extension.";
	}
	if (error.proxy_status == 407) {
		return "\nThe proxy in " + proxy + " needs a user name and a password.";
	}
	if (error.proxy_status != 0) {
		return "\nThe proxy in " + proxy +
		       " did not connect to this host. Ask whoever manages the proxy to allow it, or add the host to NO_PROXY.";
	}
	if (code == CURLE_COULDNT_RESOLVE_PROXY) {
		return "\nCheck the address in " + proxy + ".";
	}
	if (code == CURLE_PEER_FAILED_VERIFICATION) {
		return "\nIf a company proxy or an internal gateway has its own certificate authority, set " +
		       CaBundleVariable() + " to a PEM file that contains it.";
	}
	if (code == CURLE_SSL_CONNECT_ERROR) {
		return "\nIf the server does not use TLS, start its URL with http:// instead of https://.";
	}
	if (code == CURLE_SSL_CACERT_BADFILE) {
		return "\nCheck the file in " + CaBundleVariable() + ".";
	}
	if (StoppedByDeadline(options, code)) {
		return "\nThe call reached deadline_ms (" + std::to_string(options.deadline_ms) +
		       (options.fallbacks ? ", shared with the fallback models" : "") +
		       "). Raise deadline_ms, lower max_tokens or use a faster model.";
	}
	if (code == CURLE_OPERATION_TIMEDOUT) {
		return "\nThe request reached its time limit. Raise timeout_seconds or lower max_tokens.";
	}
	if (code != CURLE_COULDNT_CONNECT && code != CURLE_COULDNT_RESOLVE_HOST) {
		return "";
	}
	if (config.provider == "ollama") {
		return "\nIs Ollama running? Start it, then run \"ollama pull " + config.model +
		       "\" in a terminal. If it runs elsewhere, set base_url or OLLAMA_HOST. Ollama is the default provider: "
		       "to use another one, pass provider := 'openai' (or SET duckdb_ai_provider).";
	}
	auto may_be_proxy = code == CURLE_COULDNT_CONNECT && !proxy.empty();
	return "\nCheck that the server for provider \"" + config.provider +
	       "\" is reachable from this machine, or change it with base_url." +
	       (may_be_proxy ? " " + proxy + " is set, so check that the proxy is reachable, too." : "");
}

std::string RedactProviderSecrets(const ProviderConfig &config, const std::string &input);
bool ExtractMessageContentText(duckdb_yyjson::yyjson_val *message, std::string &result);
bool IsToolResult(duckdb_yyjson::yyjson_val *message);
bool CallsTool(duckdb_yyjson::yyjson_val *message);

//! The tags that models put around their reasoning when it is part of the reply.
struct ReasoningTag {
	const char *open;
	const char *close;
};
constexpr ReasoningTag REASONING_TAGS[] = {{"<think>", "</think>"},
                                           {"<thinking>", "</thinking>"},
                                           {"<reasoning>", "</reasoning>"},
                                           {"<thought>", "</thought>"},
                                           {"[THINK]", "[/THINK]"}};

std::string StripReasoning(const std::string &text, const std::string &prompt, bool &unfinished);

//! Whether the reply holds an error object instead of an answer.
bool HasErrorObject(duckdb_yyjson::yyjson_val *root) {
	auto failure = YyjsonObjectGet(root, "error");
	return failure && !duckdb_yyjson::yyjson_is_null(failure);
}

//! The error in a reply, or null. Gemini's OpenAI-compatible API puts it in a list, Mistral sends it without a wrapper,
//! and OpenRouter has it in the choice when a model fails after it started.
duckdb_yyjson::yyjson_val *ReportedError(duckdb_yyjson::yyjson_val *root) {
	if (duckdb_yyjson::yyjson_is_arr(root)) {
		root = YyjsonArrayGet(root, 0);
	}
	std::string object;
	if (YyjsonDirectString(root, "object", object) && object == "error") {
		return root;
	}
	if (HasErrorObject(root)) {
		return YyjsonObjectGet(root, "error");
	}
	auto choice = YyjsonArrayGet(YyjsonObjectGet(root, "choices"), 0);
	return HasErrorObject(choice) ? YyjsonObjectGet(choice, "error") : nullptr;
}

//! The HTTP status that an error inside a reply stands for, or 0. OpenRouter answers with status 200 once a model
//! started, and puts the status of a later error in "code". LiteLLM writes it as a text. An error event in a stream
//! often only has a name, such as "rate_limit_error", "RateLimitError" or "server_is_overloaded".
long ReportedErrorStatus(duckdb_yyjson::yyjson_val *failure) {
	int64_t status = 0;
	std::string code;
	if (YyjsonDirectString(failure, "code", code) && code.size() == 3 &&
	    std::all_of(code.begin(), code.end(), StringUtil::CharacterIsDigit)) {
		status = std::stoi(code);
	} else {
		YyjsonDirectInteger(failure, "code", status);
	}
	if (status >= 400 && status < 600) {
		return NumericCast<long>(status);
	}
	for (auto field : {"type", "code"}) {
		std::string name;
		YyjsonDirectString(failure, field, name);
		name = StringUtil::Replace(LowerAscii(name), "_", "");
		if (ContainsAnyOf(name, {"ratelimit", "toomanyrequests", "throttling"})) {
			return 429;
		}
		if (name == "overloadederror") {
			// Claude has its own status for this.
			return 529;
		}
		if (ContainsAnyOf(name, {"overloaded", "unavailable", "capacity"})) {
			return 503;
		}
		if (name.find("timeout") != std::string::npos) {
			return 504;
		}
		if (name == "apierror" || ContainsAnyOf(name, {"servererror", "internalserver"})) {
			return 500;
		}
	}
	return 0;
}

//! How long an error asks to wait, in milliseconds, or -1. Gemini and OpenRouter say it here and send no Retry-After.
long ReportedWaitMs(duckdb_yyjson::yyjson_val *failure) {
	std::string value;
	double wait_ms = -1;
	auto headers = YyjsonObjectGet(YyjsonObjectGet(failure, "metadata"), "headers");
	if (YyjsonDirectString(headers, "X-RateLimit-Reset", value)) {
		// OpenRouter: milliseconds since 1970.
		auto now = std::chrono::system_clock::now().time_since_epoch();
		wait_ms = std::strtod(value.c_str(), nullptr) -
		          static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
	}
	auto details = YyjsonObjectGet(failure, "details");
	if (duckdb_yyjson::yyjson_is_arr(details)) {
		duckdb_yyjson::yyjson_val *detail;
		size_t index;
		size_t max;
		yyjson_arr_foreach(details, index, max, detail) {
			// Gemini: seconds, such as "14s". It leaves out the fraction, so the limit can last up to a second longer.
			if (YyjsonDirectString(detail, "retryDelay", value)) {
				char *end = nullptr;
				auto seconds = std::strtod(value.c_str(), &end);
				wait_ms = std::strcmp(end, "s") == 0 ? (seconds + 1) * 1000 : -1;
			}
		}
	}
	return wait_ms > 0 ? static_cast<long>(std::min(wait_ms, 3600000.0)) : -1;
}

//! Reads what a failed reply says in its body. With HTTP 200 it gets the status of its error, so that retries,
//! fallbacks and the cache treat it as failed.
void ApplyReportedError(HttpResponse &response) {
	if (response.status == 200 ? response.body.find("\"error\"") == std::string::npos
	                           : !IsRetryableHttpStatus(response.status)) {
		return;
	}
	std::string parse_error;
	auto doc = ReadYyjsonDocument(response.body, parse_error);
	auto failure = ReportedError(doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr);
	auto status = response.status == 200 ? ReportedErrorStatus(failure) : 0;
	if (status) {
		response.status = status;
	}
	if (response.retry_after_ms < 0 && IsRetryableHttpStatus(response.status)) {
		response.retry_after_ms = ReportedWaitMs(failure);
	}
}

//! Passes an answer on while the provider writes it. When the stream ends, it replaces the events with the body that
//! the same request returns without streaming, so parsing, prices and error handling do not change.
class StreamedAnswer {
public:
	StreamedAnswer(const ProviderConfig &config_p, const CompletionOptions &options)
	    : config(config_p), on_text(options.on_text) {
		for (auto &message : *options.messages) {
			conversation += message.content + '\n';
		}
	}

	bool Started() const {
		return started;
	}

	void Append(const char *data, size_t size) {
		for (size_t i = 0; i < size; i++) {
			if (data[i] == '\n') {
				Line();
				line.clear();
			} else if (data[i] != '\r') {
				line.push_back(data[i]);
			}
		}
	}

	void Finish(HttpResponse &response) {
		if (response.status < 200 || response.status >= 300) {
			return;
		}
		Line();
		line.clear();
		EndEvent();
		if (!events) {
			// The server ignored the request to stream and sent the usual body.
			return;
		}
		if (error_status && !started) {
			// Nothing was shown yet, so this is the same as a request that fails with this status.
			response.status = error_status;
			response.body = error_event;
			return;
		}
		if (!error.empty()) {
			throw IOException("AI provider \"%s\" stopped the answer: %s", config.provider,
			                  TruncateErrorBody(RedactProviderSecrets(config, error)));
		}
		if (!done && finish_reason.empty()) {
			throw IOException("AI provider \"%s\" ended the stream before the answer was complete", config.provider);
		}
		if (!damage.empty()) {
			throw IOException("AI provider \"%s\" sent a part of the answer as invalid JSON %s", config.provider,
			                  TruncateErrorBody(RedactProviderSecrets(config, damage)));
		}
		response.body = Body();
	}

private:
	//! Server-sent events carry JSON after "data:", on one or more lines, and end with an empty line. Ollama sends one
	//! JSON object per line instead.
	void Line() {
		std::string data;
		if (config.protocol == "ollama_chat") {
			data = line;
		} else if (line.compare(0, 5, "data:") == 0) {
			data = line.substr(line.size() > 5 && line[5] == ' ' ? 6 : 5);
		}
		if (line.empty() || data == "[DONE]") {
			EndEvent();
			done = done || !data.empty();
		} else if (!event.empty()) {
			event += '\n' + data;
		} else if (!Event(data)) {
			// Without a brace it is a word that keeps the connection open, such as "ping".
			event = data.find('{') == std::string::npos ? "" : data;
			if (config.protocol == "ollama_chat") {
				EndEvent();
			}
		}
	}

	//! Without the text of an event that cannot be read, the answer would say something else.
	void EndEvent() {
		if (!event.empty() && !Event(event) && finish_reason.empty() && damage.empty()) {
			damage = "(" + parse_error + "): " + event;
		}
		event.clear();
	}

	//! False if the data is not JSON.
	bool Event(const std::string &data) {
		auto doc = ReadYyjsonDocument(data, parse_error);
		if (!doc) {
			return false;
		}
		auto root = duckdb_yyjson::yyjson_doc_get_root(doc.get());
		auto failure = ReportedError(root);
		if (!failure && !duckdb_yyjson::yyjson_is_obj(root)) {
			return true;
		}
		events++;
		if (failure) {
			error = "no reason was given";
			if (duckdb_yyjson::yyjson_is_str(failure)) {
				error = YyjsonString(failure);
			} else {
				YyjsonDirectString(failure, "message", error);
			}
			error_status = ReportedErrorStatus(failure);
			error_event = data;
			return true;
		}
		if (config.protocol == "anthropic_messages") {
			AnthropicEvent(root);
		} else if (config.protocol == "ollama_chat") {
			OllamaEvent(root);
		} else {
			ChatEvent(root);
		}
		return true;
	}

	void AnthropicEvent(duckdb_yyjson::yyjson_val *root) {
		std::string type;
		YyjsonDirectString(root, "type", type);
		if (type == "message_start") {
			ReadUsage(YyjsonObjectGet(YyjsonObjectGet(root, "message"), "usage"));
		} else if (type == "content_block_delta") {
			std::string text;
			if (YyjsonDirectString(YyjsonObjectGet(root, "delta"), "text", text)) {
				Text(text);
			}
		} else if (type == "message_delta") {
			YyjsonDirectString(YyjsonObjectGet(root, "delta"), "stop_reason", finish_reason);
			ReadUsage(YyjsonObjectGet(root, "usage"));
		} else if (type == "message_stop") {
			done = true;
		}
	}

	void OllamaEvent(duckdb_yyjson::yyjson_val *root) {
		auto message = YyjsonObjectGet(root, "message");
		std::string text;
		if (YyjsonDirectString(message, "content", text)) {
			Text(text);
		}
		calls_tool = calls_tool || CallsTool(message);
		if (duckdb_yyjson::yyjson_is_true(YyjsonObjectGet(root, "done"))) {
			done = true;
			YyjsonDirectString(root, "done_reason", finish_reason);
			ReadUsage(root);
		}
	}

	void ChatEvent(duckdb_yyjson::yyjson_val *root) {
		auto choice = YyjsonArrayGet(YyjsonObjectGet(root, "choices"), 0);
		auto delta = YyjsonObjectGet(choice, "delta");
		std::string text;
		if (delta && !IsToolResult(delta) && ExtractMessageContentText(delta, text)) {
			Text(text);
		}
		calls_tool = calls_tool || CallsTool(delta);
		std::string declined;
		if (delta && YyjsonDirectString(delta, "refusal", declined)) {
			refusal += declined;
		}
		YyjsonDirectString(choice, "finish_reason", finish_reason);
		auto reported = YyjsonObjectGet(root, "usage");
		if (reported && duckdb_yyjson::yyjson_is_obj(reported)) {
			size_t length = 0;
			auto json = duckdb_yyjson::yyjson_val_write(reported, 0, &length);
			if (json) {
				chat_usage.assign(json, length);
				free(json);
			}
		}
	}

	//! Token counts arrive in several events. The last value of each count is the total.
	void ReadUsage(duckdb_yyjson::yyjson_val *usage) {
		for (auto name : {"input_tokens", "output_tokens", "cache_read_input_tokens", "cache_creation_input_tokens",
		                  "prompt_eval_count", "eval_count", "prompt_eval_cached_count"}) {
			auto count = YyjsonIntegerOrMissing(usage, name);
			if (count >= 0) {
				counts[name] = count;
			}
		}
	}

	//! Reasoning that a server puts in front of the answer is held back, as it is removed from a complete answer.
	void Text(const std::string &text) {
		if (text.empty() || !damage.empty()) {
			return;
		}
		answer += text;
		if (started) {
			on_text(text);
			return;
		}
		auto start = answer.find_first_not_of(" \t\r\n");
		if (start == std::string::npos) {
			return;
		}
		for (auto &tag : REASONING_TAGS) {
			std::string open = tag.open;
			auto length = std::min(open.size(), answer.size() - start);
			if (answer.compare(start, length, open, 0, length) != 0) {
				continue;
			}
			if (length < open.size() || answer.find(tag.close, start) == std::string::npos) {
				return;
			}
		}
		bool unfinished = false;
		auto visible = StripReasoning(answer, conversation, unfinished);
		if (!visible.empty()) {
			started = true;
			on_text(visible);
		}
	}

	std::string CountsJson() const {
		std::string json;
		for (auto &count : counts) {
			json += (json.empty() ? "\"" : ",\"") + count.first + "\":" + std::to_string(count.second);
		}
		return json;
	}

	std::string Body() const {
		auto text = "\"" + JsonEscape(answer) + "\"";
		auto reason = "\"" + JsonEscape(finish_reason) + "\"";
		std::string tool_calls = calls_tool ? ",\"tool_calls\":[{}]" : "";
		if (config.protocol == "anthropic_messages") {
			return "{\"content\":[{\"type\":\"text\",\"text\":" + text + "}],\"stop_reason\":" + reason +
			       ",\"usage\":{" + CountsJson() + "}}";
		}
		if (config.protocol == "ollama_chat") {
			auto usage = CountsJson();
			return "{\"message\":{\"role\":\"assistant\",\"content\":" + text + tool_calls +
			       "},\"done_reason\":" + reason + (usage.empty() ? "" : "," + usage) + "}";
		}
		auto message = (answer.empty() && !refusal.empty() ? "\"refusal\":\"" + JsonEscape(refusal) + "\""
		                                                   : "\"content\":" + text) +
		               tool_calls;
		return "{\"choices\":[{\"message\":{\"role\":\"assistant\"," + message + "},\"finish_reason\":" + reason +
		       "}],\"usage\":" + (chat_usage.empty() ? "{}" : chat_usage) + "}";
	}

	const ProviderConfig &config;
	const std::function<void(const std::string &)> &on_text;
	std::string conversation;
	std::string line;
	//! The lines so far of an event that is not complete JSON yet
	std::string event;
	std::string parse_error;
	std::string damage;
	std::string answer;
	std::string refusal;
	bool calls_tool = false;
	std::string finish_reason;
	std::string error;
	std::string error_event;
	long error_status = 0;
	std::string chat_usage;
	std::map<std::string, int64_t> counts;
	int64_t events = 0;
	bool started = false;
	bool done = false;
};

HttpResponse ProviderHttpPost(const ProviderConfig &config, bool embedding, const std::string &url,
                              const std::string &payload, const std::vector<std::string> &headers,
                              const CompletionOptions &options, int64_t estimated_tokens, int64_t &retries_out) {
	auto limits = QueryRequestLimits::Get(options.client_context);
	auto retry_policy = RetryPolicyFor(options);
	auto retry_backoff_ms = RetryBackoffMs(options);
	auto timeout_seconds = TimeoutSeconds(options);
	auto connect_timeout_seconds = ConnectTimeoutSeconds(options, timeout_seconds);
	int64_t total_elapsed_ms = 0;
	// Another attempt is pointless when the deadline ends before it can start.
	auto in_time = [&](long delay_ms) {
		return options.deadline == std::chrono::steady_clock::time_point::max() ||
		       std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms) < options.deadline;
	};
	std::unique_ptr<StreamedAnswer> stream;
	for (long attempt = 0; attempt <= retry_policy.count; attempt++) {
		if (options.on_text && options.messages && !embedding) {
			stream = std::unique_ptr<StreamedAnswer>(new StreamedAnswer(config, options));
		}
		try {
			bool retry = false;
			long retry_delay_ms = 0;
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
				response =
				    HttpPost(url, payload, headers, timeout_seconds, false, 0, retry_backoff_ms, options.client_context,
				             connect_timeout_seconds, false, options.deadline,
				             stream ? [&](const char *data, size_t size) { stream->Append(data, size); }
				                    : std::function<void(const char *, size_t)>());
				if (stream) {
					stream->Finish(response);
				}
				ApplyReportedError(response);
				spend.Complete(config, response);
				retry_delay_ms = RetryDelayMs(retry_backoff_ms, attempt, response.retry_after_ms);
				retry = ShouldRetryResponse(config, retry_policy, attempt, response) && in_time(retry_delay_ms);
				if (limits) {
					if (retry) {
						limits->Check();
					} else {
						limits->Finish(response.status);
					}
				}
			}
			total_elapsed_ms += response.elapsed_ms;
			response.elapsed_ms = total_elapsed_ms;
			response.retries = attempt;
			if (retry) {
				SleepBeforeRetry(retry_delay_ms, options.client_context);
				continue;
			}
			return response;
		} catch (InterruptException &) {
			throw;
		} catch (InvalidInputException &) {
			throw;
		} catch (DeadlineException &) {
			throw;
		} catch (std::exception &ex) {
			auto transport = dynamic_cast<TransportException *>(&ex);
			auto retry_delay_ms = RetryDelayMs(retry_backoff_ms, attempt, -1);
			// Text that a reader has seen cannot be taken back.
			if (attempt >= retry_policy.count || !in_time(retry_delay_ms) || (stream && stream->Started()) ||
			    (retry_policy.automatic && !(transport && transport->IsTemporary()))) {
				if (limits) {
					limits->Finish(0);
				}
				if (transport) {
					throw TransportException(transport->code, transport->proxy_status, transport->file_limit,
					                         ErrorMessage(ex) + TransportHint(config, options, url, *transport));
				}
				throw;
			}
			if (limits) {
				limits->Check();
			}
			SleepBeforeRetry(retry_delay_ms, options.client_context);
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

//! A URL without its user info, query and fragment, which can hold credentials.
std::string DisplayUrl(const std::string &url) {
	auto display = url.substr(0, url.find_first_of("?#"));
	auto scheme_end = display.find("://");
	auto host_start = scheme_end == std::string::npos ? 0 : scheme_end + 3;
	auto user_end = display.substr(0, display.find('/', host_start)).rfind('@');
	if (user_end != std::string::npos && user_end >= host_start) {
		display.erase(host_start, user_end + 1 - host_start);
	}
	return display;
}

//! The next step for a status that means the setup is wrong rather than the input.
std::string HttpErrorHint(const ProviderConfig &config, long status, const std::string &message) {
	if (status == 401) {
		return "\nCheck the API key: " +
		       (config.api_key.empty()
		            ? "none was sent. Set " + config.api_key_env
		            : "the provider rejected the key from the duckdb_ai secret or " + config.api_key_env) +
		       ".";
	}
	if ((config.protocol == "openai_embeddings" || config.protocol == "ollama_embed") && SaysTextIsTooLong(message)) {
		return "\nThe text is too long for this model. ai_generate_chunks() splits long texts.";
	}
	if (SaysVectorIsNaN(message)) {
		return "\nThe model computes no valid vector for this text. Try another embedding model.";
	}
	if (config.provider == "ollama" &&
	    (message.find("context length") != std::string::npos || message.find("context size") != std::string::npos)) {
		// The message has the size that the request needs, as in "request (18257 tokens) exceeds". The answer needs
		// room too.
		uint64_t tokens = 0;
		auto number = message.find("request (");
		if (number != std::string::npos) {
			for (auto i = number + 9;
			     i < message.size() && StringUtil::CharacterIsDigit(message[i]) && tokens < 1000000; i++) {
				tokens = tokens * 10 + static_cast<uint64_t>(message[i] - '0');
			}
		}
		uint64_t context = 16384;
		while (context < tokens + 1024) {
			context *= 2;
		}
		auto size = std::to_string(context);
		// Only a chat request can set num_ctx.
		return "\nRaise the context: start Ollama with OLLAMA_CONTEXT_LENGTH=" + size + ", or " +
		       (config.protocol == "ollama_chat"
		            ? "pass request_options := '{\"options\":{\"num_ctx\":" + size +
		                  "}}' to ai_complete or ai_agg. A larger context needs more memory. ai_agg can also split the "
		                  "text: max_context_chars := 12000."
		            : std::string("shorten the input. A larger context needs more memory."));
	}
	if (config.protocol == "ollama_embed" && message.find("not support embeddings") != std::string::npos) {
		// Ollama passes on llama-server's advice to start it with --embeddings.
		return "\nThis is not an embedding model. Use one such as nomic-embed-text, after \"ollama pull "
		       "nomic-embed-text\" in a terminal.";
	}
	if (config.provider == "ollama" && message.find("decision model") != std::string::npos) {
		return "\nUse a decision model such as nimble, after \"ollama pull nimble\" in a terminal.";
	}
	if ((status == 400 || status == 404 || status == 422) && config.model.find_first_of(" \n") != std::string::npos &&
	    StringUtil::Lower(message).find("model") != std::string::npos) {
		// The AI functions of some databases take the model first.
		return "\nThe text comes first and the model second, as in ai_complete(text, model).";
	}
	if (status == 404 && config.provider == "ollama") {
		return "\nIf the model is missing, run \"ollama pull " + config.model + "\" in a terminal.";
	}
	if (status == 404) {
		return "\nCheck the model name and base_url. SELECT * FROM ai_model_catalog() lists known models.";
	}
	if (message.find("Pooling type 'none'") != std::string::npos) {
		return "\nStart llama-server with an embedding model, or add --pooling mean.";
	}
	if (message.find("must be 'json_schema' or 'text'") != std::string::npos) {
		// LM Studio.
		return "\nThis server has no JSON mode. Pass a response_schema, such as '{\"type\": \"object\"}'.";
	}
	if (message.find("when enable_thinking is true") != std::string::npos ||
	    message.find("enable_thinking must be set to false") != std::string::npos) {
		// Alibaba Cloud Model Studio.
		return "\nTurn thinking off: request_options := '{\"enable_thinking\": false}'.";
	}
	return "";
}

std::string ProviderErrorDetail(const ProviderConfig &config, const HttpResponse &response) {
	auto body = RedactProviderSecrets(config, response.body);
	std::string parse_error;
	auto doc = ReadYyjsonDocument(body, parse_error);
	auto root = doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr;
	// Claude also has a "type" next to the error.
	auto failure = ReportedError(root);
	auto find = [&](const char *field, std::string &value) {
		return (duckdb_yyjson::yyjson_is_obj(failure) && FindYyjsonStringField(failure, field, value)) ||
		       FindYyjsonStringField(root, field, value);
	};
	std::string message;
	std::string error_type;
	std::string error_code;
	find("message", message);
	if (message.empty()) {
		find("error", message);
	}
	if (message.empty()) {
		find("detail", message);
	}
	find("type", error_type);
	find("code", error_code);
	// OpenRouter only says "Provider returned error" and keeps the reason of the model's provider in "raw".
	std::string reason;
	YyjsonDirectString(YyjsonObjectGet(failure, "metadata"), "raw", reason);

	std::string detail =
	    "AI provider \"" + config.provider + "\" (" + config.protocol + ", model \"" + config.model + "\") returned " +
	    (response.status >= 200 && response.status < 300 ? "an error" : "HTTP " + std::to_string(response.status));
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
		detail += ": " + TruncateErrorBody(message);
	} else if (!body.empty()) {
		detail += ": " + TruncateErrorBody(body);
	}
	if (!message.empty() && !reason.empty()) {
		detail += ": " + TruncateErrorBody(reason);
	}
	if (response.status >= 300 && response.status < 400) {
		// Following it could take the key and the prompt to another server.
		auto location = ErrorBodySnippet(config, DisplayUrl(response.location));
		return detail + (location.empty() ? "" : "\nIt redirects to " + location + ".") +
		       "\nSet base_url to the address that answers without a redirect.";
	}
	if (response.retry_after_ms > MAX_RETRY_DELAY_MS) {
		// Longer than a retry waits. A wait of more than an hour is not read exactly.
		auto minutes = (response.retry_after_ms + 59999) / 60000;
		detail += "\nThe provider asks to wait " +
		          (minutes < 60 ? std::to_string(minutes) + " minutes." : std::string("an hour or longer."));
	} else if (response.status == 429 && body.find("PerDay") != std::string::npos) {
		// Gemini's own message asks to retry in a few seconds.
		detail += "\nThe quota for this day is used up. It resets at midnight Pacific time.";
	}
	return detail + HttpErrorHint(config, response.status, message);
}

//! The reply is not JSON. A web page or an empty reply means that the URL does not lead to the API.
[[noreturn]] void ThrowUnreadableReply(const ProviderConfig &config, const HttpResponse &response,
                                       const std::string &parse_error) {
	auto start = response.body.find_first_not_of(" \t\r\n");
	auto provider = "AI provider \"" + config.provider + "\" (" + config.protocol + ", model \"" + config.model + "\")";
	auto body = ErrorBodySnippet(config, response.body);
	if (start != std::string::npos && (response.body[start] == '{' || response.body[start] == '[')) {
		throw IOException("%s returned invalid JSON (%s): %s", provider, parse_error, body);
	}
	throw IOException("%s %s\nCheck base_url. The request went to %s.", provider,
	                  start == std::string::npos ? "returned an empty reply." : "did not return JSON: " + body,
	                  UrlOrigin(config.base_url));
}

std::string DecisionModel(const ProviderConfig &config, const CompletionOptions &options) {
	if (!options.model.empty()) {
		return options.model;
	}
	// Chat model defaults (for example OLLAMA_MODEL) name text models, so decision models use their own variable.
	auto model = ProviderEnv(config.provider, "DECISION_MODEL");
	return model.empty() ? DefaultDecisionModel(config.provider) : model;
}

//! The base URL can also be the full chat or embedding endpoint.
std::string OpenAIBaseUrl(const std::string &url) {
	for (std::string route : {"/chat/completions", "/embeddings"}) {
		if (EndsWith(url, route)) {
			return url.substr(0, url.size() - route.size());
		}
	}
	return url;
}

std::string CloudflareDecisionEndpoint(const std::string &base_url, const std::string &route) {
	if (base_url.empty()) {
		return base_url;
	}
	if (EndsWith(base_url, "/ai/v1")) {
		return base_url.substr(0, base_url.size() - 2) + "run/" + route;
	}
	if (EndsWith(base_url, "/workers-ai/v1")) {
		return base_url.substr(0, base_url.size() - 2) + route;
	}
	if (EndsWith(base_url, "/workers-ai") || EndsWith(base_url, "/ai/run")) {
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
		auto path_end = UrlPathEnd(config.base_url);
		auto base_url = OpenAIBaseUrl(config.base_url.substr(0, path_end));
		auto route = base_url.find("/@cf/");
		if (route != std::string::npos) {
			// The full URL of a model, as in the Workers AI documentation. A model of the call replaces it.
			model = options.model.empty() ? base_url.substr(route + 1) : model;
			base_url.resize(route);
		}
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
		config.base_url = CloudflareDecisionEndpoint(base_url, StartsWith(model, "@cf/") ? model : prefix + model) +
		                  config.base_url.substr(path_end);
		return;
	}
	if (config.provider == "openai" || config.provider == "gemini") {
		config.protocol = config.provider + "_decisions";
		config.model = DecisionModel(config, options);
		if (config.provider == "gemini") {
			// Google adds decision models over time, and chat models cannot answer on this endpoint.
			if (!StartsWith(config.model, "gemini-decision-")) {
				throw InvalidInputException("Gemini decisions require a decision model, such as gemini-decision-2 or "
				                            "gemini-decision-1. \"%s\" is not one.",
				                            config.model);
			}
			return;
		}
		auto supported = DefaultDecisionModel(config.provider);
		if (config.model != supported) {
			throw InvalidInputException("OpenAI decisions require model %s", supported);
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

std::string RequestEndpointPath(const ProviderConfig &config, const std::string &base_url) {
	if (config.protocol == "cloudflare_decision") {
		return base_url;
	}
	if (config.protocol == "gemini_decisions") {
		// Gemini chat uses the OpenAI compatibility path. Decisions is a sibling API.
		auto base = OpenAIBaseUrl(base_url);
		if (EndsWith(base, "/decisions")) {
			return base;
		}
		if (EndsWith(base, "/v1beta/openai")) {
			base.resize(base.size() - std::strlen("/openai"));
		}
		return base + (EndsWith(base, "/v1beta") ? "/decisions" : "/v1beta/decisions");
	}
	if (config.protocol == "perplexity_decisions" || config.protocol == "openai_decisions") {
		auto base = OpenAIBaseUrl(base_url);
		if (EndsWith(base, "/decisions")) {
			return base;
		}
		return base + (EndsWith(base, "/v1") ? "/decisions" : "/v1/decisions");
	}
	if (config.protocol == "typesafe_jev" || config.protocol == "systemone") {
		if (EndsWith(base_url, "/systemone")) {
			return base_url;
		}
		if (EndsWith(base_url, "/v1")) {
			return base_url + "/systemone";
		}
		return base_url + "/v1/systemone";
	}
	if (config.protocol == "privacy_filter") {
		if (EndsWith(base_url, "/redact")) {
			return base_url;
		}
		return base_url + "/redact";
	}
	if (config.protocol == "ollama_chat") {
		return base_url + "/api/chat";
	}
	if (config.protocol == "anthropic_messages") {
		return base_url + "/messages";
	}
	auto base = config.provider == "bedrock" ? BedrockModelBaseUrl(base_url, config.model) : base_url;
	return OpenAIBaseUrl(base) + "/chat/completions";
}

//! Where to send a request. A query in the base URL, such as "?api-version=...", stays at the end.
std::string RequestEndpoint(const ProviderConfig &config) {
	auto path_end = UrlPathEnd(config.base_url);
	return RequestEndpointPath(config, config.base_url.substr(0, path_end)) + config.base_url.substr(path_end);
}

//! The turns after the system prompt: a conversation, or the prompt as a single user turn.
std::string ChatTurnsJson(const std::string &prompt, const CompletionOptions &options, bool anthropic = false) {
	if (!options.messages) {
		return "{\"role\":\"user\",\"content\":\"" + JsonEscape(prompt) + "\"}";
	}
	auto &messages = *options.messages;
	idx_t first = 0;
	while (anthropic && first + 1 < messages.size() && messages[first].role == "assistant") {
		// The Messages API starts with a user turn. A stored greeting, or a history cut to its last turns, does not.
		first++;
	}
	std::string turns;
	for (idx_t i = first; i < messages.size(); i++) {
		auto text = "\"" + JsonEscape(messages[i].content) + "\"";
		if (anthropic && i + 1 == messages.size() && PromptCacheEnabled(options)) {
			// Cache up to the newest turn. The next request of the conversation repeats all of it.
			text = "[{\"type\":\"text\",\"text\":" + text + ",\"cache_control\":{\"type\":\"ephemeral\"}}]";
		}
		turns += (turns.empty() ? "{\"role\":\"" : ",{\"role\":\"") + messages[i].role + "\",\"content\":" + text + "}";
	}
	return turns;
}

std::string ChatMessagesJson(const std::string &prompt, const CompletionOptions &options,
                             bool explicit_system_cache_breakpoint = false) {
	auto &system_prompt = options.system_prompt;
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
	return messages + ChatTurnsJson(prompt, options) + "]";
}

size_t FirstNonWhitespace(const std::string &input) {
	size_t pos = 0;
	while (pos < input.size() && StringUtil::CharacterIsSpace(input[pos])) {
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
	if (!ValidateJsonDocument(options.response_schema, error)) {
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

std::string CohereResponseFormatJson(const ProviderConfig &config, const CompletionOptions &options) {
	ValidateResponseSchema(options);
	if (!options.response_schema.empty()) {
		return "\"response_format\":{\"type\":\"json_object\",\"schema\":" +
		       SchemaForProvider(config.provider, config.model, options.response_schema).json + "}";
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
	return StartsWith(model, "gemini-4-") || model == "gemini-helium" || model == "gemini-3.8-flash" ||
	       model == "gemini-3.7-flash" || model == "gemini-3.6-flash" || model == "gemini-3.5-flash-lite";
}

bool OpenAIExplicitCacheModel(const std::string &model) {
	return model == "gpt-5.6" || StartsWith(model, "gpt-5.6-") || StartsWith(model, "gpt-6-") ||
	       StartsWith(model, "gpt-6.1-") || StartsWith(model, "gpt-6.2-") || StartsWith(model, "gpt-6.3-");
}

//! Reads the number at a position in the name of a model and moves past it. Returns -1 if there is none. A longer run
//! of digits is a release date, as in claude-opus-4-20250514, and counts as 0.
int ReadModelVersion(const std::string &name, size_t &pos) {
	int number = 0;
	size_t digits = 0;
	while (pos + digits < name.size() && StringUtil::CharacterIsDigit(name[pos + digits])) {
		number = digits < 3 ? number * 10 + (name[pos + digits] - '0') : number;
		digits++;
	}
	pos += digits;
	return digits == 0 ? -1 : digits > 2 ? 0 : number;
}

struct OpenAIReasoningModel {
	//! 100 times the version, such as 506 for GPT-5.6. The o-series takes the same parameters as GPT-5. Zero for every
	//! other model.
	int version = 0;
	//! The rest of the name, such as "-luna".
	std::string variant;
};

//! Recognizes GPT-5 and later and the o-series, for the providers that pass parameters on to OpenAI as they are.
//! Reading the version from the name covers prefixes such as "openai/" or "us.openai." and models released after this
//! extension.
OpenAIReasoningModel ReadOpenAIReasoningModel(const ProviderConfig &config) {
	OpenAIReasoningModel result;
	// Azure deployments usually have the name of their model.
	if (config.provider != "openai" && config.provider != "azure" && config.provider != "bedrock" &&
	    config.provider != "openai_compatible") {
		return result;
	}
	auto name = LowerAscii(config.model);
	for (auto separator : {"/", "openai."}) {
		auto start = name.rfind(separator);
		if (start != std::string::npos) {
			name = name.substr(start + std::strlen(separator));
		}
	}
	if (StartsWith(name, "ft:")) {
		name = name.substr(3);
	}
	size_t pos = 1;
	if (StartsWith(name, "o") && ReadModelVersion(name, pos) > 0) {
		result.version = 500;
		result.variant = name.substr(pos);
		return result;
	}
	pos = 4;
	auto major = StartsWith(name, "gpt-") ? ReadModelVersion(name, pos) : -1;
	// Azure calls gpt-3.5-turbo gpt-35-turbo.
	if (major < 5 || major == 35) {
		return result;
	}
	auto minor = pos < name.size() && name[pos] == '.' ? ReadModelVersion(name, ++pos) : 0;
	result.version = major * 100 + std::max(minor, 0);
	result.variant = name.substr(pos);
	return result;
}

//! OpenAI rejects temperature, top_p and logprobs with HTTP 400 when the model reasons.
bool OpenAIOmitsSamplingParameters(const ProviderConfig &config, const CompletionOptions &options) {
	auto model = ReadOpenAIReasoningModel(config);
	const bool chat = StartsWith(model.variant, "-chat");
	if (model.version == 0 || (model.version == 500 && chat)) {
		return false;
	}
	if (model.version == 500 || chat || StartsWith(model.variant, "-astra") ||
	    (model.version > 600 && StartsWith(model.variant, "-sol"))) {
		// These have no effort "none".
		return true;
	}
	std::string error;
	auto doc = ReadYyjsonDocument(options.request_options, error);
	std::string effort;
	YyjsonDirectString(doc ? duckdb_yyjson::yyjson_doc_get_root(doc.get()) : nullptr, "reasoning_effort", effort);
	// GPT-5.1 to GPT-5.4 only reason when asked to.
	return effort.empty() ? model.version > 504 : effort != "none";
}

//! 100 times the version of a Claude model, such as 407 for claude-opus-4-7, whichever provider serves it. Reading the
//! version from the name covers prefixes such as "anthropic/" and models released after this extension. A name without
//! a version counts as the newest model. Zero for Claude 3 and earlier and for every other model.
int ReadClaudeVersion(const std::string &model) {
	auto name = LowerAscii(model);
	auto start = name.find("claude-");
	if (start == std::string::npos) {
		return 0;
	}
	name = name.substr(start + 7);
	for (auto family : {"opus-", "sonnet-", "haiku-", "fable-", "mythos-"}) {
		if (StartsWith(name, family)) {
			auto pos = std::strlen(family);
			auto major = ReadModelVersion(name, pos);
			auto minor =
			    pos < name.size() && (name[pos] == '-' || name[pos] == '.') ? ReadModelVersion(name, ++pos) : 0;
			return major < 0 ? std::numeric_limits<int>::max() : major * 100 + MaxValue(minor, 0);
		}
	}
	// Claude 3 and earlier put the version first, as in claude-3-5-sonnet.
	return 0;
}

//! Claude 4.7 and later reject temperature, top_p and top_k with HTTP 400.
bool ClaudeRejectsSamplingParameters(const std::string &model) {
	return ReadClaudeVersion(model) > 406;
}

//! Kimi K2.5 and later and MiniMax M3 and later have a fixed temperature. Moonshot AI rejects any other value with HTTP
//! 400, and MiniMax does not support the parameter. Other providers that serve the open weights accept it.
bool ModelHasFixedTemperature(const ProviderConfig &config) {
	auto name = LowerAscii(config.model);
	const std::string family = config.provider == "moonshot" ? "kimi-k" : "minimax-m";
	if ((config.provider != "moonshot" && config.provider != "minimax") || !StartsWith(name, family)) {
		return false;
	}
	auto pos = family.size();
	auto major = ReadModelVersion(name, pos);
	auto minor = pos < name.size() && name[pos] == '.' ? ReadModelVersion(name, ++pos) : 0;
	return major > 2 || (major == 2 && minor > 4 && config.provider == "moonshot");
}

bool ProviderOmitsSamplingParameters(const ProviderConfig &config, const CompletionOptions &options) {
	return GeminiOmitsSamplingParameters(config) || OpenAIOmitsSamplingParameters(config, options) ||
	       ClaudeRejectsSamplingParameters(config.model) || ModelHasFixedTemperature(config);
}

enum class FormatSupport : uint8_t {
	//! The API answers a request with an error.
	NONE,
	//! The API takes the format, but the model does not apply it.
	IGNORED,
	APPLIED
};

struct JsonFormats {
	//! {"type": "json_object"}, which asks for JSON without a schema.
	FormatSupport object = FormatSupport::APPLIED;
	//! {"type": "json_schema"}, which takes a schema.
	FormatSupport schema = FormatSupport::APPLIED;
};

//! The formats that the documentation of an API lists. OpenRouter and other gateways translate JSON mode for Claude.
JsonFormats ReadJsonFormats(const ProviderConfig &config, const CompletionOptions &options) {
	JsonFormats formats;
	auto &provider = config.provider;
	auto model = LowerAscii(config.model);
	auto has_name = [&](const char *part) {
		return model.find(part) != std::string::npos;
	};
	if (provider == "deepseek" || provider == "mimo" || provider == "siliconflow" || provider == "zai") {
		formats.schema = FormatSupport::NONE;
	} else if (provider == "minimax") {
		// Only the older MiniMax-Text-01 applies them.
		formats.object = formats.schema = FormatSupport::IGNORED;
	} else if (provider == "dashscope") {
		// For most models, a schema only turns on JSON mode.
		formats.schema = FormatSupport::IGNORED;
	} else if (provider == "groq") {
		if (options.on_text || !(has_name("gpt-oss") || has_name("qwen3.8") || has_name("muse-spark"))) {
			formats.schema = FormatSupport::NONE;
		}
	} else if (provider == "qianfan") {
		if (has_name("ernie") && !has_name("ernie-5.5")) {
			formats.schema = FormatSupport::NONE;
		}
		if (has_name("ernie-x1")) {
			formats.object = FormatSupport::NONE;
		}
	} else if (provider == "perplexity" || config.protocol == "anthropic_messages") {
		formats.object = FormatSupport::NONE;
	} else if (provider == "snowflake") {
		if (has_name("claude")) {
			formats.object = FormatSupport::NONE;
		} else if (!has_name("gpt-") || has_name("gpt-oss")) {
			formats.object = formats.schema = FormatSupport::IGNORED;
		}
	} else if (provider == "databricks" && has_name("claude")) {
		formats.object = FormatSupport::NONE;
		// Databricks turns the schema into a forced tool call. Claude 5.5 and Fable 5.1 reject that, and so does a
		// stream.
		auto forced_tools = has_name("fable-") || has_name("mythos-") ? 500 : 504;
		if (options.on_text || ReadClaudeVersion(config.model) > forced_tools) {
			formats.schema = FormatSupport::NONE;
		}
	}
	return formats;
}

//! What the model has to read because the API does not apply the format. Empty when there is nothing to add.
std::string JsonInstruction(const ProviderConfig &config, const std::string &prompt, const CompletionOptions &options) {
	auto formats = ReadJsonFormats(config, options);
	auto has_system_text = [&](const std::string &text) {
		return options.system_prompt.find(text) != std::string::npos;
	};
	if (!options.response_schema.empty()) {
		auto applied = formats.schema == FormatSupport::APPLIED;
		return applied || has_system_text(options.response_schema)
		           ? ""
		           : "Return only valid JSON that follows this JSON Schema:\n" + options.response_schema;
	}
	const std::string instruction = "Return only valid JSON.";
	if (NormalizeResponseFormat(options) != "json_object" || has_system_text(instruction)) {
		return "";
	}
	// OpenAI and others reject JSON mode in a request that does not mention JSON.
	auto applied = formats.object == FormatSupport::APPLIED &&
	               LowerAscii(options.system_prompt + "\n" + prompt).find("json") != std::string::npos;
	return applied ? "" : instruction;
}

std::string OpenAIResponseFormatJson(const ProviderConfig &config, const CompletionOptions &options) {
	ValidateResponseSchema(options);
	auto formats = ReadJsonFormats(config, options);
	if (!options.response_schema.empty() && formats.schema != FormatSupport::NONE) {
		auto schema = SchemaForProvider(config.provider, config.model, options.response_schema);
		return "\"response_format\":{\"type\":\"json_schema\",\"json_schema\":{\"name\":\"duckdb_ai_response\","
		       "\"schema\":" +
		       schema.json + ",\"strict\":" + (schema.strict ? "true" : "false") + "}}";
	}
	auto json = !options.response_schema.empty() || JsonObjectFormatWithoutSchema(options);
	return json && formats.object != FormatSupport::NONE ? "\"response_format\":{\"type\":\"json_object\"}" : "";
}

//! OpenAI's reasoning models reject max_tokens.
bool TakesMaxCompletionTokens(const ProviderConfig &config) {
	if (config.provider == "azure") {
		// A base URL can name a dated API version that does not know this field yet.
		const std::string parameter = "api-version=";
		auto version = config.base_url.find(parameter);
		return version == std::string::npos ||
		       config.base_url.compare(version + parameter.size(), 10, "2024-09-01") >= 0;
	}
	return config.provider == "openai" || config.provider == "cloudflare" || config.provider == "minimax" ||
	       config.provider == "moonshot" || config.provider == "snowflake" || config.provider == "mimo" ||
	       ReadOpenAIReasoningModel(config).version > 0;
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
	// For a conversation, OpenAI's own breakpoint at the newest message also covers the earlier turns.
	return config.provider == "openai" && PromptCacheEnabled(options) && !options.system_prompt.empty() &&
	       !options.messages && OpenAIExplicitCacheModel(model);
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

std::string YyjsonToString(duckdb_yyjson::yyjson_val *value) {
	size_t length = 0;
	auto json = duckdb_yyjson::yyjson_val_write(value, 0, &length);
	if (!json) {
		throw InvalidInputException("request_options contains a value that cannot be written as JSON");
	}
	std::string result(json, length);
	free(json);
	return result;
}

std::string BasicRequestPayload(const ProviderConfig &config, const std::string &prompt,
                                const CompletionOptions &options) {
	auto escaped_model = JsonEscape(config.model);
	if (config.protocol == "privacy_filter") {
		return "{\"text\":\"" + JsonEscape(prompt) + "\",\"model\":\"" + escaped_model + "\"}";
	}
	auto instruction = JsonInstruction(config, prompt, options);
	if (!instruction.empty()) {
		auto with_instruction = options;
		with_instruction.system_prompt += (options.system_prompt.empty() ? "" : "\n\n") + instruction;
		return BasicRequestPayload(config, prompt, with_instruction);
	}
	if (config.protocol == "anthropic_messages") {
		ValidateResponseSchema(options);
		auto format = NormalizeResponseFormat(options);
		if (format == "json_schema" && options.response_schema.empty()) {
			throw InvalidInputException(
			    "AI option \"response_schema\" must be provided when response_format is json_schema");
		}
		// The API requires a limit. Newer Claude models think by default and that counts towards it, so a small one
		// can end the request before the answer. Older models have lower maximums.
		auto default_max_tokens = ClaudeRejectsSamplingParameters(config.model) ? 16000 : 4096;
		auto max_tokens = options.has_max_tokens ? options.max_tokens : default_max_tokens;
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
			payload += ",\"output_config\":{\"format\":{\"type\":\"json_schema\",\"schema\":" +
			           SchemaForProvider(config.provider, config.model, options.response_schema).json + "}}";
		}
		if (options.on_text) {
			payload += ",\"stream\":true";
		}
		payload += ",\"messages\":[" + ChatTurnsJson(prompt, options, true) + "]}";
		return payload;
	}
	if (config.protocol == "ollama_chat") {
		auto payload = "{\"model\":\"" + escaped_model + "\",\"messages\":" + ChatMessagesJson(prompt, options) +
		               (options.on_text ? ",\"stream\":true" : ",\"stream\":false");
		auto format = OllamaFormatJson(options);
		if (!format.empty()) {
			payload += "," + format;
		}
		// Without this, Ollama drops the start of a prompt that is longer than the context and answers the rest.
		payload += ",\"truncate\":false";
		std::string model_options;
		auto add_option = [&](const std::string &name, const std::string &value) {
			model_options += (model_options.empty() ? "\"" : ",\"") + JsonEscape(name) + "\":" + value;
		};
		if (options.has_temperature) {
			add_option("temperature", JsonDouble(options.temperature));
		}
		if (options.has_max_tokens) {
			add_option("num_predict", std::to_string(options.max_tokens));
		}
		std::string error;
		auto extra = ReadYyjsonDocument(options.request_options, error);
		auto native =
		    extra ? duckdb_yyjson::yyjson_obj_get(duckdb_yyjson::yyjson_doc_get_root(extra.get()), "options") : nullptr;
		if (native) {
			if (!duckdb_yyjson::yyjson_is_obj(native)) {
				throw InvalidInputException("Ollama request_options.options must be a JSON object, for example "
				                            "'{\"options\":{\"num_ctx\":16384}}'");
			}
			duckdb_yyjson::yyjson_val *key;
			duckdb_yyjson::yyjson_val *value;
			size_t index, count;
			yyjson_obj_foreach(native, index, count, key, value) {
				auto name = YyjsonString(key);
				if (name == "temperature" || name == "num_predict") {
					throw InvalidInputException("Use temperature or max_tokens instead of Ollama option %s", name);
				}
				add_option(name, YyjsonToString(value));
			}
		}
		if (!model_options.empty()) {
			payload += ",\"options\":{" + model_options + "}";
		}
		payload += '}';
		return payload;
	}
	auto explicit_openai_prompt_cache = OpenAIUsesExplicitPromptCache(config, options);
	auto payload = "{\"model\":\"" + escaped_model +
	               "\",\"messages\":" + ChatMessagesJson(prompt, options, explicit_openai_prompt_cache);
	if (options.on_text) {
		payload += ",\"stream\":true";
		if (config.provider != "mistral") {
			// Mistral always reports usage at the end of a stream and does not document this field.
			payload += ",\"stream_options\":{\"include_usage\":true}";
		}
	}
	if (options.has_temperature && !ProviderOmitsSamplingParameters(config, options)) {
		payload += ",\"temperature\":" + JsonDouble(options.temperature);
	}
	if (options.has_max_tokens) {
		payload += TakesMaxCompletionTokens(config) ? ",\"max_completion_tokens\":" : ",\"max_tokens\":";
		payload += std::to_string(options.max_tokens);
	}
	std::string response_format;
	ValidateProviderResponseFormat(config, options);
	if (config.provider == "cohere") {
		response_format = CohereResponseFormatJson(config, options);
	} else {
		response_format = OpenAIResponseFormatJson(config, options);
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
		if (!native && ClaudeRejectsSamplingParameters(config.model) && (name == "top_p" || name == "top_k")) {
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
		     (name == "options" && config.protocol != "ollama_chat") || name == "truncate" || name == "format" ||
		     name == "prompt" || name == "text")) {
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
	payload.pop_back();
	if (config.protocol == "ollama_chat") {
		// BasicRequestPayload already merged "options" with the values it owns.
		yyjson_obj_foreach(root, index, count, key, value) {
			if (YyjsonString(key) != "options") {
				payload += ",\"" + JsonEscape(YyjsonString(key)) + "\":" + YyjsonToString(value);
			}
		}
		return payload + "}";
	}
	auto first = extra.find('{');
	auto last = extra.rfind('}');
	return payload + "," + extra.substr(first + 1, last - first - 1) + "}";
}

std::string EmbeddingDefaultModel(const std::string &provider) {
	auto spec = FindProviderSpec(provider);
	if (spec && !spec->embedding_model) {
		return "";
	}
	if (spec && spec->embedding_model[0] != '\0') {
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
	config.model = ResolveEmbeddingModel(config, options.model);
	if (config.model.empty()) {
		throw InvalidInputException("AI provider \"%s\" has no embedding model that every account can use. Pass "
		                            "model := ... with the model of your own endpoint, or use another provider.",
		                            config.provider);
	}
	ValidateResolvedProviderConfig(config, require_api_key);
	return config;
}

std::string EmbeddingEndpoint(const ProviderConfig &config) {
	auto path_end = UrlPathEnd(config.base_url);
	auto base_url = config.base_url.substr(0, path_end);
	auto endpoint =
	    config.protocol == "ollama_embed" ? base_url + "/api/embed" : OpenAIBaseUrl(base_url) + "/embeddings";
	return endpoint + config.base_url.substr(path_end);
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
	//! Gemini leaves out the index of the first entry, because its JSON has no fields with the value 0.
	int64_t index = 0;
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
		auto has_index = std::any_of(parsed_embeddings.begin(), parsed_embeddings.end(),
		                             [](const ParsedEmbeddingArray &parsed) { return parsed.has_index; });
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

//! Reads the token counts of an embedding response. An embedding only has input tokens, so one count is enough: Ollama
//! sends prompt_eval_count, and some gateways send only total_tokens.
void ReadEmbeddingUsage(duckdb_yyjson::yyjson_val *root, int64_t &prompt_tokens, int64_t &total_tokens) {
	prompt_tokens = FindYyjsonIntegerValue(root, "prompt_tokens");
	total_tokens = FindYyjsonIntegerValue(root, "total_tokens");
	if (prompt_tokens < 0 && total_tokens < 0) {
		total_tokens = YyjsonIntegerOrMissing(root, "prompt_eval_count");
	}
	if (prompt_tokens < 0) {
		prompt_tokens = total_tokens;
	}
}

std::vector<EmbeddingResult> ParseEmbeddingResults(const ProviderConfig &config, const HttpResponse &response,
                                                   idx_t expected_count) {
	// Keep one document alive for all array and usage lookups, including scalar fallback.
	std::string error;
	auto doc = ReadYyjsonDocument(response.body, error);
	if (!doc) {
		ThrowUnreadableReply(config, response, error);
	}
	auto root = duckdb_yyjson::yyjson_doc_get_root(doc.get());
	if (HasErrorObject(root)) {
		throw IOException("%s", ProviderErrorDetail(config, response));
	}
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
	int64_t prompt_tokens;
	int64_t total_tokens;
	ReadEmbeddingUsage(root, prompt_tokens, total_tokens);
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

//! Where a key may go. Environment base URLs and the provider's built-in endpoint are set by the process owner.
std::string CredentialOrigin(const std::string &provider, const std::string &secret_base_url) {
	return ConfiguredOrigin(provider,
	                        secret_base_url.empty() ? ResolveBaseUrl(ProviderDefaults(provider)) : secret_base_url);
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
	auto credential_origin =
	    CredentialOrigin(config.provider, options.api_key.empty() ? std::string() : options.api_key_base_url);
	if (origin == credential_origin) {
		return;
	}
	auto operator_hosts = GetEnv("DUCKDB_AI_ALLOWED_HOSTS");
	if (!operator_hosts.empty() && UrlAllowedByList(endpoint, operator_hosts)) {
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

//! Whether the message holds the result of a tool that the provider ran itself.
bool IsToolResult(duckdb_yyjson::yyjson_val *message) {
	std::string value;
	return (YyjsonDirectString(message, "role", value) && value == "tool") ||
	       YyjsonDirectString(message, "tool_call_id", value);
}

bool CallsTool(duckdb_yyjson::yyjson_val *message) {
	return duckdb_yyjson::yyjson_arr_size(YyjsonObjectGet(message, "tool_calls")) > 0 ||
	       duckdb_yyjson::yyjson_is_obj(YyjsonObjectGet(message, "function_call"));
}

//! The answer of a chat completion. Mistral sends a list of messages when it ran a tool itself: the call, the tool's
//! result and the answer.
bool ExtractChoiceText(duckdb_yyjson::yyjson_val *choice, std::string &result) {
	auto messages = YyjsonObjectGet(choice, "messages");
	if (!duckdb_yyjson::yyjson_is_arr(messages)) {
		return ExtractMessageContentText(YyjsonObjectGet(choice, "message"), result);
	}
	std::string combined;
	bool found_text = false;
	duckdb_yyjson::yyjson_val *message;
	size_t index, count;
	yyjson_arr_foreach(messages, index, count, message) {
		std::string text;
		if (!IsToolResult(message) && ExtractMessageContentText(message, text)) {
			combined += text;
			found_text = true;
		}
	}
	if (found_text) {
		result = std::move(combined);
	}
	return found_text;
}

//! Whether the model ended its answer itself. Together reports "eos".
bool EndsAnswer(const std::string &reason) {
	return reason == "stop" || reason == "eos" || reason == "end_turn" || reason == "stop_sequence";
}

//! Whether a message has no content at all. OpenAI-compatible servers send null, and Gemini leaves out the field.
bool HasNoContent(duckdb_yyjson::yyjson_val *message) {
	auto content = YyjsonObjectGet(message, "content");
	return duckdb_yyjson::yyjson_is_obj(message) && (!content || duckdb_yyjson::yyjson_is_null(content));
}

//! Why the provider ended the response, in its own words.
std::string ResponseStopReason(const ProviderConfig &config, duckdb_yyjson::yyjson_val *root) {
	std::string reason;
	if (config.protocol == "anthropic_messages") {
		YyjsonDirectString(root, "stop_reason", reason);
	} else if (config.protocol == "ollama_chat") {
		auto message = YyjsonObjectGet(root, "message");
		std::string text;
		YyjsonDirectString(root, "done_reason", reason);
		YyjsonDirectString(message, "content", text);
		// Ollama reports "stop" for a tool too.
		if (EndsAnswer(reason) && IsBlank(text) && CallsTool(message)) {
			return "tool_calls";
		}
	} else if (config.protocol == "responses") {
		YyjsonDirectString(root, "status", reason);
	} else if (config.protocol == "gemini_decisions") {
		// A filter blocked the input, so there are no answers.
		auto feedback = YyjsonObjectGet(root, "prompt_feedback");
		std::string detail;
		if (YyjsonDirectString(feedback, "block_reason", reason) && !reason.empty()) {
			reason = "content_filter: " + reason;
			if (YyjsonDirectString(feedback, "block_reason_message", detail) && !detail.empty()) {
				reason += ": " + TruncateErrorBody(detail);
			}
		}
	} else {
		auto choice = YyjsonArrayGet(YyjsonObjectGet(root, "choices"), 0);
		auto message = YyjsonObjectGet(choice, "message");
		YyjsonDirectString(choice, "finish_reason", reason);
		std::string text;
		if (ExtractChoiceText(choice, text) && !IsBlank(text)) {
			return reason;
		}
		// OpenAI's models decline in their own words, in place of the content.
		std::string refusal;
		if (YyjsonDirectString(message, "refusal", refusal) && !refusal.empty()) {
			return "refusal: " + TruncateErrorBody(refusal);
		}
		// OpenAI reports "stop" for a tool that the request forces.
		if (EndsAnswer(reason) && CallsTool(message)) {
			return "tool_calls";
		}
		// vLLM sends null content when the model never ended its reasoning.
		std::string reasoning;
		std::string reasoning_content;
		YyjsonDirectString(message, "reasoning", reasoning);
		YyjsonDirectString(message, "reasoning_content", reasoning_content);
		if (EndsAnswer(reason) && HasNoContent(message) && !(reasoning.empty() && reasoning_content.empty())) {
			return "reasoning_only";
		}
	}
	return reason;
}

//! Whether the reply has the usual fields and no text in them. Anthropic sends no content blocks, or only its reasoning
//! and the tools that it ran.
bool HasNoText(const ProviderConfig &config, duckdb_yyjson::yyjson_val *root) {
	if (config.protocol != "anthropic_messages") {
		auto parent = config.protocol == "ollama_chat" ? root : YyjsonArrayGet(YyjsonObjectGet(root, "choices"), 0);
		return HasNoContent(YyjsonObjectGet(parent, "message"));
	}
	auto content = YyjsonObjectGet(root, "content");
	if (!duckdb_yyjson::yyjson_is_arr(content)) {
		return false;
	}
	duckdb_yyjson::yyjson_val *block;
	size_t index, count;
	yyjson_arr_foreach(content, index, count, block) {
		std::string type;
		YyjsonDirectString(block, "type", type);
		if (type != "thinking" && type != "redacted_thinking" && type != "server_tool_use" && type != "mcp_tool_use" &&
		    type != "container_upload" && !EndsWith(type, "_tool_result")) {
			return false;
		}
	}
	return true;
}

//! The error for a response that ended before a usable answer, or an empty string. Such a response can still hold
//! text: the start of an answer that was cut off, declined halfway, or that does not match the schema.
std::string IncompleteAnswerError(const std::string &reason, bool has_text = true) {
	// Ollama and OpenAI-compatible APIs report "length"; Anthropic reports "max_tokens".
	if (reason == "length" || reason == "max_tokens") {
		return "AI provider response stopped because max_tokens was reached; raise max_tokens or request a shorter "
		       "response";
	}
	// Mistral reports "model_length".
	if (reason == "model_context_window_exceeded" || reason == "model_length") {
		return "AI provider response stopped because the model's context window is full; shorten the input";
	}
	// The text so far only announces the tool call. Anthropic pauses a turn when a server tool ran too many times.
	if (reason == "tool_calls" || reason == "tool_use" || reason == "function_call" || reason == "pause_turn") {
		return "AI provider response stopped for a tool (" + reason +
		       ") before the answer was complete; use ai_provider_call to run tools and continue the conversation";
	}
	// Gemini and OpenAI add a detail, as in "content_filter: SAFETY". Z.AI reports "sensitive".
	if (StartsWith(reason, "refusal") || reason == "sensitive" || StartsWith(reason, "content_filter")) {
		return "AI provider declined to answer (" + reason + "); change the prompt or use another model";
	}
	if (reason == "schema_enforcement_failed") {
		return "AI provider response does not match response_schema; try again or simplify the schema";
	}
	if (reason == "reasoning_only") {
		return "AI provider response contained only reasoning and no answer; raise max_tokens or lower the model's "
		       "reasoning effort";
	}
	// OpenRouter and Mistral report "error", DeepSeek "insufficient_system_resource" or "aborted", Z.AI
	// "network_error" and Anthropic "server_timeout". vLLM and SGLang report "abort" when the server drops a request
	// ("server_interrupted" for Kimi K3), and vLLM "repetition" when it stops a model that repeats itself. Gemini
	// reports a tool call that it rejected, for example "function_call_filter: MALFORMED_FUNCTION_CALL". An unknown
	// reason only matters when there is no text.
	auto name = LowerAscii(reason);
	if (reason == "error" || reason == "insufficient_system_resource" || reason == "aborted" || reason == "abort" ||
	    reason == "server_interrupted" || reason == "repetition" || reason == "network_error" ||
	    reason == "server_timeout" || StartsWith(name, "function_call_filter") || name == "malformed_function_call" ||
	    name == "unexpected_tool_call" || (!has_text && !reason.empty() && !EndsAnswer(reason))) {
		return "AI provider stopped before the answer was complete (" + reason + "); try again or use another model";
	}
	return "";
}

//! Where a gateway with another reply shape can have the answer, or null. A reply with the usual fields has no answer
//! elsewhere: its other texts are citations, tool arguments or a prompt that an error repeats.
duckdb_yyjson::yyjson_val *UnusualAnswer(const ProviderConfig &config, duckdb_yyjson::yyjson_val *root) {
	if (HasErrorObject(root)) {
		return nullptr;
	}
	if (config.protocol == "anthropic_messages" || config.protocol == "ollama_chat") {
		return YyjsonObjectGet(root, config.protocol == "ollama_chat" ? "message" : "content") ? nullptr : root;
	}
	auto choices = YyjsonObjectGet(root, "choices");
	auto choice = YyjsonArrayGet(choices, 0);
	return !choices                                                                    ? root
	       : YyjsonObjectGet(choice, "message") || YyjsonObjectGet(choice, "messages") ? nullptr
	                                                                                   : choice;
}

//! The masked text of a Privacy Filter service. Texts elsewhere in the reply can be the originals that it found.
bool ExtractRedactedText(duckdb_yyjson::yyjson_val *object, std::string &result) {
	return YyjsonDirectString(object, "redacted_text", result) || YyjsonDirectString(object, "masked_text", result) ||
	       YyjsonDirectString(object, "text", result) || YyjsonDirectString(object, "output", result);
}

std::string ExtractCompletionText(const ProviderConfig &config, duckdb_yyjson::yyjson_val *root,
                                  const HttpResponse &response) {
	std::string value;
	if (config.protocol == "privacy_filter") {
		if (ExtractRedactedText(root, value) || FindYyjsonStringField(root, "redacted_text", value) ||
		    FindYyjsonStringField(root, "masked_text", value) ||
		    ExtractRedactedText(YyjsonObjectGet(root, "result"), value) ||
		    ExtractRedactedText(YyjsonObjectGet(root, "data"), value)) {
			return value;
		}
	} else if (config.protocol == "ollama_chat") {
		if (YyjsonDirectString(YyjsonObjectGet(root, "message"), "content", value) ||
		    FindYyjsonStringField(UnusualAnswer(config, root), "content", value)) {
			return value;
		}
	} else if (config.protocol == "anthropic_messages") {
		if (ExtractMessageContentText(root, value) ||
		    FindYyjsonStringField(UnusualAnswer(config, root), "text", value)) {
			return value;
		}
	} else {
		if (ExtractChoiceText(YyjsonArrayGet(YyjsonObjectGet(root, "choices"), 0), value) ||
		    FindYyjsonStringField(UnusualAnswer(config, root), "content", value)) {
			return value;
		}
	}
	auto reason = ResponseStopReason(config, root);
	if (!reason.empty() && (HasNoText(config, root) || !IncompleteAnswerError(reason).empty())) {
		// Empty, declined, or nothing but reasoning fit in the token limit. Return no text so the caller reports the
		// reason and keeps the token counts, instead of failing here as an unreadable response.
		return std::string();
	}
	if (HasErrorObject(root)) {
		throw IOException("%s", ProviderErrorDetail(config, response));
	}
	throw IOException("AI provider response did not contain a supported completion text field: %s",
	                  ErrorBodySnippet(config, response.body));
}

//! Reasoning models served by llama.cpp, vLLM, LM Studio and some gateways put their reasoning inline, in front of the
//! answer. It is not part of the answer, so it is removed. The chat template of many models opens the block in the
//! prompt, and then the reply has only the closing tag. A reply that ends inside the block is unfinished. The prompt
//! does not include the system prompt, which can ask for the tags.
std::string StripReasoning(const std::string &text, const std::string &prompt, bool &unfinished) {
	auto start = text.find_first_not_of(" \t\r\n");
	if (start == std::string::npos) {
		return text;
	}
	auto answer_after = [&](size_t end) {
		auto answer = text.find_first_not_of(" \t\r\n", end);
		return answer == std::string::npos ? std::string() : text.substr(answer);
	};
	for (auto &tag : REASONING_TAGS) {
		if (text.compare(start, std::strlen(tag.open), tag.open) != 0) {
			continue;
		}
		auto end = text.find(tag.close, start);
		unfinished = end == std::string::npos;
		return unfinished ? std::string() : answer_after(end + std::strlen(tag.close));
	}
	for (auto &tag : REASONING_TAGS) {
		auto end = text.find(tag.close);
		// An answer can also be about such a tag: it quotes the tag, has both tags or repeats the text of the prompt.
		if (end == std::string::npos || text.find(tag.open) < end || prompt.find(tag.close) != std::string::npos ||
		    (end > 0 && std::strchr("`\"'", text[end - 1]))) {
			continue;
		}
		return answer_after(end + std::strlen(tag.close));
	}
	return text;
}

std::string NativeResponseJson(const ProviderConfig &config, const HttpResponse &response) {
	auto &body = response.body;
	std::string error;
	auto doc = ReadYyjsonDocument(body, error);
	if (doc) {
		return body;
	}
	// Buffer SSE for SQL callers; preserve event objects and reasoning/tool deltas.
	std::string line, data, events = "[";
	bool first = true, done = false, stream = false;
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
			auto failure = response;
			failure.body = data;
			throw IOException("%s", ProviderErrorDetail(config, failure));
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
		stream = stream || StartsWith(line, "data:") || StartsWith(line, "event:") || StartsWith(line, ":");
		if (end == std::string::npos) {
			break;
		}
		position = end + 1;
		if (body[end] == '\r' && position < body.size() && body[position] == '\n') {
			position++;
		}
	}
	flush();
	if (!stream) {
		ThrowUnreadableReply(config, response, error);
	}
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
		    !YyjsonDirectDouble(object, YyjsonString(key).c_str(), probability) ||
		    !WithinDecisionRange(probability, 1)) {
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
			if (!YyjsonDirectDouble(answer, "noul", value) || !WithinDecisionRange(value, 1)) {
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
			    (!YyjsonDirectDouble(answer, "confidence", confidence) || !WithinDecisionRange(confidence, 1))) {
				return false;
			}
		} else if (type == "score") {
			double score;
			if (!YyjsonDirectDouble(answer, "score", score) || !WithinDecisionRange(score, 9) ||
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

CompletionResult ParseCompletionResult(const ProviderConfig &config, const HttpResponse &response, bool native = false,
                                       const std::string &prompt = std::string()) {
	std::string error;
	auto body = native ? NativeResponseJson(config, response) : response.body;
	auto doc = ReadYyjsonDocument(body, error);
	if (!doc) {
		ThrowUnreadableReply(config, response, error);
	}
	auto root = duckdb_yyjson::yyjson_doc_get_root(doc.get());

	CompletionResult result;
	if (native && (!root || !duckdb_yyjson::yyjson_is_obj(root))) {
		throw IOException("Provider response must be a JSON object");
	}
	if (native && config.protocol == "cloudflare_decision") {
		// Workers AI wraps model output in {"result": ..., "success": ..., "errors": [...]}.
		auto success = YyjsonObjectGet(root, "success");
		if (success && duckdb_yyjson::yyjson_is_false(success)) {
			throw IOException("%s", ProviderErrorDetail(config, response));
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
		} else if (!duckdb_yyjson::yyjson_is_obj(answers) && ResponseStopReason(config, root).empty()) {
			throw IOException("Decision model response must contain an answers object");
		}
	}
	if (native && HasErrorObject(root)) {
		throw IOException("%s", ProviderErrorDetail(config, response));
	}
	result.finish_reason = ResponseStopReason(config, root);
	if (native) {
		result.text = body;
	} else {
		bool unfinished = false;
		result.text = StripReasoning(ExtractCompletionText(config, root, response), prompt, unfinished);
		if (unfinished && IncompleteAnswerError(result.finish_reason).empty()) {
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
		return result;
	}
	if (config.protocol == "ollama_chat") {
		result.prompt_tokens = YyjsonIntegerOrMissing(root, "prompt_eval_count");
		result.completion_tokens = YyjsonIntegerOrMissing(root, "eval_count");
		result.cached_prompt_tokens = YyjsonIntegerOrMissing(root, "prompt_eval_cached_count");
		if (result.prompt_tokens >= 0 && result.completion_tokens >= 0) {
			result.total_tokens = CheckedTokenSum({result.prompt_tokens, result.completion_tokens});
		}
		return result;
	}
	auto usage = YyjsonObjectGet(root, "usage");
	result.prompt_tokens = YyjsonIntegerOrMissing(usage, "prompt_tokens");
	result.completion_tokens = YyjsonIntegerOrMissing(usage, "completion_tokens");
	result.total_tokens = YyjsonIntegerOrMissing(usage, "total_tokens");
	auto prompt_token_details = YyjsonObjectGet(usage, "prompt_tokens_details");
	result.cached_prompt_tokens = YyjsonIntegerOrMissing(prompt_token_details, "cached_tokens");
	result.cache_creation_prompt_tokens = YyjsonIntegerOrMissing(prompt_token_details, "cache_write_tokens");
	// Gemini leaves out a count of 0, so a reply without an answer can have only the total, which includes the
	// thinking.
	if (result.completion_tokens < 0 && result.prompt_tokens >= 0 && result.total_tokens >= result.prompt_tokens) {
		result.completion_tokens = result.total_tokens - result.prompt_tokens;
	}
	// Gemini and Grok count thinking only in the total, although it costs the same as other output.
	if (result.prompt_tokens >= 0 && result.completion_tokens >= 0 &&
	    result.total_tokens - result.prompt_tokens > result.completion_tokens) {
		auto uncounted = result.total_tokens - result.prompt_tokens - result.completion_tokens;
		auto thinking = YyjsonIntegerOrMissing(YyjsonObjectGet(usage, "completion_tokens_details"), "reasoning_tokens");
		if (thinking < 0 && LowerAscii(config.model).find("gemini-") != std::string::npos) {
			thinking = uncounted;
		}
		if (thinking > 0 && thinking <= uncounted) {
			result.completion_tokens += thinking;
		}
	}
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
	}
	return result;
}

//! Reported as an error after parsing so the usage event keeps the tokens the provider charged for.
void RequireCompleteAnswer(const CompletionResult &result) {
	auto error = IncompleteAnswerError(result.finish_reason, !result.text.empty());
	if (!error.empty()) {
		throw IOException("%s", error);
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
	auto model = LowerAscii(WithoutSnapshotDate(config.model));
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
			if (config.provider == "openai" && result.prompt_tokens > 272000 &&
			    (OpenAIExplicitCacheModel(model) || model == "gpt-5.5" || model == "gpt-5.4")) {
				price.input_token_price_per_million *= 2;
				price.output_token_price_per_million *= 1.5;
			}
			if (config.provider == "xai" && result.prompt_tokens >= 200000) {
				price.input_token_price_per_million *= 2;
				price.output_token_price_per_million *= 2;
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
	if (!has_output_price && IsDecisionProtocol(config.protocol)) {
		// Decisions are charged by their input, so a price for it is enough.
		output_price = 0;
		has_output_price = true;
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
	auto cache_rates = FindPromptCacheRates(config.model, config.protocol);
	auto input_cost = static_cast<double>(billable_prompt_tokens) * input_price;
	input_cost += static_cast<double>(cached_prompt_tokens) * input_price * cache_rates.read;
	input_cost += static_cast<double>(cache_creation_prompt_tokens) * input_price * cache_rates.write;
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
			EmbeddingResult result {};
			ReadEmbeddingUsage(root, result.prompt_tokens, result.total_tokens);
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

std::string LogTags(const CompletionOptions &options) {
	auto tags = options.log_tags.empty() ? GetEnv("DUCKDB_AI_LOG_TAGS") : options.log_tags;
	return tags.empty() && !options.tenant.empty() ? "tenant=" + options.tenant : tags;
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
	event.tags = LogTags(options);
	event.tenant = options.tenant;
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
			         ExplicitRetryCount(options), RetryBackoffMs(options), options.client_context);
			return;
		}
		UsageLogJob job;
		job.url = log_endpoint;
		job.payload = std::move(payload);
		job.headers = {"Content-Type: application/json"};
		job.timeout_seconds = TimeoutSeconds(options);
		job.retry_count = ExplicitRetryCount(options);
		job.retry_backoff_ms = RetryBackoffMs(options);
		EnqueueUsageLog(RuntimeState(options), std::move(job));
	} catch (InterruptException &) {
		// A strict log POST runs inside the query, so a cancellation or timeout during it stops the query.
		throw;
	} catch (std::exception &ex) {
		if (log_strict) {
			throw IOException("%s: %s", error_prefix, ErrorMessage(ex));
		}
		auto &state = RuntimeState(options);
		std::lock_guard<std::mutex> lock(state.usage_log_mutex);
		state.dropped_usage_log_events++;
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

std::string OtlpBoolAttribute(const std::string &key, bool value) {
	return "{\"key\":\"" + JsonEscape(key) + "\",\"value\":{\"boolValue\":" + (value ? "true" : "false") + "}}";
}

std::string OtlpLogPayload(const std::string &event, const std::string &function_name, const std::string &query_id,
                           const std::string &provider, const std::string &protocol, const std::string &model,
                           const std::string &log_tags, const std::string &text_name, const std::string &text_value,
                           const std::string &extra_text_name, const std::string &extra_text_value, bool include_text,
                           const std::vector<std::pair<std::string, int64_t>> &metrics, bool cache_hit,
                           double estimated_cost_usd) {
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
	AppendJsonAttribute(attributes, wrote_attribute, OtlpBoolAttribute("ai.cache_hit", cache_hit));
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

	// Some collectors drop a record without a time.
	auto now = std::chrono::system_clock::now().time_since_epoch();
	auto time = std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
	return std::string("{\"resourceLogs\":[{\"resource\":{\"attributes\":[") +
	       OtlpStringAttribute("service.name", "duckdb_ai") +
	       "]},\"scopeLogs\":[{\"scope\":{\"name\":\"duckdb_ai\"},\"logRecords\":[{\"timeUnixNano\":\"" + time +
	       "\",\"observedTimeUnixNano\":\"" + time +
	       "\",\"severityNumber\":9,\"severityText\":\"INFO\",\"body\":{\"stringValue\":\"" + JsonEscape(event) +
	       "\"},\"attributes\":[" + attributes + "]}]}]}]}";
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
		    {"ai.prompt_chars", Utf8CharacterCount(prompt)},
		    {"ai.response_chars", Utf8CharacterCount(result.text)},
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
		                         result.text, include_text, metrics, result.cache_hit, estimated_cost_usd);
	} else {
		payload = std::string("{") + "\"extension\":\"duckdb_ai\"," + "\"event\":\"ai_completion\"," +
		          "\"function_name\":\"" + JsonEscape(options.function_name) + "\"," + "\"query_id\":\"" +
		          JsonEscape(options.query_id) + "\"," + "\"provider\":\"" + JsonEscape(config.provider) + "\"," +
		          "\"protocol\":\"" + JsonEscape(config.protocol) + "\"," + "\"model\":\"" + JsonEscape(config.model) +
		          "\"," + "\"prompt_chars\":" + std::to_string(Utf8CharacterCount(prompt)) + "," +
		          "\"response_chars\":" + std::to_string(Utf8CharacterCount(result.text)) + "," +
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
		    {"ai.input_chars", Utf8CharacterCount(input)},
		    {"ai.dimensions", static_cast<int64_t>(result.values.size())},
		    {"ai.prompt_tokens", result.prompt_tokens},
		    {"ai.total_tokens", result.total_tokens},
		    {"ai.elapsed_ms", result.elapsed_ms},
		    {"ai.retries", result.retries},
		    {"http.status_code", result.http_status},
		};
		payload = OtlpLogPayload("ai_embedding", options.function_name, options.query_id, config.provider,
		                         config.protocol, config.model, log_tags, "ai.input", input, "", "", include_text,
		                         metrics, result.cache_hit, estimated_cost_usd);
	} else {
		payload = std::string("{") + "\"extension\":\"duckdb_ai\"," + "\"event\":\"ai_embedding\"," +
		          "\"function_name\":\"" + JsonEscape(options.function_name) + "\"," + "\"query_id\":\"" +
		          JsonEscape(options.query_id) + "\"," + "\"provider\":\"" + JsonEscape(config.provider) + "\"," +
		          "\"protocol\":\"" + JsonEscape(config.protocol) + "\"," + "\"model\":\"" + JsonEscape(config.model) +
		          "\"," + "\"input_chars\":" + std::to_string(Utf8CharacterCount(input)) + "," +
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
		record_failure(ErrorMessage(ex));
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
                                     const CompletionOptions &options, const ProviderCapabilities &capabilities) {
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

//! Tells the calls that wait for a request why it ended. A reason that is only about this call, such as a cancelled
//! query, a deadline or a budget, does not fail them.
void FailLookup(ResponseLookup &lookup, const std::exception &ex, const CompletionOptions &options) {
	auto transport = dynamic_cast<const TransportException *>(&ex);
	if (dynamic_cast<const InterruptException *>(&ex) || dynamic_cast<const DeadlineException *>(&ex) ||
	    dynamic_cast<const CallLimitException *>(&ex) || (transport && StoppedByDeadline(options, transport->code))) {
		lookup.Abandon();
		return;
	}
	auto timed_out = transport && transport->code == CURLE_OPERATION_TIMEDOUT;
	lookup.Fail(ErrorMessage(ex), timed_out ? TimeoutSeconds(options) : 0);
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
	auto key = ResponseCacheKeyPrefix(operation, config, endpoint, options) + payload;
	while (!lookup.Begin(key, options, response, dimensions)) {
		if (lookup.owner) {
			try {
				response =
				    ProviderHttpPost(config, operation == "embedding", endpoint, payload,
				                     RequestHeaders(config, endpoint, options), options, estimated_tokens, retries_out);
				lookup.Publish(response, options);
			} catch (std::exception &ex) {
				FailLookup(lookup, ex, options);
				throw;
			}
			break;
		}
		if (lookup.Wait(options, response)) {
			break;
		}
	}
	cache_key_out = std::move(key);
	return response;
}

//! The provider rejected a request with several texts, and a request with fewer texts can work.
class EmbeddingsRejectedException : public std::runtime_error {
public:
	EmbeddingsRejectedException(const std::string &error, const HttpResponse &response, bool known_reason_p)
	    : std::runtime_error(error), status(response.status), retries(response.retries), known_reason(known_reason_p) {
	}

	long status;
	int64_t retries;
	//! The request is too large, or the model has no vector for one of the texts.
	bool known_reason;
};

bool FewerTextsHelp(long status, const std::string &error) {
	if (status == 413) {
		return true;
	}
	auto message = LowerAscii(error);
	if (ContainsAnyOf(message, {"payload too large", "request too large", "maximum context"})) {
		return true;
	}
	// Providers word this limit differently. A 429 can also say "too many tokens", but there splitting does not help.
	return (status == 400 || status == 422 || status == 500) &&
	       (HasNoVectorForText(error) ||
	        ContainsAnyOf(message,
	                      {"batch size", "in one batch", "split into more batches", "too many inputs", "too many texts",
	                       "too many tokens", "tokens per request", "number of inputs", "maxitems"}));
}

//! Issue one batched embedding request and record per-input usage events. With isolate, a rejection for a reason that
//! the extension does not know is left to the caller as well.
std::vector<EmbeddingResult> EmbedBatchRequest(const ProviderConfig &config, const std::string &endpoint,
                                               const std::vector<std::string> &inputs, const CompletionOptions &options,
                                               bool isolate) {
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
			RecordFailedEmbeddingUsageEvent(config, input, options, 0, ErrorMessage(ex), retries);
		}
		throw;
	}
	if (response.status < 200 || response.status >= 300) {
		auto error = ProviderErrorDetail(config, response);
		auto known_reason = FewerTextsHelp(response.status, error);
		if (inputs.size() > 1 && (known_reason || (isolate && (response.status == 400 || response.status == 422)))) {
			throw EmbeddingsRejectedException(error, response, known_reason);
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
			RecordFailedEmbeddingUsageEvent(config, input, options, response.status, ErrorMessage(ex),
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
	auto capabilities = GetProviderCapabilities(options);
	ValidateCompletionRequestLimits(payload, payload, options, capabilities);
	return ProfileTokenEstimate(payload, capabilities.token_estimate_multiplier);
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
	ModelPrice price;
	if (!TryFindTaskPrice(provider, model, operation, price)) {
		return -1;
	}
	if (operation == "embedding") {
		if (output || reads || writes) {
			throw InvalidInputException("Embedding estimates require zero output, cache read and cache write tokens");
		}
		return static_cast<double>(input) * price.input_token_price_per_million / 1000000.0;
	}
	ProviderConfig config {};
	config.provider = price.provider;
	config.model = price.model;
	if (price.operation == "decision") {
		if (config.provider == "gemini" && (output || reads || writes)) {
			throw InvalidInputException(
			    "Gemini decision estimates require zero output, cache read and cache write tokens");
		}
		config.protocol = config.provider + "_decisions";
	} else if (operation == "fields") {
		config.protocol = "cloudflare_decision";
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

std::string ErrorMessage(const std::exception &ex) {
	return ErrorData(ex).RawMessage();
}

int64_t Utf8CharacterCount(const std::string &text) {
	return Utf8Length(text);
}

bool WithinDecisionRange(double &value, double maximum) {
	constexpr double ROUNDING = 0.001;
	if (!std::isfinite(value) || value < -ROUNDING || value > maximum + ROUNDING) {
		return false;
	}
	value = std::min(std::max(value, 0.0), maximum);
	return true;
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
		return YyjsonDirectDouble(answer, "noul", probability) && WithinDecisionRange(probability, 1);
	}
	return false;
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

double EvalCost(const ProviderConfig &config, const CompletionOptions &options, const CompletionResult &result) {
	return EstimateCompletionCostUsd(config, options, result);
}

ModelIdentity DescribeModel(const CompletionOptions &options) {
	bool embedding = options.function_name == "ai_embed" || options.function_name == "ai_similarity";
	auto config = embedding ? ResolveEmbeddingProviderConfig(options, false) : ResolveProviderConfig(options, false);
	return {config.provider, config.model};
}

ProviderCheck CheckProvider(const CompletionOptions &options) {
	bool embedding = options.function_name == "ai_embed" || options.function_name == "ai_similarity";
	ProviderCheck check;
	try {
		// Fill these first, so they are reported even when the provider does not support this kind of call.
		auto defaults = ProviderDefaults(options.provider);
		check.provider = defaults.provider;
		auto config =
		    embedding ? ResolveEmbeddingProviderConfig(options, false) : ResolveProviderConfig(options, false);
		check.model = config.model;
		check.base_url = DisplayUrl(config.base_url);
		if (!options.api_key.empty()) {
			check.api_key = "secret";
		} else if (!config.api_key.empty()) {
			check.api_key = "environment";
		} else {
			check.api_key = config.requires_api_key ? "missing" : "not needed";
		}
		ValidateResolvedProviderConfig(config, true);
		if (config.model.empty()) {
			throw InvalidInputException("No model is configured. Pass model := ... or SET duckdb_ai_model.");
		}
		auto endpoint = embedding ? EmbeddingEndpoint(config) : RequestEndpoint(config);
		EnforceAllowedHost(endpoint, options);
		EnforceCredentialHost(config, endpoint, options);
	} catch (InterruptException &) {
		throw;
	} catch (std::exception &ex) {
		check.problem = ErrorMessage(ex);
	}
	return check;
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
	return ProviderLimits(
	    embedding ? ResolveEmbeddingProviderConfig(options, false) : ResolveProviderConfig(options, false), options);
}

namespace {

//! Reads the JSON options of an external model. The root of the document is an object.
YyjsonDocPtr ReadModelProfileOptions(const std::string &json) {
	std::string error;
	auto document = ReadYyjsonDocument(json, error);
	auto root = document ? duckdb_yyjson::yyjson_doc_get_root(document.get()) : nullptr;
	if (!root || !duckdb_yyjson::yyjson_is_obj(root)) {
		throw InvalidInputException("External model options must be a JSON object%s",
		                            error.empty() ? "" : ": " + error);
	}
	return document;
}

void ApplyModelProfileLimits(duckdb_yyjson::yyjson_val *root, ProviderCapabilities &capabilities) {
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

ProviderCapabilities ProviderLimits(const ProviderConfig &config, const CompletionOptions &options) {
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
	} else if (config.protocol == "openai_embeddings") {
		// Documented maximum number of texts per embedding request.
		if (config.provider == "dashscope") {
			capabilities.max_batch_inputs = 10;
		} else if (config.provider == "cohere") {
			capabilities.max_batch_inputs = 96;
		} else if (config.provider == "gemini" || config.provider == "cloudflare") {
			capabilities.max_batch_inputs = 100;
		} else if (config.provider == "zai") {
			capabilities.max_batch_inputs = 64;
		}
	}
	if (!options.model_options.empty()) {
		auto document = ReadModelProfileOptions(options.model_options);
		ApplyModelProfileLimits(duckdb_yyjson::yyjson_doc_get_root(document.get()), capabilities);
	}
	return capabilities;
}

} // namespace

bool SecretBelongsTo(const std::string &provider, const std::string &secret_base_url, const std::string &base_url) {
	auto origin = ConfiguredOrigin(provider, base_url);
	return !origin.empty() && origin == CredentialOrigin(provider, secret_base_url);
}

void ApplyModelProfileOptions(CompletionOptions &options) {
	if (options.model_options.empty()) {
		return;
	}
	auto document = ReadModelProfileOptions(options.model_options);
	auto root = duckdb_yyjson::yyjson_doc_get_root(document.get());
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

void ValidateModelProfileOptions(const std::string &json) {
	static const vector<string> prices = {"input_token_price_per_million", "output_token_price_per_million"};
	static const vector<string> limits = {"max_batch_inputs",          "max_inputs",           "max_batch_tokens",
	                                      "max_request_bytes",         "context_size",         "max_input_tokens",
	                                      "token_estimate_multiplier", "embedding_dimensions", "native_batch_support"};
	auto document = ReadModelProfileOptions(json);
	auto root = duckdb_yyjson::yyjson_doc_get_root(document.get());
	size_t index;
	size_t count;
	duckdb_yyjson::yyjson_val *key;
	duckdb_yyjson::yyjson_val *value;
	yyjson_obj_foreach(root, index, count, key, value) {
		std::string name(duckdb_yyjson::yyjson_get_str(key), duckdb_yyjson::yyjson_get_len(key));
		if (std::find(prices.begin(), prices.end(), name) != prices.end()) {
			if (!duckdb_yyjson::yyjson_is_num(value)) {
				throw InvalidInputException("External model option \"%s\" must be a finite non-negative number", name);
			}
		} else if (std::find(limits.begin(), limits.end(), name) == limits.end() && name != "native_batch_jobs") {
			auto supported = limits;
			supported.insert(supported.end(), prices.begin(), prices.end());
			throw InvalidInputException("Unsupported external model option \"%s\" in options.%s\nSupported options: %s",
			                            name, StringUtil::CandidatesErrorMessage(supported, name, "Did you mean", 3),
			                            StringUtil::Join(supported, ", "));
		}
	}
	CompletionOptions options;
	options.model_options = json;
	ApplyModelProfileOptions(options);
	ProviderCapabilities capabilities;
	ApplyModelProfileLimits(root, capabilities);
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
	ValidateCompletionRequestLimits(prompt, payload, options, ProviderLimits(config, options));
	return payload;
}

CompletionResult Complete(const std::string &prompt, const std::string &model, const std::string &provider) {
	CompletionOptions options;
	options.model = model;
	options.provider = provider;
	return Complete(prompt, options);
}

namespace {

//! What a failed request means for the next model of a fallback list.
struct AttemptOutcome {
	//! The provider failed or declined, so another model may answer. False for a problem with the call itself.
	bool try_next = false;
	//! The provider could not serve the request at all: an outage, a rate limit or a timeout.
	bool unavailable = false;
	//! The provider answered this call, even if the answer cannot be used. False for a cached answer.
	bool replied = false;
};

//! The one path for every text request: build and check the payload, fetch it (or a cached copy), parse it, and
//! record exactly one usage event whether it succeeds or fails. Cancellation is never recorded as a failure.
CompletionResult RunTextRequest(const std::string &prompt, ProviderConfig config, CompletionOptions request_options,
                                bool redaction, const std::function<void(const CompletionResult &)> &validate_result,
                                AttemptOutcome &outcome) {
	const bool native = request_options.function_name == "ai_provider_call" || IsDecisionProtocol(config.protocol);
	auto endpoint = native && !request_options.api.empty() && request_options.api != "chat" ? config.base_url
	                                                                                        : RequestEndpoint(config);
	std::string payload;
	int64_t estimated_tokens = 0;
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
		auto capabilities = ProviderLimits(config, request_options);
		ValidateCompletionRequestLimits(prompt, payload, request_options, capabilities);
		estimated_tokens =
		    redaction ? EstimateTokenCount(prompt) : EstimatedCompletionTokens(prompt, request_options, capabilities);
		EnforceAllowedHost(endpoint, request_options);
	} catch (std::exception &ex) {
		RecordFailedUsageEvent(config, prompt, request_options, 0, ErrorMessage(ex), 0);
		throw;
	}
	HttpResponse response;
	std::string cache_key;
	int64_t retries = 0;
	try {
		response = FetchProviderResponse(redaction ? "redaction" : "completion", config, endpoint, payload,
		                                 request_options, estimated_tokens, cache_key, retries);
	} catch (InterruptException &) {
		// Query cancellation is not a provider failure; keep it out of usage error events.
		throw;
	} catch (std::exception &ex) {
		RecordFailedUsageEvent(config, prompt, request_options, 0, ErrorMessage(ex), retries);
		// Budgets, request limits and size limits are InvalidInputExceptions.
		outcome.try_next = !dynamic_cast<InvalidInputException *>(&ex);
		outcome.unavailable = outcome.try_next && !dynamic_cast<DeadlineException *>(&ex);
		throw;
	}
	if (response.status < 200 || response.status >= 300) {
		outcome.try_next = true;
		outcome.unavailable = IsRetryableHttpStatus(response.status);
		outcome.replied = !outcome.unavailable;
		auto error = ProviderErrorDetail(config, response);
		RecordFailedUsageEvent(config, prompt, request_options, response.status, error, response.retries);
		throw IOException("%s", error);
	}
	outcome.replied = !response.cache_hit;
	CompletionResult result;
	bool parsed = false;
	try {
		outcome.try_next = true;
		result = ParseCompletionResult(config, response, native, prompt);
		parsed = true;
		// Another model would stop at the same max_tokens.
		outcome.try_next = result.finish_reason != "length" && result.finish_reason != "max_tokens";
		// The caller of ai_provider_call gets the whole reply and checks it.
		if (request_options.function_name != "ai_provider_call") {
			RequireCompleteAnswer(result);
		}
		outcome.try_next = false;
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
			RecordUsageEvent(config, prompt, result, request_options, ErrorMessage(ex).c_str());
		} else {
			RecordFailedUsageEvent(config, prompt, request_options, response.status, ErrorMessage(ex),
			                       response.retries);
		}
		throw;
	}
	RecordUsageEvent(config, prompt, result, request_options);
	MaybePostUsageLog(config, prompt, result, request_options);
	return result;
}

//! Outages in a row before calls with a fallback skip a model, and how long they skip it.
constexpr int64_t MODEL_FAILURES_BEFORE_SKIP = 3;
constexpr int64_t MODEL_SKIP_SECONDS = 30;

struct FallbackAttempt {
	CompletionOptions options;
	ProviderConfig config;
	//! Why the model cannot be called, for example a missing key.
	std::exception_ptr config_error;
	std::string health_key;
};

//! Calls with other time limits are tracked apart: a short deadline can fail on a model that others use without
//! trouble.
std::string ModelHealthKey(const FallbackAttempt &attempt) {
	auto &options = attempt.options;
	return ResponseCacheKeyPrefix("health", attempt.config, attempt.config.base_url, CompletionOptions()) +
	       std::to_string(TimeoutSeconds(options)) + ":" +
	       (options.has_deadline_ms ? std::to_string(options.deadline_ms) : "");
}

//! False while the model is skipped. After the pause one call at a time tries it again.
bool ModelAvailable(ProviderRuntimeState &state, const std::string &key) {
	std::lock_guard<std::mutex> lock(state.provider_control_mutex);
	auto entry = state.model_health.find(key);
	if (entry == state.model_health.end() || entry->second.failures < MODEL_FAILURES_BEFORE_SKIP) {
		return true;
	}
	auto now = std::chrono::steady_clock::now();
	if (now < entry->second.retry_at) {
		return false;
	}
	entry->second.retry_at = now + std::chrono::seconds(MODEL_SKIP_SECONDS);
	return true;
}

//! Counts outages in a row, which end with any answer of the provider. A cached answer or a local limit says nothing
//! about the provider.
void RecordModelHealth(ProviderRuntimeState &state, const std::string &key, const AttemptOutcome &outcome) {
	if (!outcome.replied && !outcome.unavailable) {
		return;
	}
	std::lock_guard<std::mutex> lock(state.provider_control_mutex);
	if (outcome.replied) {
		state.model_health.erase(key);
		return;
	}
	auto &health = state.model_health[key];
	health.failures++;
	health.retry_at = std::chrono::steady_clock::now() + std::chrono::seconds(MODEL_SKIP_SECONDS);
}

//! Send the call to the profile. Prompt, output options and limits stay; the route and what is specific to the first
//! provider do not.
CompletionOptions FallbackOptions(const CompletionOptions &request, const CompletionOptions &profile) {
	auto options = ChildOperationOptions(request);
	options.provider = profile.provider;
	options.model = profile.model;
	options.base_url = profile.base_url;
	options.secret_name = profile.secret_name;
	options.api_key = profile.api_key;
	options.api_key_base_url = profile.api_key_base_url;
	options.model_options = profile.model_options;
	options.has_input_token_price_per_million = profile.has_input_token_price_per_million;
	options.input_token_price_per_million = profile.input_token_price_per_million;
	options.has_output_token_price_per_million = profile.has_output_token_price_per_million;
	options.output_token_price_per_million = profile.output_token_price_per_million;
	options.api.clear();
	options.request_options.clear();
	return options;
}

//! Tries the models in order until one answers. A model that keeps failing moves to the end of the list for a while, so
//! an outage costs a few slow calls and not every call.
CompletionResult CompleteWithFallback(const std::string &prompt, ProviderConfig config,
                                      const CompletionOptions &request_options,
                                      const std::function<void(const CompletionResult &)> &validate_result,
                                      const bool &started) {
	auto &state = RuntimeState(request_options);
	std::vector<FallbackAttempt> attempts;
	std::vector<FallbackAttempt> skipped;
	auto add = [&](FallbackAttempt attempt) {
		if (!attempt.config_error) {
			attempt.health_key = ModelHealthKey(attempt);
		}
		auto available = attempt.config_error || ModelAvailable(state, attempt.health_key);
		(available ? attempts : skipped).push_back(std::move(attempt));
	};
	FallbackAttempt first;
	first.options = request_options;
	first.config = std::move(config);
	add(std::move(first));
	for (auto &fallback : *request_options.fallbacks) {
		FallbackAttempt attempt;
		attempt.options = FallbackOptions(request_options, fallback);
		try {
			attempt.config = ResolveProvider(attempt.options);
		} catch (std::exception &) {
			attempt.config_error = std::current_exception();
		}
		add(std::move(attempt));
	}
	for (auto &attempt : skipped) {
		attempts.push_back(std::move(attempt));
	}

	std::string errors;
	for (idx_t i = 0; i < attempts.size(); i++) {
		auto &attempt = attempts[i];
		const bool last = i + 1 == attempts.size();
		AttemptOutcome outcome;
		try {
			if (attempt.config_error) {
				outcome.try_next = true;
				std::rethrow_exception(attempt.config_error);
			}
			if (attempt.options.has_deadline_ms) {
				// Leave the models that follow a fair share of the time.
				auto now = std::chrono::steady_clock::now();
				attempt.options.deadline =
				    now + (request_options.deadline - now) / static_cast<int64_t>(attempts.size() - i);
			}
			if (!last && RetryPolicyFor(attempt.options).automatic) {
				// The next model answers sooner than a second attempt after a pause.
				attempt.options.has_retry_count = true;
				attempt.options.retry_count = 0;
			}
			if (request_options.answered_by) {
				*request_options.answered_by = {attempt.config.provider, attempt.config.model};
			}
			auto result = RunTextRequest(prompt, attempt.config, attempt.options, false, validate_result, outcome);
			RecordModelHealth(state, attempt.health_key, outcome);
			return result;
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &ex) {
			if (!attempt.config_error) {
				RecordModelHealth(state, attempt.health_key, outcome);
			}
			auto stop = last || started || !outcome.try_next;
			if (stop && errors.empty()) {
				throw;
			}
			auto name = attempt.config_error ? attempt.options.secret_name
			                                 : attempt.config.provider + "/" + attempt.config.model;
			errors += "\n" + name + ": " + ErrorMessage(ex);
			if (stop) {
				throw IOException("No model answered. Each one failed:%s", errors);
			}
		}
	}
	throw InternalException("AI fallback loop exited unexpectedly");
}

} // namespace

CompletionResult Complete(const std::string &prompt, const CompletionOptions &options,
                          const std::function<void(const CompletionResult &)> &validate_result) {
	if (prompt.empty()) {
		throw InvalidInputException("%s input must not be empty",
		                            options.function_name.empty() ? "ai_complete" : options.function_name);
	}
	auto request_options = RequestOperationOptions(options);
	auto started = std::make_shared<bool>(false);
	if (options.on_text) {
		auto on_text = options.on_text;
		request_options.on_text = [on_text, started](const std::string &text) {
			*started = true;
			on_text(text);
		};
	}
	auto config = ResolveProvider(request_options);
	CompletionResult result;
	if (request_options.fallbacks && options.function_name != "ai_provider_call" &&
	    !IsDecisionProtocol(config.protocol)) {
		result = CompleteWithFallback(prompt, std::move(config), request_options, validate_result, *started);
	} else {
		AttemptOutcome outcome;
		if (options.answered_by) {
			*options.answered_by = {config.provider, config.model};
		}
		result = RunTextRequest(prompt, std::move(config), std::move(request_options), false, validate_result, outcome);
	}
	if (options.on_text && !*started && !result.text.empty()) {
		// A cached answer, or a server that does not stream.
		options.on_text(result.text);
	}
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
	AttemptOutcome outcome;
	return RunTextRequest(text, std::move(config), std::move(request_options), true, {}, outcome);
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
	ValidateEmbeddingInputLimits(input, payload.size(), ProviderLimits(config, options));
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
	auto capabilities = ProviderLimits(config, request_options);
	auto payload = EmbeddingPayload(config, input);
	auto endpoint = EmbeddingEndpoint(config);
	try {
		ValidateEmbeddingInputLimits(input, payload.size(), capabilities);
		EnforceAllowedHost(endpoint, request_options);
	} catch (std::exception &ex) {
		RecordFailedEmbeddingUsageEvent(config, input, request_options, 0, ErrorMessage(ex), 0);
		throw;
	}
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
		RecordFailedEmbeddingUsageEvent(config, input, request_options, 0, ErrorMessage(ex), retries);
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
			results[0].error = ErrorMessage(ex);
		}
		return results;
	}
	auto config = ResolveEmbeddingProviderConfig(options, true);
	auto endpoint = EmbeddingEndpoint(config);
	try {
		EnforceAllowedHost(endpoint, options);
	} catch (std::exception &ex) {
		for (auto &input : inputs) {
			RecordFailedEmbeddingUsageEvent(config, input, ChildOperationOptions(options), 0, ErrorMessage(ex), 0);
		}
		throw;
	}
	auto capabilities = ProviderLimits(config, options);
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
			results[i].error = ErrorMessage(ex);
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
			auto error = ErrorMessage(ex);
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

	auto fail = [&](idx_t begin, idx_t end, const std::exception &ex, const CompletionOptions &batch_options) {
		auto error = ErrorMessage(ex);
		for (auto i = begin; i < end; i++) {
			auto row = pending[i].row;
			if (cache_enabled) {
				FailLookup(lookup_for(row), ex, batch_options);
			}
			results[row].error = error;
		}
	};
	// Sends one request, and returns the rejection of one with several texts. Each request owns a disjoint range. Write
	// through to the original rows so one failed request cannot discard a successful sibling or cache hit.
	std::atomic<bool> request_works(false);
	auto send = [&](idx_t begin, idx_t end) -> std::optional<EmbeddingsRejectedException> {
		auto batch_options = ChildOperationOptions(options);
		try {
			if (end - begin == 1 && !cache_enabled) {
				auto row = pending[begin].row;
				results[row] = Embed(inputs[row], batch_options);
				request_works = true;
				return std::nullopt;
			}
			std::vector<std::string> batch_inputs;
			batch_inputs.reserve(end - begin);
			for (auto i = begin; i < end; i++) {
				batch_inputs.push_back(inputs[pending[i].row]);
			}
			auto batch_results =
			    EmbedBatchRequest(config, endpoint, batch_inputs, batch_options, mode == EmbeddingErrorMode::COLLECT);
			request_works = true;
			for (auto i = begin; i < end; i++) {
				auto row = pending[i].row;
				auto &result = batch_results[i - begin];
				if (cache_enabled) {
					HttpResponse entry(SerializeEmbeddingCacheBody(config, result), result.http_status, 0, -1);
					lookup_for(row).Publish(entry, options);
				}
				results[row] = std::move(result);
			}
		} catch (EmbeddingsRejectedException &ex) {
			return ex;
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &ex) {
			fail(begin, end, ex, batch_options);
			if (mode == EmbeddingErrorMode::THROW) {
				throw;
			}
		}
		return std::nullopt;
	};
	std::function<void(idx_t, idx_t)> embed;
	embed = [&](idx_t begin, idx_t end) {
		auto rejection = send(begin, end);
		if (!rejection) {
			return;
		}
		// Without a known reason, the request itself can be wrong. Then no text works, so try up to 3 on their own.
		for (idx_t i = 0; !rejection->known_reason && !request_works; i++, begin++) {
			if (i == 3 || begin == end) {
				for (auto j = begin; j < end; j++) {
					RecordFailedEmbeddingUsageEvent(config, inputs[pending[j].row], options, rejection->status,
					                                rejection->what(), rejection->retries);
				}
				fail(begin, end, *rejection, options);
				return;
			}
			send(begin, begin + 1);
		}
		auto middle = begin + (end - begin) / 2;
		if (begin < middle) {
			embed(begin, middle);
		}
		if (middle < end) {
			embed(middle, end);
		}
	};
	auto run_batch = [&](idx_t index) {
		embed(batches[index].first, batches[index].second);
	};
	if (run_tasks && batches.size() > 1) {
		run_tasks(batches.size(), run_batch);
	} else {
		for (idx_t i = 0; i < batches.size(); i++) {
			run_batch(i);
		}
	}
	// Complete every owned input before waiting. Two chunks can overlap in opposite orders.
	auto wait_options = waiters.empty() ? options : RequestOperationOptions(options);
	std::vector<idx_t> abandoned;
	std::vector<std::string> abandoned_inputs;
	for (auto row : waiters) {
		HttpResponse cached;
		try {
			if (!lookup_for(row).Wait(wait_options, cached)) {
				abandoned.push_back(row);
				abandoned_inputs.push_back(inputs[row]);
				continue;
			}
		} catch (InterruptException &) {
			throw;
		} catch (std::exception &ex) {
			results[row].error = ErrorMessage(ex);
			RecordFailedEmbeddingUsageEvent(config, inputs[row], options, 0, results[row].error, 0);
			if (mode == EmbeddingErrorMode::THROW) {
				throw;
			}
			continue;
		}
		read_hit(row, cached);
	}
	if (!abandoned.empty()) {
		// The queries that owned these requests stopped for a reason of their own.
		auto retry_options = options;
		retry_options.deadline = wait_options.deadline;
		auto retried = EmbedMany(abandoned_inputs, retry_options, run_tasks, mode);
		for (idx_t i = 0; i < abandoned.size(); i++) {
			results[abandoned[i]] = std::move(retried[i]);
		}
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
			copy.error = ErrorMessage(ex);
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
	auto url = OpenAIBaseUrl(config.base_url) + path;
	EnforceAllowedHost(url, options);
	auto headers = RequestHeaders(config, url, options);
	if (!multipart.empty()) {
		headers[0] = "Content-Type: multipart/form-data; boundary=" + multipart;
	}
	if (!body.empty() && BudgetLimit(options.client_context) >= 0) {
		throw InvalidInputException("Asynchronous submission is disabled under duckdb_ai_budget_usd");
	}
	if (!body.empty() && !options.tenant.empty() && options.has_tenant_budget_usd) {
		throw InvalidInputException("Asynchronous submission is disabled under duckdb_ai_tenant_budget_usd");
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
	// A rejected job has no files, only the reason, for example a model without batch support.
	if (YyjsonDirectString(YyjsonArrayGet(YyjsonObjectGet(YyjsonObjectGet(root, "errors"), "data"), 0), "message",
	                       batch.error)) {
		batch.error = TruncateErrorBody(batch.error);
	}
	return batch;
}

//! Reads one answer with the checks of a direct call, so a batch reports the same reasons for a missing answer.
void ReadBatchAnswer(const ProviderConfig &config, duckdb_yyjson::yyjson_val *body, bool embedding,
                     BatchAnswer &answer) {
	if (!duckdb_yyjson::yyjson_is_obj(body)) {
		throw IOException("Batch result has no response body");
	}
	if (embedding) {
		auto vectors = ParseEmbeddingArrays(config, body, 1);
		if (vectors.size() != 1 || vectors.front().empty()) {
			throw IOException("Invalid batch embedding");
		}
		answer.embedding = std::move(vectors.front());
		return;
	}
	size_t length = 0;
	auto json = duckdb_yyjson::yyjson_val_write(body, 0, &length);
	if (!json) {
		throw IOException("Invalid batch response body");
	}
	HttpResponse response(std::string(json, length), 200, 0, -1);
	free(json);
	// OpenAI never puts reasoning in the answer, so a tag such as </think> is part of the text.
	CompletionResult result;
	result.finish_reason = ResponseStopReason(config, body);
	result.text = ExtractCompletionText(config, body, response);
	RequireCompleteAnswer(result);
	if (result.text.empty()) {
		throw IOException("Missing or incomplete batch completion");
	}
	answer.value = std::move(result.text);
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
			} else {
				try {
					ReadBatchAnswer(config, body, embedding, answer);
				} catch (std::exception &ex) {
					// One bad answer must not keep the others from being imported.
					answer.error = ErrorMessage(ex);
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
	auto response = HttpPost(endpoint, payload, headers, TimeoutSeconds(options), false, ExplicitRetryCount(options),
	                         RetryBackoffMs(options), options.client_context);
	if (response.status < 200 || response.status >= 300) {
		throw IOException("AI control plane returned HTTP %ld: %s", response.status,
		                  TruncateErrorBody(RedactValue(response.body, token)));
	}
	std::string error;
	if (!ValidateJsonDocument(response.body, error)) {
		throw IOException("AI control plane returned invalid JSON: %s", error);
	}
	return response.body;
}

RequestCancelScope::RequestCancelScope(const std::atomic<bool> &cancelled) {
	request_cancelled = &cancelled;
}

RequestCancelScope::~RequestCancelScope() {
	request_cancelled = nullptr;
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
	auto events = SnapshotUsageEvents(RuntimeState(context));
	auto tenant = LockedTenant(context);
	if (!tenant.empty()) {
		events.erase(std::remove_if(events.begin(), events.end(),
		                            [&](const UsageEvent &event) { return event.tenant != tenant; }),
		             events.end());
	}
	return events;
}

UsageBufferStats UsageStats() {
	return SnapshotUsageStats(FallbackRuntimeState());
}

UsageBufferStats UsageStats(ClientContext &context) {
	return SnapshotUsageStats(RuntimeState(context));
}

std::vector<TenantStats> GetTenantStats(ClientContext &context) {
	auto &runtime = RuntimeState(context);
	std::map<std::string, TenantStats> tenants;
	{
		std::lock_guard<std::mutex> lock(runtime.provider_control_mutex);
		for (auto &entry : runtime.tenant_requests) {
			auto &stats = tenants[entry.first];
			stats.requests = entry.second.total;
			stats.active_requests = static_cast<uint64_t>(std::max<int64_t>(0, entry.second.active));
		}
	}
	{
		std::lock_guard<std::mutex> lock(runtime.spend_mutex);
		for (auto &entry : runtime.tenant_spend) {
			tenants[entry.first].spend = entry.second;
		}
	}
	auto locked_tenant = LockedTenant(context);
	std::vector<TenantStats> result;
	for (auto &entry : tenants) {
		if (!locked_tenant.empty() && entry.first != locked_tenant) {
			continue;
		}
		entry.second.tenant = entry.first;
		result.push_back(std::move(entry.second));
	}
	return result;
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
	RequireAllTenants(context, "ai_clear_usage()");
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
	RequireAllTenants(context, "ai_clear_cache()");
	ResetResponseCache(RuntimeState(context));
}

void RecordLocalUsageEvent(ClientContext *context, const std::string &event_name, int64_t input_chars,
                           int64_t response_chars, const std::string &error) {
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
	event.status = error.empty() ? "ok" : "error";
	event.error = error;
	event.estimated_cost_usd = -1;
	event.tenant = context ? LockedTenant(*context) : "";
	auto &state = context ? RuntimeState(*context) : FallbackRuntimeState();
	PushUsageEvent(state, std::move(event));
}

void RecordLocalUsageEvent(const std::string &event_name, int64_t input_chars, int64_t response_chars) {
	RecordLocalUsageEvent(nullptr, event_name, input_chars, response_chars);
}

} // namespace duckdb_ai
} // namespace duckdb
