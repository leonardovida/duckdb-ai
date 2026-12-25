#include "duckdb_ai_provider_catalog.hpp"
#include "duckdb_ai_text.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/string_util.hpp"

#include <algorithm>
#include <initializer_list>
#include <string>
#include <unordered_map>
#include <vector>

namespace duckdb {
namespace duckdb_ai {

const std::vector<ProviderSpec> &ProviderCatalog() {
	// name, protocol, default model, embedding model, base URL, key variable, key required,
	// then optionally: aliases, API key variables, model variables, base URL variables.
	static const std::vector<ProviderSpec> providers {
	    {"typesafe", "typesafe_jev", "jev-latest", "", "https://api.typesafe.ai/v1", "TYPESAFE_API_KEY", true, {"jev"}},
	    {"systemone", "systemone", "", "", "", "SYSTEMONE_API_KEY", false, {"system_one", "decision"}},
	    {"ollama", "ollama_chat", "llama3.2", "nomic-embed-text", "http://localhost:11434", "OLLAMA_API_KEY", false},
	    {"openai", "openai_chat", "gpt-5.6-luna", "text-embedding-3-small", "https://api.openai.com/v1",
	     "OPENAI_API_KEY", true},
	    {"azure",
	     "openai_chat",
	     "gpt-5.6-luna",
	     "text-embedding-3-small",
	     "",
	     "AZURE_OPENAI_API_KEY",
	     true,
	     {"azure_openai"},
	     {"AZURE_OPENAI_API_KEY", "AZURE_API_KEY"},
	     {"AZURE_OPENAI_MODEL", "AZURE_OPENAI_DEPLOYMENT", "AZURE_MODEL"},
	     {"AZURE_OPENAI_BASE_URL", "AZURE_OPENAI_ENDPOINT", "AZURE_BASE_URL"}},
	    {"anthropic",
	     "anthropic_messages",
	     "claude-haiku-5-5",
	     "",
	     "https://api.anthropic.com/v1",
	     "ANTHROPIC_API_KEY",
	     true,
	     {"claude"},
	     {"ANTHROPIC_API_KEY", "CLAUDE_API_KEY"},
	     {"ANTHROPIC_MODEL", "CLAUDE_MODEL"},
	     {"ANTHROPIC_BASE_URL", "CLAUDE_BASE_URL"}},
	    {"bedrock",
	     "openai_chat",
	     "openai.gpt-oss-120b",
	     "",
	     "",
	     "AWS_BEDROCK_API_KEY",
	     true,
	     {"aws", "aws_bedrock", "amazon_bedrock", "bedrock_mantle"},
	     {"AWS_BEDROCK_API_KEY", "AWS_BEARER_TOKEN_BEDROCK", "BEDROCK_API_KEY"},
	     {"AWS_BEDROCK_MODEL", "BEDROCK_MODEL"},
	     {"AWS_BEDROCK_BASE_URL", "BEDROCK_BASE_URL"}},
	    {"cerebras",
	     "openai_chat",
	     "gpt-oss-120b",
	     "",
	     "https://api.cerebras.ai/v1",
	     "CEREBRAS_API_KEY",
	     true,
	     {"cerebras_cloud"}},
	    {"cloudflare",
	     "openai_chat",
	     "@cf/zai-org/glm-4.7-flash",
	     "@cf/baai/bge-base-en-v1.5",
	     "",
	     "CLOUDFLARE_API_KEY",
	     true,
	     {"cloudflare_workers_ai", "workers_ai", "cloudflare_ai"},
	     {"CLOUDFLARE_API_KEY", "CLOUDFLARE_API_TOKEN", "CLOUDFLARE_AUTH_TOKEN"},
	     {"CLOUDFLARE_WORKERS_AI_MODEL", "CLOUDFLARE_MODEL"},
	     {"CLOUDFLARE_WORKERS_AI_BASE_URL", "CLOUDFLARE_AI_BASE_URL", "CLOUDFLARE_BASE_URL"}},
	    {"cohere",
	     "openai_chat",
	     "command-a-plus-05-2026",
	     "embed-v4.0",
	     "https://api.cohere.ai/compatibility/v1",
	     "COHERE_API_KEY",
	     true,
	     {"cohere_ai"}},
	    {"dashscope",
	     "openai_chat",
	     "qwen-plus",
	     "text-embedding-v4",
	     "https://dashscope-intl.aliyuncs.com/compatible-mode/v1",
	     "DASHSCOPE_API_KEY",
	     true,
	     {"qwen", "alibaba", "alibaba_cloud", "alibaba_model_studio", "model_studio"},
	     {"DASHSCOPE_API_KEY", "ALIBABA_API_KEY", "QWEN_API_KEY"},
	     {"QWEN_MODEL", "DASHSCOPE_MODEL"},
	     {"ALIBABA_MODEL_STUDIO_BASE_URL", "QWEN_BASE_URL", "DASHSCOPE_BASE_URL"}},
	    {"databricks",
	     "openai_chat",
	     "databricks-gpt-oss-120b",
	     "",
	     "",
	     "DATABRICKS_TOKEN",
	     true,
	     {"mosaic", "mosaic_ai", "databricks_ai"},
	     {"DATABRICKS_API_KEY", "DATABRICKS_TOKEN"}},
	    {"deepinfra",
	     "openai_chat",
	     "meta-llama/Meta-Llama-3.1-8B-Instruct-Turbo",
	     "BAAI/bge-large-en-v1.5",
	     "https://api.deepinfra.com/v1/openai",
	     "DEEPINFRA_API_KEY",
	     true,
	     {"deepinfra_ai"}},
	    {"deepseek", "openai_chat", "deepseek-flash", "", "https://api.deepseek.com", "DEEPSEEK_API_KEY", true},
	    {"fireworks",
	     "openai_chat",
	     "accounts/fireworks/models/glm-5p3-flash",
	     "nomic-ai/nomic-embed-text-v1.5",
	     "https://api.fireworks.ai/inference/v1",
	     "FIREWORKS_API_KEY",
	     true,
	     {"fireworks_ai"}},
	    {"gemini",
	     "openai_chat",
	     "gemini-3.8-flash",
	     "gemini-embedding-2",
	     "https://generativelanguage.googleapis.com/v1beta/openai",
	     "GEMINI_API_KEY",
	     true,
	     {"gcp", "google", "google_gemini"}},
	    {"groq",
	     "openai_chat",
	     "openai/gpt-oss-20b",
	     "",
	     "https://api.groq.com/openai/v1",
	     "GROQ_API_KEY",
	     true,
	     {"groqcloud", "groq_cloud"}},
	    {"huggingface",
	     "openai_chat",
	     "openai/gpt-oss-120b",
	     "",
	     "https://router.huggingface.co/v1",
	     "HF_TOKEN",
	     true,
	     {"hf", "hugging_face", "huggingface_hub", "hf_inference"},
	     {"HUGGING_FACE_HUB_TOKEN", "HUGGINGFACE_API_KEY", "HF_TOKEN"},
	     {"HF_MODEL", "HUGGINGFACE_MODEL"}},
	    {"hunyuan",
	     "openai_chat",
	     "hy3",
	     "",
	     "https://tokenhub.tencentmaas.com/v1",
	     "HUNYUAN_API_KEY",
	     true,
	     {"tencent", "tencent_hunyuan"},
	     {"TENCENT_TOKENHUB_API_KEY", "TOKENHUB_API_KEY", "TENCENT_HUNYUAN_API_KEY", "TENCENTCLOUD_HUNYUAN_API_KEY",
	      "HUNYUAN_API_KEY"},
	     {"TOKENHUB_MODEL", "TENCENT_HUNYUAN_MODEL", "HUNYUAN_MODEL"},
	     {"TENCENT_TOKENHUB_BASE_URL", "TOKENHUB_BASE_URL", "TENCENT_HUNYUAN_BASE_URL", "HUNYUAN_BASE_URL"}},
	    {"llamacpp",
	     "openai_chat",
	     "default",
	     "default",
	     "http://localhost:8080/v1",
	     "LLAMACPP_API_KEY",
	     false,
	     {"llama.cpp", "llama_cpp", "llama_server"}},
	    {"minimax",
	     "openai_chat",
	     "MiniMax-M3.1-Flash",
	     "",
	     "https://api.minimax.io/v1",
	     "MINIMAX_API_KEY",
	     true,
	     {"mini_max"},
	     {"MINI_MAX_API_KEY", "MINIMAX_API_KEY"},
	     {"MINI_MAX_MODEL", "MINIMAX_MODEL"}},
	    {"mimo",
	     "openai_chat",
	     "mimo-v2.6-flash",
	     "",
	     "https://api.xiaomimimo.com/v1",
	     "MIMO_API_KEY",
	     true,
	     {"xiaomi", "xiaomi_mimo"}},
	    {"mistral", "openai_chat", "mistral-small-latest", "mistral-embed", "https://api.mistral.ai/v1",
	     "MISTRAL_API_KEY", true},
	    {"moonshot",
	     "openai_chat",
	     "kimi-k3",
	     "",
	     "https://api.moonshot.ai/v1",
	     "MOONSHOT_API_KEY",
	     true,
	     {"kimi", "moonshot_ai", "kimi_api"},
	     {"KIMI_API_KEY", "MOONSHOT_API_KEY"},
	     {"KIMI_MODEL", "MOONSHOT_MODEL"},
	     {"KIMI_BASE_URL", "MOONSHOT_BASE_URL"}},
	    {"nebius",
	     "openai_chat",
	     "Qwen/Qwen3-30B-A3B-Instruct-2507",
	     "",
	     "https://api.tokenfactory.nebius.com/v1",
	     "NEBIUS_API_KEY",
	     true,
	     {"nebius_ai", "nebius_token_factory", "token_factory"},
	     {"NEBIUS_API_KEY", "TOKEN_FACTORY_API_KEY"},
	     {"TOKEN_FACTORY_MODEL", "NEBIUS_MODEL"},
	     {"TOKEN_FACTORY_BASE_URL", "NEBIUS_BASE_URL"}},
	    {"nvidia",
	     "openai_chat",
	     "nvidia/nemotron-3-super-120b-a12b",
	     "",
	     "https://integrate.api.nvidia.com/v1",
	     "NVIDIA_API_KEY",
	     true,
	     {"nvidia_nim", "nim"}},
	    {"openai_privacy_filter",
	     "privacy_filter",
	     "openai/privacy-filter",
	     "",
	     "http://localhost:8080",
	     "OPENAI_PRIVACY_FILTER_API_KEY",
	     false,
	     {"privacy_filter", "pii_filter", "opf"}},
	    // Local servers often ignore the name of the model. With the name of a reasoning model, such as gpt-5.6-luna,
	    // they would no longer get the temperature.
	    {"openai_compatible",
	     "openai_chat",
	     "gpt-4o-mini",
	     "text-embedding-3-small",
	     "",
	     "OPENAI_COMPATIBLE_API_KEY",
	     false,
	     {"local", "local_openai", "local_models"}},
	    {"openrouter", "openai_chat", "openai/gpt-5.6-luna", "openai/text-embedding-3-small",
	     "https://openrouter.ai/api/v1", "OPENROUTER_API_KEY", true},
	    {"perplexity", "openai_chat", "sonar", "", "https://api.perplexity.ai", "PERPLEXITY_API_KEY", true, {"pplx"}},
	    {"poe", "openai_chat", "GPT-5.4", "", "https://api.poe.com/v1", "POE_API_KEY", true, {"poe_api"}},
	    {"qianfan",
	     "openai_chat",
	     "ernie-5.1",
	     "",
	     "https://qianfan.baidubce.com/v2",
	     "QIANFAN_API_KEY",
	     true,
	     {"baidu", "baidu_qianfan", "ernie", "wenxin"},
	     {"BAIDU_QIANFAN_API_KEY", "BAIDU_API_KEY", "QIANFAN_API_KEY"},
	     {"BAIDU_QIANFAN_MODEL", "BAIDU_MODEL", "QIANFAN_MODEL"},
	     {"BAIDU_QIANFAN_BASE_URL", "QIANFAN_BASE_URL"}},
	    {"sambanova",
	     "openai_chat",
	     "MiniMax-M3.1-Flash",
	     "",
	     "https://api.sambanova.ai/v1",
	     "SAMBANOVA_API_KEY",
	     true,
	     {"sambanova_ai", "samba_nova", "sambacloud", "samba_cloud"},
	     {},
	     {},
	     {"SAMBANOVA_URL", "SAMBANOVA_BASE_URL"}},
	    {"siliconflow",
	     "openai_chat",
	     "Qwen/Qwen2.5-72B-Instruct",
	     "",
	     "https://api.siliconflow.com/v1",
	     "SILICONFLOW_API_KEY",
	     true,
	     {"silicon_flow"}},
	    {"snowflake",
	     "openai_chat",
	     "claude-sonnet-4-5",
	     "",
	     "",
	     "SNOWFLAKE_PAT",
	     true,
	     {},
	     {"SNOWFLAKE_API_KEY", "SNOWFLAKE_PAT", "SNOWFLAKE_TOKEN"}},
	    {"stepfun",
	     "openai_chat",
	     "step-3.5-flash",
	     "",
	     "https://api.stepfun.com/v1",
	     "STEPFUN_API_KEY",
	     true,
	     {"step", "stepfun_ai", "step_fun"},
	     {"STEP_API_KEY", "STEPFUN_API_KEY"},
	     {"STEP_MODEL", "STEPFUN_MODEL"},
	     {"STEP_BASE_URL", "STEPFUN_BASE_URL"}},
	    {"together",
	     "openai_chat",
	     "Qwen/Qwen3.5-9B",
	     nullptr,
	     "https://api.together.xyz/v1",
	     "TOGETHER_API_KEY",
	     true,
	     {"together_ai"}},
	    {"vercel",
	     "openai_chat",
	     "openai/gpt-5.6-luna",
	     "openai/text-embedding-3-small",
	     "https://ai-gateway.vercel.sh/v1",
	     "AI_GATEWAY_API_KEY",
	     true,
	     {"vercel_ai_gateway", "vercel_gateway", "ai_gateway"},
	     {"AI_GATEWAY_API_KEY", "VERCEL_AI_GATEWAY_API_KEY", "VERCEL_OIDC_TOKEN", "VERCEL_API_KEY"},
	     {"AI_GATEWAY_MODEL", "VERCEL_AI_GATEWAY_MODEL", "VERCEL_MODEL"},
	     {"AI_GATEWAY_BASE_URL", "VERCEL_AI_GATEWAY_BASE_URL", "VERCEL_BASE_URL"}},
	    {"vertex",
	     "openai_chat",
	     "google/gemini-3.8-flash",
	     "",
	     "",
	     "VERTEX_AI_ACCESS_TOKEN",
	     true,
	     {"google_vertex", "vertex_ai", "gcp_vertex"},
	     {"VERTEX_AI_ACCESS_TOKEN", "GOOGLE_CLOUD_ACCESS_TOKEN", "GOOGLE_OAUTH_ACCESS_TOKEN", "VERTEX_AI_API_KEY",
	      "VERTEX_API_KEY"},
	     {"VERTEX_AI_MODEL", "GOOGLE_VERTEX_MODEL", "VERTEX_MODEL"},
	     {"VERTEX_AI_BASE_URL", "GOOGLE_VERTEX_BASE_URL", "VERTEX_BASE_URL"}},
	    {"volcengine",
	     "openai_chat",
	     "doubao-seed-2-1-pro-260628",
	     "",
	     "https://ark.cn-beijing.volces.com/api/v3",
	     "VOLCENGINE_API_KEY",
	     true,
	     {"volcano", "volcano_engine", "volcengine_ark", "doubao", "ark"},
	     {"ARK_API_KEY", "DOUBAO_API_KEY", "VOLCENGINE_API_KEY"},
	     {"ARK_MODEL", "DOUBAO_MODEL", "VOLCENGINE_MODEL"},
	     {"ARK_BASE_URL", "DOUBAO_BASE_URL", "VOLCENGINE_BASE_URL"}},
	    {"xai", "openai_chat", "grok-4.6", "", "https://api.x.ai/v1", "XAI_API_KEY", true, {"x.ai", "x_ai", "grok"}},
	    {"zai",
	     "openai_chat",
	     "glm-4.7-flash",
	     "embedding-3",
	     "https://api.z.ai/api/paas/v4",
	     "ZAI_API_KEY",
	     true,
	     {"zhipu"}},
	};
	return providers;
}

const ProviderSpec *FindProviderSpec(const std::string &provider) {
	static const auto index = []() {
		std::unordered_map<std::string, const ProviderSpec *> entries;
		for (auto &spec : ProviderCatalog()) {
			entries.emplace(spec.provider, &spec);
		}
		return entries;
	}();
	auto entry = index.find(provider);
	return entry == index.end() ? nullptr : entry->second;
}

std::string NormalizeProviderName(const std::string &provider_input) {
	static const auto aliases = []() {
		std::unordered_map<std::string, const char *> entries;
		for (auto &spec : ProviderCatalog()) {
			entries.emplace(spec.provider, spec.provider);
			for (auto &alias : spec.aliases) {
				entries.emplace(alias, spec.provider);
			}
		}
		return entries;
	}();
	auto provider = LowerAscii(provider_input);
	auto key = provider;
	std::replace(key.begin(), key.end(), '-', '_');
	auto entry = aliases.find(key);
	return entry == aliases.end() ? provider : entry->second;
}

std::string GetEnv(const std::string &name) {
	// Unlike std::getenv(), this gives UTF-8 on Windows. A key that comes from a file or a Kubernetes secret often ends
	// with a line break.
	return TrimAscii(FileSystem::GetEnvVariable(name));
}

std::string ProviderEnv(const std::string &provider, const std::string &suffix) {
	return GetEnv(StringUtil::Upper(provider + "_" + suffix));
}

std::string RequestedProvider(const std::string &provider) {
	auto requested = provider.empty() ? GetEnv("DUCKDB_AI_PROVIDER") : provider;
	return requested.empty() ? "ollama" : requested;
}

ProviderConfig ProviderDefaults(const std::string &provider_input) {
	auto requested = RequestedProvider(provider_input);
	auto spec = FindProviderSpec(NormalizeProviderName(requested));
	if (spec) {
		return {spec->provider,        spec->protocol, spec->default_model, "", spec->base_url, spec->api_key_env, "",
		        spec->requires_api_key};
	}

	vector<string> names;
	std::string supported;
	for (auto &entry : ProviderCatalog()) {
		names.emplace_back(entry.provider);
		names.insert(names.end(), entry.aliases.begin(), entry.aliases.end());
		supported += (supported.empty() ? "" : ", ") + std::string(entry.provider);
	}
	throw InvalidInputException(
	    "Unsupported AI provider \"%s\".%s\nSupported providers: %s. For any other "
	    "OpenAI-compatible endpoint, use provider := 'openai_compatible' with base_url.",
	    requested, StringUtil::CandidatesErrorMessage(names, LowerAscii(requested), "Did you mean", 3), supported);
}

namespace {

bool HasHttpScheme(const std::string &value) {
	auto lower_value = LowerAscii(value);
	return StartsWith(lower_value, "https://") || StartsWith(lower_value, "http://");
}

//! Removes the first of the suffixes that the URL ends with, such as the path of an endpoint.
std::string StripUrlSuffix(const std::string &url, const std::vector<std::string> &suffixes) {
	for (auto &suffix : suffixes) {
		if (EndsWith(url, suffix)) {
			return url.substr(0, url.size() - suffix.size());
		}
	}
	return url;
}

//! The endpoint of a deployment, ".../openai/deployments/NAME/chat/completions?api-version=...", is used as it is.
std::string AzureOpenAIBaseUrl(std::string value) {
	value = TrimTrailingSlash(std::move(value));
	if (value.empty()) {
		return value;
	}
	if (!HasHttpScheme(value)) {
		value = "https://" + value;
	}
	if (EndsWith(value, "/openai/v1") || EndsWith(value, "/chat/completions") || EndsWith(value, "/embeddings")) {
		return value;
	}
	return StripUrlSuffix(value, {"/openai"}) + "/openai/v1";
}

//! ANTHROPIC_BASE_URL has no "/v1" for the Anthropic SDKs and Claude Code, which add "/v1/messages" to it. An endpoint
//! that ends with "/messages" is used as it is.
std::string AnthropicBaseUrl(std::string value) {
	value = TrimTrailingSlash(std::move(value));
	if (value.empty() || EndsWith(value, "/v1")) {
		return value;
	}
	return EndsWith(value, "/messages") ? StripUrlSuffix(value, {"/messages"}) : value + "/v1";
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
	if (EndsWith(value, "/chat/completions")) {
		return value;
	}
	if (value.find("bedrock-runtime") != std::string::npos) {
		// This endpoint also has AWS's own APIs, so its OpenAI-compatible API has a path of its own.
		return StripUrlSuffix(value, {"/openai/v1", "/openai", "/v1"}) + "/openai/v1";
	}
	return EndsWith(value, "/v1") ? value : value + "/v1";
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
	// "/ai/run/@cf/..." is the endpoint of a single model.
	if (EndsWith(value, "/ai/v1") || EndsWith(value, "/chat/completions") || EndsWith(value, "/embeddings") ||
	    value.find("/@cf/") != std::string::npos) {
		return value;
	}
	if (value.find("/accounts/") != std::string::npos) {
		return StripUrlSuffix(value, {"/ai/run", "/ai"}) + "/ai/v1";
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
	// A model that you deployed yourself has an endpoint with a number instead of "openapi".
	if (value.find("/endpoints/") != std::string::npos || EndsWith(value, "/chat/completions")) {
		return value;
	}
	return value + "/endpoints/openapi";
}

//! Only the global location has the plain host. A region and the "us" and "eu" multi-regions have their own.
std::string VertexHost(const std::string &location) {
	if (location == "global") {
		return "aiplatform.googleapis.com";
	}
	if (location == "us" || location == "eu") {
		return "aiplatform." + location + ".rep.googleapis.com";
	}
	return location + "-aiplatform.googleapis.com";
}

std::string VertexProjectBaseUrl(const std::string &project, const std::string &location) {
	if (project.empty()) {
		return "";
	}
	auto resolved_location = location.empty() ? "global" : LowerAscii(location);
	return "https://" + VertexHost(resolved_location) + "/v1/projects/" + project + "/locations/" + resolved_location +
	       "/endpoints/openapi";
}

//! OLLAMA_HOST uses Ollama's own format, where the scheme and port are optional. A server bound to every interface
//! is reached through loopback, because Windows cannot connect to 0.0.0.0. Ollama documents its base URLs with "/api"
//! and "/v1", and both have the same server.
std::string OllamaBaseUrl(std::string value) {
	value = StripUrlSuffix(TrimTrailingSlash(TrimAscii(value)),
	                       {"/api/chat", "/api/embed", "/v1/chat/completions", "/v1/embeddings", "/api", "/v1"});
	if (value.empty()) {
		return value;
	}
	if (value == "ollama.com") {
		// The cloud service, which has no server on Ollama's own port.
		return "https://ollama.com";
	}
	auto scheme_end = value.find("://");
	auto has_scheme = scheme_end != std::string::npos;
	auto start = has_scheme ? scheme_end + 3 : 0;
	auto path = std::min(value.find('/', start), value.size());
	auto host = value.substr(start, path - start);
	if (!has_scheme && host.find('[') == std::string::npos && std::count(host.begin(), host.end(), ':') > 1) {
		host = "[" + host + "]";
	}
	// Without a port, a URL uses that of its scheme.
	std::string port = has_scheme ? "" : ":11434";
	auto bracket = host.rfind(']');
	auto colon = host.find(':', bracket == std::string::npos ? 0 : bracket);
	if (colon != std::string::npos) {
		port = host.substr(colon);
		host.resize(colon);
	}
	if (host.empty() || host == "0.0.0.0") {
		host = "127.0.0.1";
	} else if (host == "[::]") {
		host = "[::1]";
	}
	return (has_scheme ? value.substr(0, start) : "http://") + host + port + value.substr(path);
}

//! The base URL without its query.
std::string NormalizeBaseUrlPath(const std::string &provider, const std::string &base_url) {
	if (provider == "azure") {
		return AzureOpenAIBaseUrl(base_url);
	}
	if (provider == "anthropic") {
		return AnthropicBaseUrl(base_url);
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
	if (provider == "ollama") {
		return OllamaBaseUrl(base_url);
	}
	auto url = TrimTrailingSlash(base_url);
	auto spec = FindProviderSpec(provider);
	// Some SDKs add the path themselves, so for the Groq SDK the base URL is "https://api.groq.com".
	return spec && url.find("://") != std::string::npos && StartsWith(spec->base_url, url + "/") ? spec->base_url : url;
}

} // namespace

std::string NormalizeBaseUrlForProvider(const std::string &provider, const std::string &base_url) {
	auto path_end = UrlPathEnd(base_url);
	return NormalizeBaseUrlPath(provider, base_url.substr(0, path_end)) + base_url.substr(path_end);
}

std::string BedrockModelBaseUrl(const std::string &base_url, const std::string &model) {
	const std::string mantle = ".api.aws/v1";
	auto name = LowerAscii(model);
	auto openai_path = (StartsWith(name, "openai.") && !StartsWith(name, "openai.gpt-oss")) ||
	                   StartsWith(name, "xai.") || StartsWith(name, "google.gemma-4");
	return openai_path && EndsWith(base_url, mantle) ? StripUrlSuffix(base_url, {"/v1"}) + "/openai/v1" : base_url;
}

namespace {

std::string FirstEnv(const std::vector<const char *> &names) {
	for (auto name : names) {
		auto value = GetEnv(name);
		if (!value.empty()) {
			return value;
		}
	}
	return std::string();
}

//! Provider variables first, then the generic DUCKDB_AI_<suffix> fallback.
std::string ResolveProviderEnv(const std::string &provider, std::vector<const char *> ProviderSpec::*names,
                               const std::string &suffix) {
	auto spec = FindProviderSpec(provider);
	auto value = spec && !(spec->*names).empty() ? FirstEnv(spec->*names) : ProviderEnv(provider, suffix);
	return value.empty() ? GetEnv("DUCKDB_AI_" + suffix) : value;
}

//! Variables that other tools also set, such as a cloud region or account. They only apply when no base URL is
//! configured, so an explicit gateway always wins over an ambient AWS_REGION.
std::string BaseUrlFromAccountEnv(const std::string &provider) {
	if (provider == "bedrock") {
		return BedrockBaseUrl(FirstEnv({"AWS_BEDROCK_REGION", "AWS_REGION", "AWS_DEFAULT_REGION"}));
	}
	if (provider == "cloudflare") {
		return CloudflareWorkersAiBaseUrl(FirstEnv({"CLOUDFLARE_ACCOUNT_ID", "CF_ACCOUNT_ID"}));
	}
	if (provider == "vertex") {
		return VertexProjectBaseUrl(FirstEnv({"GOOGLE_CLOUD_PROJECT", "VERTEX_AI_PROJECT"}),
		                            FirstEnv({"GOOGLE_CLOUD_LOCATION", "VERTEX_AI_LOCATION"}));
	}
	if (provider == "databricks") {
		// The URL of a workspace in the browser has a query, such as "?o=123".
		return NormalizeBaseUrlForProvider(provider, GetEnv("DATABRICKS_HOST"));
	}
	if (provider == "snowflake") {
		auto url = FirstEnv({"SNOWFLAKE_ACCOUNT_URL", "SNOWFLAKE_HOST"});
		return url.empty() ? SnowflakeAccountBaseUrl(GetEnv("SNOWFLAKE_ACCOUNT")) : SnowflakeCortexBaseUrl(url);
	}
	if (provider == "ollama") {
		return OllamaBaseUrl(GetEnv("OLLAMA_HOST"));
	}
	return std::string();
}

} // namespace

std::string ResolveBaseUrl(const ProviderConfig &config) {
	auto configured = ResolveProviderEnv(config.provider, &ProviderSpec::base_url_envs, "BASE_URL");
	if (!configured.empty()) {
		return NormalizeBaseUrlForProvider(config.provider, configured);
	}
	auto from_account = BaseUrlFromAccountEnv(config.provider);
	return from_account.empty() ? TrimTrailingSlash(config.base_url) : from_account;
}

std::string ResolveApiKey(const ProviderConfig &config) {
	return ResolveProviderEnv(config.provider, &ProviderSpec::api_key_envs, "API_KEY");
}

std::string ResolveModel(const ProviderConfig &config, const std::string &model_input) {
	if (!model_input.empty()) {
		return model_input;
	}
	auto model = ResolveProviderEnv(config.provider, &ProviderSpec::model_envs, "MODEL");
	return model.empty() ? config.default_model : model;
}

std::string ResolveEmbeddingModel(const ProviderConfig &config, const std::string &model_input) {
	if (!model_input.empty()) {
		return model_input;
	}
	auto model = ProviderEnv(config.provider, "EMBEDDING_MODEL");
	if (model.empty()) {
		model = GetEnv("DUCKDB_AI_EMBEDDING_MODEL");
	}
	return model.empty() ? ResolveModel(config, model_input) : model;
}

void ValidateResolvedProviderConfig(const ProviderConfig &config, bool require_api_key) {
	if (require_api_key && config.requires_api_key && config.api_key.empty()) {
		throw InvalidInputException(
		    "AI provider \"%s\" requires an API key. Set the %s environment variable before starting DuckDB, or run: "
		    "CREATE SECRET (TYPE duckdb_ai, AI_PROVIDER '%s', API_KEY '...'). "
		    "To try the extension without a key, use a local model with provider := 'ollama'.",
		    config.provider, config.api_key_env, config.provider);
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
	if (config.base_url.empty()) {
		throw InvalidInputException("AI provider \"%s\" requires a base URL, for example base_url := "
		                            "'http://localhost:8000/v1'. It can also come from duckdb_ai_base_url, BASE_URL in "
		                            "the duckdb_ai secret, or %s_BASE_URL.",
		                            config.provider, StringUtil::Upper(config.provider));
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

} // namespace duckdb_ai
} // namespace duckdb
