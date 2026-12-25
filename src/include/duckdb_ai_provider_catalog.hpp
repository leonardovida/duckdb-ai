#pragma once

#include "duckdb_ai_provider.hpp"

#include <string>
#include <vector>

namespace duckdb {
namespace duckdb_ai {

//! Everything provider-specific that is data rather than behavior. To add an OpenAI-compatible provider, add one
//! row to ProviderCatalog() in duckdb_ai_provider_catalog.cpp and document it in docs/provider-guides.md.
struct ProviderSpec {
	const char *provider;
	const char *protocol;
	const char *default_model;
	//! Empty without support for embeddings, and nullptr if the user has to pick the model.
	const char *embedding_model;
	const char *base_url;
	//! The variable named in the missing-key error.
	const char *api_key_env;
	bool requires_api_key;
	//! Alternative names in lower case. Write "_" only: "-" is accepted in its place.
	std::vector<const char *> aliases = {};
	//! Environment variables in lookup order. An empty list means <PROVIDER>_API_KEY, <PROVIDER>_MODEL and
	//! <PROVIDER>_BASE_URL. The generic DUCKDB_AI_* variables always come after these.
	std::vector<const char *> api_key_envs = {};
	std::vector<const char *> model_envs = {};
	std::vector<const char *> base_url_envs = {};
};

const std::vector<ProviderSpec> &ProviderCatalog();
const ProviderSpec *FindProviderSpec(const std::string &provider);

//! Read an environment variable, or an empty string when it is unset.
std::string GetEnv(const std::string &name);
//! Defaults for a provider name or alias. An empty name uses DUCKDB_AI_PROVIDER, then ollama.
ProviderConfig ProviderDefaults(const std::string &provider_input);
//! Turn a host, region, account or gateway URL into the base URL the provider's API expects.
std::string NormalizeBaseUrlForProvider(const std::string &provider, const std::string &base_url);
//! The bedrock-mantle endpoint serves GPT-5 and later, Grok and Gemma 4 only under /openai/v1, and other models only
//! under /v1.
std::string BedrockModelBaseUrl(const std::string &base_url, const std::string &model);

//! Resolve one field from the environment, then the catalog default.
std::string ResolveBaseUrl(const ProviderConfig &config);
std::string ResolveApiKey(const ProviderConfig &config);
std::string ResolveModel(const ProviderConfig &config, const std::string &model_input);
//! Like ResolveModel, but <PROVIDER>_EMBEDDING_MODEL and DUCKDB_AI_EMBEDDING_MODEL come before the variables that
//! usually name a chat model.
std::string ResolveEmbeddingModel(const ProviderConfig &config, const std::string &model_input);

//! The value of <PROVIDER>_<suffix>, for example OLLAMA_DECISION_MODEL.
std::string ProviderEnv(const std::string &provider, const std::string &suffix);
std::string DefaultDecisionModel(const std::string &provider);
//! Throw an error that names the missing credential or endpoint and how to supply it.
void ValidateResolvedProviderConfig(const ProviderConfig &config, bool require_api_key);

//! UTC timestamp with second precision, for example 2026-01-31T12:00:00Z.
std::string CurrentTimestamp();
//! The model name without a snapshot date, as in "-20251001" or "-2026-03-17". Snapshots cost the same as the model.
std::string WithoutSnapshotDate(const std::string &model);
//! Look up a built-in rate, with date-dependent promotions already applied.
bool TryFindBuiltinModelPrice(const std::string &provider, const std::string &model, const std::string &operation,
                              ModelPrice &result);
//! Look up the built-in rate of a model for a task: completion, decision, fields or embedding.
bool TryFindTaskPrice(const std::string &provider, const std::string &model, const std::string &task,
                      ModelPrice &result);

//! What prompt tokens cost that the provider reads from its cache or writes to it, as a share of the input price.
struct PromptCacheRates {
	double read;
	double write;
};
//! A model that is not listed gets the usual rates of the protocol.
PromptCacheRates FindPromptCacheRates(const std::string &model, const std::string &protocol);

} // namespace duckdb_ai
} // namespace duckdb
