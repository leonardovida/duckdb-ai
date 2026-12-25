#include "duckdb_ai_provider_catalog.hpp"
#include "duckdb_ai_text.hpp"

#include <algorithm>
#include <ctime>
#include <chrono>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace duckdb {
namespace duckdb_ai {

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

namespace {

//! USD per million tokens. Each row links the page it was read from and the date it was reviewed.
const std::vector<ModelPrice> &BuiltinModelPrices() {
	static const std::vector<ModelPrice> prices {
	    {"typesafe", "jev-latest", "completion", 0.042, 0.00, "https://docs.typesafe.ai/models.md",
	     "decision model input tokens only", "2026-12-24", true},
	    {"typesafe", "jev-preview", "completion", 0.042, 0.00, "https://docs.typesafe.ai/models.md",
	     "decision model input tokens only", "2026-12-24", true},
	    {"typesafe", "jev-1.16.0", "completion", 0.042, 0.00, "https://docs.typesafe.ai/models.md",
	     "decision model input tokens only; 0.021 introductory rate through 2026-12-31", "2026-12-24", true},
	    {"typesafe", "jev-1.14.0", "completion", 0.042, 0.00, "https://docs.typesafe.ai/models.md",
	     "decision model input tokens only", "2026-12-24", true},
	    {"typesafe", "jev-1.13.0", "completion", 0.042, 0.00, "https://docs.typesafe.ai/models.md",
	     "decision model input tokens only", "2026-12-24", true},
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
	    {"perplexity", "guardian-1-decider", "completion", 0.02, 0.00, "https://docs.perplexity.ai/docs/pricing",
	     "decision model input tokens only", "2026-12-25", true},
	    {"perplexity", "guardian-decider-latest", "completion", 0.02, 0.00, "https://docs.perplexity.ai/docs/pricing",
	     "decision model input tokens only", "2026-12-25", true},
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
	    {"gemini", "gemini-decision-2", "decision", 0.10, 0,
	     "https://aistudio.google.com/docs/models/gemini-decision-2", "decision input tokens only", "2026-12-25", true},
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
	    {"anthropic", "claude-opus-5-6", "completion", 4.00, 20.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-12-23"},
	    {"anthropic", "claude-sonnet-5-6", "completion", 2.00, 10.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-12-23"},
	    {"anthropic", "claude-fable-5", "completion", 10.00, 50.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-12-23"},
	    {"anthropic", "claude-mythos-5-1", "completion", 10.00, 50.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "limited availability, standard text rates",
	     "2026-12-23"},
	    {"anthropic", "claude-mythos-5", "completion", 10.00, 50.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "limited availability, standard text rates",
	     "2026-12-23"},
	    {"anthropic", "claude-opus-5", "completion", 5.00, 25.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-12-23"},
	    {"anthropic", "claude-opus-4-8", "completion", 5.00, 25.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-12-23"},
	    {"anthropic", "claude-opus-4-7", "completion", 5.00, 25.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-12-23"},
	    {"anthropic", "claude-opus-4-6", "completion", 5.00, 25.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-12-23"},
	    {"anthropic", "claude-opus-4-5", "completion", 5.00, 25.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-12-23"},
	    {"anthropic", "claude-sonnet-4-6", "completion", 3.00, 15.00,
	     "https://platform.claude.com/docs/en/about-claude/pricing", "standard text token pricing", "2026-12-23"},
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
	    {"gemini", "gemini-helium", "completion", 1.50, 7.50, "https://ai.google.dev/gemini-api/docs/pricing",
	     "standard text token pricing", "2026-12-23"},
	    {"gemini", "gemini-4-argon", "completion", 4.00, 20.00, "https://ai.google.dev/gemini-api/docs/pricing",
	     "deprecated, routes to Carbon from 2026-12-15", "2026-12-12"},
	    {"moonshot", "kimi-k3", "completion", 3.00, 15.00, "https://platform.kimi.ai/docs/pricing/chat",
	     "standard text token pricing", "2026-12-25"},
	    {"moonshot", "kimi-k3.1-pro", "completion", 2.00, 10.00, "https://platform.kimi.ai/docs/pricing/chat",
	     "standard text token pricing", "2026-12-25"},
	    {"moonshot", "kimi-k3.1-pro-highspeed", "completion", 4.00, 20.00, "https://platform.kimi.ai/docs/pricing/chat",
	     "standard text token pricing", "2026-12-25"},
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
	    {"openrouter", "openai/gpt-5.6-luna", "completion", 0.20, 1.20, "https://openrouter.ai/openai/gpt-5.6-luna",
	     "published text token rates at review time", "2026-12-25"},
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

//! The share of the input price that each model costs for prompt tokens read from the provider's cache and written to
//! it, from the price pages in BuiltinModelPrices(). A name is any part of the model name with dashes instead of dots,
//! because "openai/gpt-5.6-luna", "openai.gpt-5.6-luna" and "gpt-5.6-luna" cost the same. The first match counts.
const std::vector<std::pair<const char *, PromptCacheRates>> &ListedPromptCacheRates() {
	static const std::vector<std::pair<const char *, PromptCacheRates>> rates {
	    {"claude-fable-5-1", {0.025, 1.25}},
	    {"claude-fable-5-2", {0.025, 1.25}},
	    {"claude-mythos-5-1", {0.025, 1.25}},
	    {"claude-mythos-5-2", {0.025, 1.25}},
	    {"claude-opus-5-5", {0.05, 1.25}},
	    {"claude-opus-5-6", {0.05, 1.25}},
	    {"claude-sonnet-5-5", {0.05, 1.25}},
	    {"claude-sonnet-5-6", {0.05, 1.25}},
	    {"claude-", {0.1, 1.25}},
	    {"gpt-6-1", {0.05, 1.25}},
	    {"gpt-6-2", {0.05, 1.25}},
	    {"gpt-6-3", {0.05, 1.25}},
	    {"gpt-6", {0.1, 1.25}},
	    {"gpt-5-6", {0.1, 1.25}},
	    {"gpt-5", {0.1, 1}},
	    {"gpt-4-1", {0.25, 1}},
	    {"gemini-4", {0.05, 1}},
	    {"gemini-helium", {0.05, 1}},
	    {"gemini-hydrogen", {0.05, 1}},
	    {"gemini-carbon", {0.05, 1}},
	    {"gemini-neon", {0.05, 1}},
	    {"gemini-", {0.1, 1}},
	    {"deepseek-v4-flash-0731", {0.014 / 0.44, 1}},
	    {"deepseek-v4-pro", {0.044 / 1.32, 1}},
	    {"deepseek-", {0.02, 1}},
	    // GLM on Mistral.
	    {"zai-glm-5-4", {0.18 / 1.4, 1}},
	    {"zai-glm-5-3-flash", {0.2, 1}},
	    {"zai-glm-", {0.1, 1}},
	    {"glm-5-4", {0.26 / 1.4, 1}},
	    {"glm-5-3-flashx", {0.075 / 0.37, 1}},
	    {"glm-5-3-flash", {0.2, 1}},
	    {"glm-5-3", {0.26 / 1.4, 1}},
	    {"glm-5-2", {0.26 / 1.4, 1}},
	    {"glm-5-1", {0.26 / 1.4, 1}},
	    {"glm-5", {0.2, 1}},
	    {"glm-4-7-flashx", {0.01 / 0.07, 1}},
	    {"glm-4", {0.11 / 0.6, 1}},
	    {"grok-4-7", {0.25, 1}},
	    {"grok-4-6", {0.25, 1}},
	    {"grok-4-5", {0.15, 1}},
	    {"grok-4", {0.16, 1}},
	    {"mistral-large", {0.1, 1}},
	    {"minimax-m4", {0.0625, 1.25}},
	    {"minimax-m3-1-flash", {0.1, 1.25}},
	    {"minimax-m3", {0.2, 1.25}},
	    {"kimi-k3-1-pro-highspeed", {0.05, 1}},
	    {"kimi-k3", {0.1, 1}},
	    {"kimi-k2-5", {0.1 / 0.6, 1}},
	    {"kimi-k2-6", {0.16 / 0.95, 1}},
	    {"kimi-k2-7", {0.2, 1}},
	    {"inkling-2-small", {0.1 / 0.3, 1}},
	};
	return rates;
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

} // namespace

std::string WithoutSnapshotDate(const std::string &model) {
	for (std::string pattern : {"-dddddddd", "-dddd-dd-dd"}) {
		if (model.size() <= pattern.size()) {
			continue;
		}
		auto start = model.size() - pattern.size();
		bool matches = true;
		for (size_t i = 0; i < pattern.size(); i++) {
			auto c = model[start + i];
			matches = matches && (pattern[i] == 'd' ? c >= '0' && c <= '9' : c == pattern[i]);
		}
		if (matches) {
			return model.substr(0, start);
		}
	}
	return model;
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
		entry = index.find(key(provider, WithoutSnapshotDate(model), operation));
	}
	if (entry == index.end()) {
		return false;
	}
	result = *entry->second;
	ApplyCurrentModelPrice(result);
	return true;
}

bool TryFindTaskPrice(const std::string &provider_input, const std::string &model, const std::string &task,
                      ModelPrice &result) {
	auto provider = NormalizeProviderName(provider_input);
	const bool decision = task == "decision";
	const std::string prefix = "@cf/cloudflare/";
	const bool has_prefix = decision && provider == "cloudflare" && StartsWith(model, prefix);
	// The original price table classifies legacy decision models as completions.
	// Keep its SQL schema intact, but disambiguate models that also support chat.
	auto operation = decision && provider != "openai" && provider != "gemini" ? std::string("completion") : task;
	return TryFindBuiltinModelPrice(provider, has_prefix ? model.substr(prefix.size()) : model, operation, result) &&
	       result.decision == decision;
}

PromptCacheRates FindPromptCacheRates(const std::string &model, const std::string &protocol) {
	auto name = LowerAscii(model);
	std::replace(name.begin(), name.end(), '.', '-');
	auto is_digit = [](char c) {
		return c >= '0' && c <= '9';
	};
	for (auto &rate : ListedPromptCacheRates()) {
		std::string listed = rate.first;
		auto pos = name.find(listed);
		if (pos == std::string::npos) {
			continue;
		}
		// Version 5.2 is not the start of a date, as in "claude-fable-5-20260609".
		auto end = pos + listed.size();
		if (end == name.size() || !is_digit(listed.back()) || !is_digit(name[end])) {
			return rate.second;
		}
	}
	return protocol == "anthropic_messages" ? PromptCacheRates {0.1, 1.25} : PromptCacheRates {0.5, 1};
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
	for (auto model : {"autotrust-jev", "clef", "clef-2", "clef-flash", "d1", "d1-omni", "d3", "d3.1-nano", "kev",
	                   "laya", "nemotron-3.5-decision", "nimble", "nimble-v3", "pplx-decider", "pplx-decider-flash",
	                   "strands-decider", "tev1", "tev1:0.8b"}) {
		models.push_back({{"ollama", model, "decision", -1, -1, std::string("https://ollama.com/library/") + model,
		                   "Ollama library", "2026-12-25", true},
		                  false});
	}
	// IDs with no verified comparable price are discoverable without implying a zero rate.
	for (auto model : {"embed-v5.0-pro", "embed-v5.0-fast"}) {
		models.push_back(
		    {{"cohere", model, "embedding", -1, -1, "https://docs.cohere.com/docs/models", "", "2026-12-12"}, false});
	}
	for (auto &spec : ProviderCatalog()) {
		std::string provider = spec.provider;
		if (provider != "typesafe") {
			add_default(provider, spec.default_model, provider == "openai_privacy_filter" ? "redaction" : "completion");
		}
		add_default(provider, spec.embedding_model ? spec.embedding_model : "", "embedding");
		add_default(provider, DefaultDecisionModel(provider), "decision");
	}
	return models;
}

} // namespace duckdb_ai
} // namespace duckdb
