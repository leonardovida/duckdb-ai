---
sidebar_position: 3
title: "Provider guides"
sidebar_label: "Provider guides"
description: "Configure DuckDB AI with Ollama, llama.cpp, OpenAI, Anthropic Claude, Gemini, Azure OpenAI, Bedrock, Vertex AI, Databricks, Snowflake Cortex, OpenRouter and 30 more LLM providers."
keywords: ["DuckDB Ollama", "DuckDB OpenAI", "DuckDB Claude", "DuckDB Gemini", "LLM provider setup", "OpenAI-compatible gateway"]
---

# Provider guides

Find your provider in the [matrix](#provider-matrix) for the name,
environment variable, endpoint and supported tasks. For a first connection,
jump to [Ollama](#ollama), [OpenAI](#openai), [Claude](#claude--anthropic),
[Gemini](#gemini) or an [OpenAI-compatible gateway](#openai-compatible--local-gateway).
For probabilities and typed choices, check [decision models](#decision-models).

[Install and load `ai`](installation.md) in the client you'll use. Run the
examples in a fresh session so earlier model settings don't override a
secret. Use `duckdb` in place of `./build/release/duckdb` if you installed
the standard CLI. Keep keys in your process environment or a managed
secret. The shell examples use placeholders. Avoid entering a real key
in shell history, SQL or a notebook.

After any provider call, inspect the local usage buffer:

```sql
SELECT function_name, provider, protocol, model, http_status, elapsed_ms
FROM ai_usage()
ORDER BY event_id DESC
LIMIT 1;
```

## Find a model for your task

On 0.10.0 or later, start with `ai_model_catalog()`. It reads the bundled
catalog without sending data or checking account access. `ai_models()` lists profiles you created.
Use a provider's exact model ID to pin a pipeline. Compatible models can be
used before they appear in this list.

```sql
SELECT task, provider, model, input_token_price_per_million, source_url
FROM ai_model_catalog()
WHERE task IN ('decision', 'embedding') OR is_default
ORDER BY task, provider, model;
```

The following provider pages document IDs and rates checked on December 12,
2026. A listed model may require approval, a compatible endpoint or a
particular region. NULL prices mean the extension has no applicable rate.

| Workload | Examples and provider sources |
| --- | --- |
| General text, reasoning and structured output | [GPT-6.3 Astra, GPT-6.2 Astra and Sol, GPT-6.1 Terra](https://developers.openai.com/api/docs/models), [Claude Fable 5.2 and limited-access Mythos 5.2](https://platform.claude.com/docs/en/about-claude/models/overview), [Gemini 4 Carbon, Neon and Hydrogen](https://ai.google.dev/gemini-api/docs/pricing) |
| OpenAI-compatible chat endpoints | [Mistral Large 4](https://docs.mistral.ai/models/mistral-large-4-0), [DeepSeek V4 Pro](https://api-docs.deepseek.com/quick_start/pricing), [MiniMax M4](https://platform.minimax.io/docs/guides/pricing-paygo), [GLM-5.4](https://docs.z.ai/guides/overview/pricing), [Kimi K3.1 Pro](https://platform.kimi.ai/docs/pricing/chat) |
| Embeddings | [OpenAI text-embedding-3-large](https://developers.openai.com/api/docs/models/text-embedding-3-large), [Cohere Embed v5](https://docs.cohere.com/docs/models), [Workers AI embeddings](https://developers.cloudflare.com/workers-ai/platform/pricing/) |
| Routing across hosts | [OpenRouter model feed](https://openrouter.ai/api/v1/models). Use the full ID including the organization, for example `qwen/qwen4-35b-a3b`. Feed prices can change with the route. |

## Provider matrix

| Provider | Protocol | Default model | Credentials | Base URL behavior |
| --- | --- | --- | --- | --- |
| [`ollama`](#ollama) | Ollama chat and embeddings | `llama3.2`; embeddings use `nomic-embed-text` | Optional `OLLAMA_API_KEY` | Defaults to `http://localhost:11434`; `OLLAMA_HOST` overrides it. An ending of `/api` or `/v1` is accepted. |
| [`openai`](#openai) | Chat, embeddings and Decisions | `gpt-5.6-luna`; embeddings use `text-embedding-3-small` | `OPENAI_API_KEY` | Defaults to `https://api.openai.com/v1`. |
| [`azure`](#azure-openai) | OpenAI-compatible chat and embeddings | `gpt-5.6-luna`; embeddings use `text-embedding-3-small` | `AZURE_OPENAI_API_KEY` | Appends `/openai/v1` to `AZURE_OPENAI_BASE_URL`, `AZURE_OPENAI_ENDPOINT`, or secret `BASE_URL` when needed. The full endpoint of a deployment is used as it is. |
| [`anthropic`](#claude--anthropic) / `claude` | Anthropic Messages | `claude-haiku-5-5` | `ANTHROPIC_API_KEY` or `CLAUDE_API_KEY` | Defaults to `https://api.anthropic.com/v1`. Appends `/v1` when needed, as the Anthropic SDKs do. |
| [`bedrock`](#amazon-bedrock) | OpenAI-compatible chat | `openai.gpt-oss-120b` | `AWS_BEDROCK_API_KEY`, `AWS_BEARER_TOKEN_BEDROCK`, or `BEDROCK_API_KEY` | Set `AWS_REGION`, `AWS_BEDROCK_REGION`, `AWS_BEDROCK_BASE_URL`, or secret `BASE_URL`. |
| [`cerebras`](#cerebras) | OpenAI-compatible chat | `gpt-oss-120b` | `CEREBRAS_API_KEY` | Defaults to `https://api.cerebras.ai/v1`. |
| [`cloudflare`](#cloudflare-workers-ai) / `workers_ai` | OpenAI-compatible chat and embeddings | `@cf/zai-org/glm-4.7-flash`; embeddings use `@cf/baai/bge-base-en-v1.5` | `CLOUDFLARE_API_KEY`, `CLOUDFLARE_API_TOKEN`, or `CLOUDFLARE_AUTH_TOKEN` | Derives the endpoint from `CLOUDFLARE_ACCOUNT_ID`, or accepts `CLOUDFLARE_WORKERS_AI_BASE_URL`, `CLOUDFLARE_AI_BASE_URL`, or secret `BASE_URL`. |
| [`cohere`](#cohere) | OpenAI-compatible chat and embeddings | `command-a-plus-05-2026`; embeddings use `embed-v4.0` | `COHERE_API_KEY` | Defaults to `https://api.cohere.ai/compatibility/v1`. |
| [`dashscope`](#alibaba-cloud-model-studio--dashscope) / `qwen` | OpenAI-compatible chat and embeddings | `qwen-plus`; embeddings use `text-embedding-v4` | `DASHSCOPE_API_KEY`, `ALIBABA_API_KEY`, or `QWEN_API_KEY` | Defaults to `https://dashscope-intl.aliyuncs.com/compatible-mode/v1`; override with a workspace-specific base URL when needed. |
| [`deepinfra`](#deepinfra) | OpenAI-compatible chat and embeddings | `meta-llama/Meta-Llama-3.1-8B-Instruct-Turbo`; embeddings use `BAAI/bge-large-en-v1.5` | `DEEPINFRA_API_KEY` | Defaults to `https://api.deepinfra.com/v1/openai`. |
| [`fireworks`](#fireworks-ai) | OpenAI-compatible chat and embeddings | `accounts/fireworks/models/glm-5p3-flash`; embeddings use `nomic-ai/nomic-embed-text-v1.5` | `FIREWORKS_API_KEY` | Defaults to `https://api.fireworks.ai/inference/v1`. |
| [`gemini`](#gemini) / `gcp` / `google` | Chat, embeddings and Google Decisions | `gemini-3.8-flash`, `gemini-embedding-2`, `gemini-decision-1` | `GEMINI_API_KEY` | Defaults to Google's OpenAI-compatible endpoint. |
| [`groq`](#groq) | OpenAI-compatible chat | `openai/gpt-oss-20b` | `GROQ_API_KEY` | Defaults to `https://api.groq.com/openai/v1`. |
| [`huggingface`](#hugging-face) / `hf` | OpenAI-compatible chat | `openai/gpt-oss-120b` | `HF_TOKEN`, `HUGGINGFACE_API_KEY`, or `HUGGING_FACE_HUB_TOKEN` | Defaults to `https://router.huggingface.co/v1`. |
| [`hunyuan`](#tencent-tokenhub--hunyuan) / `tencent_hunyuan` | OpenAI-compatible chat through Tencent TokenHub | `hy3` | `HUNYUAN_API_KEY`, `TOKENHUB_API_KEY`, or `TENCENT_TOKENHUB_API_KEY` | Defaults to `https://tokenhub.tencentmaas.com/v1`; `TOKENHUB_BASE_URL` selects another TokenHub region. |
| [`minimax`](#minimax) | OpenAI-compatible chat | `MiniMax-M3.1-Flash` | `MINIMAX_API_KEY` or `MINI_MAX_API_KEY` | Defaults to `https://api.minimax.io/v1`. |
| [`mimo`](#xiaomi-mimo) / `xiaomi` | OpenAI-compatible chat | `mimo-v2.6-flash` | `MIMO_API_KEY` (sent in the `api-key` header) | Defaults to `https://api.xiaomimimo.com/v1`. |
| [`mistral`](#mistral) | OpenAI-compatible chat and embeddings | `mistral-small-latest`; embeddings use `mistral-embed` | `MISTRAL_API_KEY` | Defaults to `https://api.mistral.ai/v1`. |
| [`moonshot`](#moonshot-ai--kimi) / `kimi` | OpenAI-compatible chat | `kimi-k3` | `MOONSHOT_API_KEY` or `KIMI_API_KEY` | Defaults to `https://api.moonshot.ai/v1`. |
| [`nebius`](#nebius-token-factory) / `nebius_token_factory` | OpenAI-compatible chat | `Qwen/Qwen3-30B-A3B-Instruct-2507` | `NEBIUS_API_KEY` or `TOKEN_FACTORY_API_KEY` | Defaults to `https://api.tokenfactory.nebius.com/v1`. |
| [`nvidia`](#nvidia-nim) / `nvidia_nim` | OpenAI-compatible chat | `nvidia/nemotron-3-super-120b-a12b` | `NVIDIA_API_KEY` | Defaults to `https://integrate.api.nvidia.com/v1`. |
| [`zai`](#zai) / `zhipu` | OpenAI-compatible chat and embeddings | `glm-4.7-flash`; embeddings use `embedding-3` | `ZAI_API_KEY` | Defaults to `https://api.z.ai/api/paas/v4`. |
| [`deepseek`](#deepseek) | OpenAI-compatible chat | `deepseek-flash` | `DEEPSEEK_API_KEY` | Defaults to `https://api.deepseek.com`. |
| [`openrouter`](#openrouter) | OpenAI-compatible chat and embeddings | `openai/gpt-5.6-luna`; embeddings use `openai/text-embedding-3-small` | `OPENROUTER_API_KEY` | Defaults to `https://openrouter.ai/api/v1`. |
| [`databricks`](#databricks) | OpenAI-compatible chat | `databricks-gpt-oss-120b` | `DATABRICKS_TOKEN` | Derives `/serving-endpoints` from `DATABRICKS_HOST`, or accepts full Model Serving, AI Gateway, or chat-completions URLs. |
| [`snowflake`](#snowflake-cortex-rest) | OpenAI-compatible chat | `claude-sonnet-4-5` | `SNOWFLAKE_PAT` or `SNOWFLAKE_TOKEN` | Derives `/api/v2/cortex/v1` from Snowflake account URL, host, or account id. |
| [`perplexity`](#perplexity) / `pplx` | OpenAI-compatible chat; Decisions API for `ai_decide` | `sonar`; decisions use `pplx-decider-v1.1-27b` | `PERPLEXITY_API_KEY` | Defaults to `https://api.perplexity.ai`. |
| [`poe`](#poe) | OpenAI-compatible chat | `GPT-5.4` | `POE_API_KEY` | Defaults to `https://api.poe.com/v1`. |
| [`qianfan`](#baidu-qianfan--ernie) / `ernie` | OpenAI-compatible chat | `ernie-5.1` | `QIANFAN_API_KEY`, `BAIDU_QIANFAN_API_KEY`, or `BAIDU_API_KEY` | Defaults to `https://qianfan.baidubce.com/v2`. |
| [`sambanova`](#sambanova-cloud) | OpenAI-compatible chat | `MiniMax-M3.1-Flash` | `SAMBANOVA_API_KEY` | Defaults to `https://api.sambanova.ai/v1`. |
| [`siliconflow`](#siliconflow) | OpenAI-compatible chat | `Qwen/Qwen2.5-72B-Instruct` | `SILICONFLOW_API_KEY` | Defaults to `https://api.siliconflow.com/v1`. |
| [`together`](#together-ai) | OpenAI-compatible chat and embeddings | `Qwen/Qwen3.5-9B`; embeddings need `model := ...` | `TOGETHER_API_KEY` | Defaults to `https://api.together.xyz/v1`. |
| [`stepfun`](#stepfun) / `step` | OpenAI-compatible chat | `step-3.5-flash` | `STEPFUN_API_KEY` or `STEP_API_KEY` | Defaults to `https://api.stepfun.com/v1`. |
| [`vercel`](#vercel-ai-gateway) / `vercel_ai_gateway` | OpenAI-compatible chat and embeddings | `openai/gpt-5.6-luna`; embeddings use `openai/text-embedding-3-small` | `AI_GATEWAY_API_KEY`, `VERCEL_AI_GATEWAY_API_KEY`, or `VERCEL_OIDC_TOKEN` | Defaults to `https://ai-gateway.vercel.sh/v1`. |
| [`vertex`](#google-vertex-ai) / `google_vertex` | OpenAI-compatible chat | `google/gemini-3.8-flash` | `VERTEX_AI_ACCESS_TOKEN`, `GOOGLE_CLOUD_ACCESS_TOKEN`, or `VERTEX_API_KEY` | Derives the endpoint from `GOOGLE_CLOUD_PROJECT`, or accepts `VERTEX_AI_BASE_URL`, `GOOGLE_VERTEX_BASE_URL`, or secret `BASE_URL`. |
| [`volcengine`](#volcengine-ark--doubao) / `doubao` | OpenAI-compatible chat | `doubao-seed-2-1-pro-260628` | `VOLCENGINE_API_KEY`, `ARK_API_KEY`, or `DOUBAO_API_KEY` | Defaults to `https://ark.cn-beijing.volces.com/api/v3`. |
| [`xai`](#xai--spacexai) / `grok` | OpenAI-compatible chat | `grok-4.6` | `XAI_API_KEY` | Defaults to `https://api.x.ai/v1`. |
| [`typesafe`](#typesafe-jev) / `jev` | TypeSafe System One decisions | `jev-latest` | `TYPESAFE_API_KEY` | Defaults to `https://api.typesafe.ai/v1` and calls `/systemone`. |
| [`systemone`](#decision-models) / `decision` | Any System One decision endpoint | none; pass `model :=` or set `SYSTEMONE_MODEL` | Optional `SYSTEMONE_API_KEY` | Requires `base_url`, `SYSTEMONE_BASE_URL` or secret `BASE_URL`; calls `/v1/systemone`. |
| [`openai_privacy_filter`](#openai-privacy-filter) | Dedicated redaction endpoint | `openai/privacy-filter` | Optional `OPENAI_PRIVACY_FILTER_API_KEY` | Defaults to `http://localhost:8080` and calls `POST /redact`. |
| [`openai_compatible`](#openai-compatible--local-gateway) / `local` | OpenAI-compatible chat and embeddings | `gpt-4o-mini`; embeddings use `text-embedding-3-small` | Optional `OPENAI_COMPATIBLE_API_KEY` | Requires `BASE_URL` or `OPENAI_COMPATIBLE_BASE_URL`. |
| [`llamacpp`](#llamacpp) / `llama.cpp` | OpenAI-compatible chat and embeddings | `default` (llama-server answers with its loaded model) | Optional `LLAMACPP_API_KEY` (`llama-server --api-key`) | Defaults to `http://localhost:8080/v1`. Embeddings need `llama-server --embeddings`. |

For guidance on choosing providers, credentials, logging, cost, throughput, and
PII workflows, see [Best practices](best-practices.md).

## Native APIs for reasoning providers

This section covers the native APIs of DeepSeek, Qwen, GLM/Z.ai, Kimi,
MiniMax, Tencent HY3/HY4 and Xiaomi MiMo: reasoning, tool calls and
Anthropic-style Messages endpoints. The native JSON interface described in the [function reference](functions.md#native-provider-json)
preserves reasoning and tools across protocol round trips. All model IDs are
passed through, including account-specific deployments and dated versions.
Models do not need a built-in pricing/catalog entry to be called.

The table is a documentation snapshot reviewed on **2026-09-14**, not a live
account availability check. Native transport is tested with mock HTTP for all
seven providers. Real inference, model limits, regional availability and pricing
are **not live-verified**. No new hard-coded prices or limits are inferred from
model names. Check each linked catalog for current lifecycle and account terms.

| Provider | Chat selection | Other documented text APIs and endpoints | Credentials |
| --- | --- | --- | --- |
| DeepSeek | `deepseek`; explicit V4 Flash/Pro model IDs | [Thinking/tools](https://api-docs.deepseek.com/guides/thinking_mode), JSON output; FIM uses a separately selected beta endpoint/model | `DEEPSEEK_API_KEY` |
| Qwen | `qwen` / `dashscope`; explicit Qwen model ID | [Chat/Responses/embeddings](https://docs.qwencloud.com/api-reference/toolkitframework/openai-compatible/overview); Messages at `https://dashscope-intl.aliyuncs.com/apps/anthropic/v1/messages`; Responses at `https://dashscope-intl.aliyuncs.com/api/v2/apps/protocols/compatible-mode/v1/responses` | `DASHSCOPE_API_KEY` / `QWEN_API_KEY` |
| GLM | `zai`; explicit GLM model ID | [Chat](https://docs.z.ai/api-reference/llm/chat-completion), embeddings; [Messages](https://docs.z.ai/devpack/tool/claude) at `https://api.z.ai/api/anthropic/v1/messages` | `ZAI_API_KEY` |
| Kimi | `kimi` / `moonshot`; explicit Kimi ID | [Chat/Responses/Messages](https://platform.moonshot.ai/docs/introduction); Messages at `https://api.moonshot.ai/anthropic/v1/messages` | `MOONSHOT_API_KEY` / `KIMI_API_KEY` |
| MiniMax | `minimax`; explicit MiniMax ID | [Messages](https://platform.minimax.io/docs/api-reference/text-chat-anthropic) at `https://api.minimax.io/anthropic/v1/messages` | `MINIMAX_API_KEY` |
| Tencent | `hunyuan` / `tencent`; `hy3`, `hy4-preview` | [Chat, Responses, Messages](https://www.tencentcloud.com/document/product/1300/80632); append the respective path to the selected regional host | `HUNYUAN_API_KEY` / `TOKENHUB_API_KEY` |
| MiMo | `mimo`, `xiaomi`, `xiaomi_mimo`; `mimo-v2.6-flash` default, explicit IDs supported | [Chat](https://mimo.mi.com/docs/en-US/api/chat/openai-api) at `https://api.xiaomimimo.com/v1/chat/completions`; [Messages](https://mimo.mi.com/docs/en-US/api/chat/anthropic-api) at `https://api.xiaomimimo.com/anthropic/v1/messages` | `MIMO_API_KEY` via `api-key` header |

Tencent's documented regional bases are Singapore
`https://tokenhub-intl.tencentcloudmaas.com/v1`, Guangzhou
`https://tokenhub.tencentcloudmaas.com/v1`, and US
`https://tokenhub-us.tencentcloudmaas.tech/v1`. Select the region matching your
key explicitly. The extension's default, `https://tokenhub.tencentmaas.com/v1`, is
kept for existing setups.
HY4 is a preview; activation and model availability are controlled by Tencent.

Qwen native reranking has model-dependent paths and payloads. Use
[`qwen3-rerank`](https://www.alibabacloud.com/help/en/model-studio/text-rerank-api)
with the full workspace `/compatible-mode/v1/reranks` endpoint, `api := 'rerank'`,
and a body containing `model`, `query`, `documents`, and optional `top_n`.
GTE reranking uses nested `input`/`parameters` and a different endpoint; send its
documented body unchanged. The existing `ai_rerank` is completion-based scoring,
not a claim that every provider has a native reranking model. No native embeddings
or reranking are claimed for providers without a verified public reference.

Reasoning options vary: DeepSeek, GLM and MiMo use `thinking`; Qwen uses
`enable_thinking` and supports `preserve_thinking` on selected models. Preserve
returned reasoning state when replying to tool calls. Some Qwen models require
streaming; use native JSON with `stream:true` and read the buffered event array.
Use the provider's JSON-object response format when JSON Schema is unsupported,
then validate the result locally. Coding/subscription keys may require different
endpoints from general API keys. No automatic account, region or protocol fallback
is performed. Image, audio, video generation and asynchronous media jobs are out
of scope for this extension.

```sql
SELECT ai_complete('Explain columnar storage.', provider := 'mimo',
  request_options := '{"thinking":{"type":"disabled"}}', max_tokens := 256);
```

## Response schemas

Providers support different parts of JSON Schema and answer the rest with HTTP
400. The extension adapts `response_schema` to the provider:

- An object that lists `properties` gets `"additionalProperties": false` where
  the provider asks for it, for example OpenAI, Azure and Claude.
- OpenAI and compatible APIs guarantee the format of a reply (`"strict": true`)
  only when `required` lists every property. With an optional property, the
  extension sends `"strict": false`, and the model follows the schema without a
  guarantee. To get the guarantee, require the property and allow `null`:
  `{"type": ["string", "null"]}`. Cerebras and Volcengine allow optional
  properties, but have no guarantee for a schema with `not`, `if` or
  `patternProperties`. Cerebras also has none for free-form objects and for
  recursive schemas.
- A limit that the provider does not support, such as `minimum` and `maxItems`
  for Claude, moves to the `description`, where the model still reads it.
- The schema goes into the system prompt when the API has no parameter for it or
  the model does not apply it. This is the case for DeepSeek, MiMo, SiliconFlow,
  Z.ai, MiniMax and DashScope, and for some models of other providers:
  - Groq: all models but GPT-OSS, Qwen 3.8 and Muse Spark, and every
    `ai_chat_stream`.
  - Baidu Qianfan: ERNIE models before 5.5.
  - Snowflake: all models but Claude and OpenAI's GPT.
  - Databricks: Claude 5.5 and later.

`ai_complete_json`, `ai_complete_record` and `ai_extract_record` check every
reply against the schema as you wrote it.
[`ai_completion_request_json`](functions.md#ai_completion_request_jsonprompt-model-provider)
shows what a provider receives.

`response_format := 'json_object'` asks for JSON without a schema. Claude and
Perplexity have no such mode, so the system prompt gets the sentence
`Return only valid JSON.` instead. Other providers get this sentence when the
request does not mention JSON, because OpenAI and others reject it otherwise.

## Decision models

Decision models answer typed questions about an input with probabilities
instead of generating text. Use them for classification,
routing, moderation and triage at high volume. `ai_decide` sends the same SQL
to every supported provider; see the [function reference](functions.md#ai_decidestate-questions-)
for question types and result fields.

| Provider | Default model | Setup |
| --- | --- | --- |
| [OpenAI Decisions](https://developers.openai.com/api/docs/guides/decisions) | `gpt-6-luna` | `OPENAI_API_KEY` |
| [Google Decisions](https://aistudio.google.com/docs/decisions-api) | `gemini-decision-1` (also `gemini-decision-2`) | `GEMINI_API_KEY` |
| [TypeSafe Jev](#typesafe-jev) | `jev-latest` | `TYPESAFE_API_KEY` |
| Cloudflare Clef | `clef` (also `clef-2`, `clef-omni`, `clef-flash`) | `CLOUDFLARE_API_KEY` and `CLOUDFLARE_ACCOUNT_ID`, as for [Workers AI](#cloudflare-workers-ai) |
| Perplexity | `pplx-decider-v1.1-27b` (also `pplx-decider-v1.3` and `pplx-decider-flash-v1.3`) | `PERPLEXITY_API_KEY` |
| Ollama | `nimble` (also `d3`, `nimble-v3`, `tev1` and others) | Ollama 0.35 or later, no key |
| Any `/v1/systemone` endpoint (`systemone`) | none, `model` is required | `base_url := ...` or `SYSTEMONE_BASE_URL`; `model := ...` or `SYSTEMONE_MODEL`; optional `SYSTEMONE_API_KEY` |

```sql
-- Local, no API key: ollama pull nimble
SELECT ai_decide('Checkout fails for every customer', {
    team: MAP {'billing': 'Payments and refunds', 'technical': 'Errors and outages'},
    urgent: MAP {'true': 'Needs action now', 'false': 'Can wait'}
}, provider := 'ollama') AS decision;

-- Cloudflare Workers AI
SELECT ai_decide(body, {team: MAP {'billing': 'Payments', 'technical': 'Errors'}},
                 provider := 'cloudflare', model := 'clef-flash') AS decision
FROM support_tickets;

-- A self-hosted Clef or another System One compatible service
CREATE OR REPLACE SECRET decisions (
    TYPE duckdb_ai,
    AI_PROVIDER 'systemone',
    BASE_URL 'https://decisions.internal.example',
    MODEL 'clef'
);
SELECT ai_decide(body, {spam: MAP {'true': 'Spam', 'false': 'Legitimate'}}, secret := 'decisions')
FROM messages;
```

vLLM 0.32 or later and SGLang 0.5.21 or later answer decisions with chat models
such as Qwen3 too, at the same `/v1/systemone` path:

```sql
-- In a terminal: vllm serve Qwen/Qwen3-0.6B
SELECT ai_decide('Checkout fails for every customer', {urgent: 'Does this need an answer today?'},
                 provider := 'systemone', base_url := 'http://localhost:8000', model := 'Qwen/Qwen3-0.6B');
```

Each question field becomes a result field. A choice returns `<field>`
`VARCHAR` plus `<field>_confidence`, a yes/no question returns `<field>` as the
probability of yes, and a score returns the level index as a `DOUBLE`, so a
query can filter on `decision.urgent > 0.5`.

Choosing a decision model for a chat provider does not change that provider's
chat or embedding behavior: `ai_complete(..., provider := 'cloudflare')` still
uses Workers AI chat models. `ai_decide` ignores the session settings
`duckdb_ai_model` and `duckdb_ai_base_url`, and the `MODEL` of a chat
provider's secret, because they name chat models. Set the model with
`model := ...` or `<PROVIDER>_DECISION_MODEL`, for example
`CLOUDFLARE_DECISION_MODEL=clef-flash` or `OLLAMA_DECISION_MODEL=tev1`.

Per-question `instructions` (the `{instructions, criteria}` form) work with
every provider. TypeSafe batches by default. Other providers send one request
per row unless you opt into [shared batches](cookbooks/batch-planning.md). For a single yes/no probability, write a
question as a string. The preview below does not call the provider.

```sql
SELECT ai_decision_request_json('My order is damaged.',
    {damaged: 'Does the customer report damage?'}, provider := 'openai');
```

[OpenAI Decisions](https://developers.openai.com/api/reference/resources/decisions/methods/create/)
uses GPT-6 Luna and accepts up to 400 questions. The extension converts its
named answer array to the same SQL fields as the other providers. A refusal
fails that row. For partial answers, use the native interface described below.

For [Perplexity](https://docs.perplexity.ai/docs/decisions/decisions), choose a
versioned model for stable thresholds or use `pplx-decider-latest` and
`pplx-decider-flash-latest` to follow updates. Recalibrate on a labeled
sample after changing models. [Cloudflare Clef 2](https://developers.cloudflare.com/workers-ai/models/clef-2/)
takes the same SQL question types. The [Ollama decision library](https://ollama.com/search?c=decision)
lists local model tags. Check that the selected tag supports your question
types and is installed on the server.

For provider-specific features, use `ai_provider_call` with
`api := 'decisions'` and the complete endpoint. For example,
[Clairic](https://developers.cloudflare.com/workers-ai/models/clairic/) and
[Clairic Flash](https://developers.cloudflare.com/workers-ai/models/clairic-flash/)
use `fields` in place of choice questions. Set the full endpoint in a
matching secret or use it as the configured provider origin. This example
requires Cloudflare credentials and sends the invoice text to Workers AI.

```sql
SELECT ai_provider_call(
    '{"model":"clairic","state":"Total USD 45","fields":{"amount":{"type":"number"}}}',
    provider := 'cloudflare', api := 'decisions',
    base_url := 'https://api.cloudflare.com/client/v4/accounts/ACCOUNT_ID/ai/run/@cf/cloudflare/clairic',
    return_result := true
) AS r;
```

Replace `ACCOUNT_ID` with your account ID. On success,
`json_extract(r.value, '$.answers.amount.value')` reads the amount. Use
`r.error` to separate failed calls. For OpenAI and Perplexity the complete
endpoint ends in `/v1/decisions`. For Gemini it ends in `/v1beta/decisions`.

## TypeSafe Jev

Jev evaluates state against typed questions and returns probabilities, choices,
and rubric scores. It does not generate text or embeddings. Use `typesafe` (or
its alias `jev`) for the direct TypeSafe API. The supported entry points are
`ai_decide`, `ai_jev`, `ai_provider_call`, `ai_classify`, and `ai_filter`.
Other AI task functions, including `ai_score`, require a completion provider.
Generation options such as `temperature`, `max_tokens`, and `system_prompt`
are rejected.

```sh
export TYPESAFE_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;
CREATE OR REPLACE SECRET typesafe_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'typesafe',
    MODEL 'jev-latest'
);

SELECT ai_decide('I was charged twice. Please refund me.', {
    department: MAP {'billing': 'Payments and refunds', 'other': 'Other requests'},
    refund_requested: {instructions: 'Does the text explicitly request a refund?',
                       criteria: MAP {'true': 'Asks for money back', 'false': 'Does not ask for money back'}}
}, provider := 'typesafe', secret := 'typesafe_ai') AS decision;
```

Use `decision.department`, `decision.department_confidence` and
`decision.refund_requested` downstream. With TypeSafe, `ai_decide` batches up
to 32 rows per request. `ai_jev(text, questions)` is the same call with the
provider fixed to TypeSafe. Follow the
[typed decisions cookbook](cookbooks/jev-decisions.md) to save results before
filtering or exporting them.

`ai_classify` and `ai_filter` also accept `provider := 'typesafe'`:
classification sends a native choice question, and filtering sends a yes/no
question and returns `true` when its probability is at least `0.5`. Both send
one request per row.

```sql
SELECT ai_classify(
    'I was charged twice.', ['billing', 'technical', 'other'],
    secret := 'typesafe_ai'
) AS department;
```

For full probability distributions, the resolved model version or shared
state, use `ai_provider_call`:

```sql
SELECT ai_provider_call(
    '{
      "model": "jev-1.13.0",
      "state": "I was charged twice. Please refund the duplicate.",
      "questions": {
        "refund_requested": {
          "type": "noul",
          "instructions": "Does the text explicitly request a refund?"
        },
        "department": {
          "type": "choice",
          "instructions": "Which team should handle this?",
          "criteria": {
            "billing": "Payments and refunds",
            "other": "Other requests"
          }
        }
      }
    }',
    secret := 'typesafe_ai'
);
```

Native requests specify `model` in the body, even when a secret contains a model.
The result preserves the complete response, including `answers`, per-option
probabilities, confidence, the resolved model version, and usage. The extension
appends `/systemone` to the base URL automatically.

As checked on December 24, 2026, `jev-latest` points to `jev-1.14.0` and
`jev-preview` points to `jev-1.16.0`. Input costs $0.042 per million tokens and
output is free. TypeSafe charges half that rate for `jev-1.16.0` through December
31, 2026, but `ai_usage()` estimates the standard rate. Pin the version when tuning
decision thresholds, because an alias can move to another model. Choice supports up to
255 options, and Score accepts 2 to 10 ordered levels. A Score uses the level
indices, so a three-level rubric produces values from 0 to 2.

The extension's mock tests check HTTP contracts, not Jev's live latency or
prediction quality. Follow the [typed decisions cookbook](cookbooks/jev-decisions.md)
to reduce repeated state and calls. See TypeSafe's
[API reference](https://docs.typesafe.ai/api),
[models and limits](https://docs.typesafe.ai/models), and
[known limitations](https://docs.typesafe.ai/model-jaggedness/jev-1.13).

## Ollama

Start [Ollama](https://ollama.com/download) locally. If you run
`ollama serve` in a terminal, keep it open and run these commands
in a second terminal. The embedding model is only needed for `ai_embed`.

```sh
ollama pull llama3.2
ollama pull nomic-embed-text
duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET ollama_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'ollama',
    MODEL 'llama3.2'
);

SELECT ai_complete(
    'Write one sentence about why DuckDB is useful for analytics.',
    secret := 'ollama_ai',
    timeout_seconds := 120
) AS answer;

SELECT ai_embed(
    'DuckDB local analytics',
    secret := 'ollama_ai',
    model := 'nomic-embed-text'
)[1] AS first_embedding_value;
```

If Ollama runs on a non-default host, set `OLLAMA_HOST` before starting DuckDB or
add `BASE_URL 'http://host:11434'` to the secret. `OLLAMA_HOST` accepts the
same forms as Ollama itself, such as `192.168.1.5`, `localhost:11500` or
`0.0.0.0`. A missing port means 11434. The base URLs in Ollama's documentation,
`http://localhost:11434/api` and `http://localhost:11434/v1`, work too.

For [Ollama's cloud](https://docs.ollama.com/cloud), set
`OLLAMA_HOST=ollama.com` and `OLLAMA_API_KEY`.

Ollama has a limited context, often 4,096 tokens on small machines. A longer
prompt fails with a clear error instead of losing its beginning. Raise the limit
for the server with `OLLAMA_CONTEXT_LENGTH=16384 ollama serve`, or for one call:

```sql
SELECT ai_complete('...', provider := 'ollama',
    request_options := '{"options": {"num_ctx": 16384}}');
```

`ai_agg` sends up to 100,000 characters in one request, which is more than this
limit. For large groups, add `max_context_chars := 12000`. The function then
reads the group in parts.

`ai_embed` differs: Ollama embeds the beginning of a text that is too long and
reports no error. Split long texts with `ai_generate_chunks()` first.

Without a model setting, `provider := 'ollama'` uses `llama3.2`, so pull that
model or set one as shown. For `ai_decide`, also run `ollama pull nimble`
(Ollama 0.35 or later). `ai_decide` ignores the secret's chat model and uses
`nimble` unless you pass `model := ...` or set `OLLAMA_DECISION_MODEL`.

## OpenAI

```sh
export OPENAI_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET openai_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'openai',
    MODEL 'gpt-5.6-luna'
);

SELECT ai_complete(
    'Summarize DuckDB in one short sentence.',
    secret := 'openai_ai'
) AS answer;

SELECT ai_complete_json(
    'Return a JSON object with keys "name" and "kind" for DuckDB.',
    secret := 'openai_ai',
    response_schema := '{
      "type": "object",
      "properties": {
        "name": {"type": "string"},
        "kind": {"type": "string"}
      },
      "required": ["name", "kind"]
    }'
) AS profile_json;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'openai_ai',
    model := 'text-embedding-3-small'
)[1] AS first_embedding_value;
```

For text completions, choose `gpt-6.3-astra`, `gpt-6.2-astra`,
`gpt-6.2-sol`, `gpt-6.1-terra`, `gpt-6.1-sol`, `gpt-6-astra`, `gpt-6-sol`
or `gpt-6-luna`. The existing default
remains `gpt-5.6-luna`. These models support this extension's Chat Completions
requests without tools.
Use `request_options` for provider-native controls such as `reasoning_effort`.

OpenAI rejects `temperature` when a model reasons, so the extension leaves it out
for GPT-5 and later and for `o1`, `o3` and `o4-mini`. To use a temperature, turn
reasoning off with `request_options := '{"reasoning_effort":"none"}'`. GPT-5.1 to
GPT-5.4 do not reason by default and need no option. GPT-5, GPT-6 Astra and the Sol
models from GPT-6.1 on always reason. The same applies to these models on Azure and
Amazon Bedrock and with `openai_compatible`.

With `prompt_cache := true` and a stable system prompt, the extension uses an
explicit cache breakpoint for GPT-6. Built-in estimates apply
[standard long-context rates](https://developers.openai.com/api/docs/pricing)
to GPT-6 and GPT-5.6 requests above 272,000 input tokens. Regional,
Batch/Flex/Fast, and hosted-tool charges require separate accounting. See
[`ai_model_prices()`](functions.md#ai_model_prices) for the catalog rates.

A model can decline a request in its own words. The call then fails with
`AI provider declined to answer (refusal: ...)`, and the tokens still appear in
`ai_usage()`.

## Azure OpenAI

Use your Azure OpenAI resource URL and deployment name. The extension appends
`/openai/v1` to the base URL when needed. The full endpoint of a deployment,
`https://my-resource.openai.azure.com/openai/deployments/NAME/chat/completions?api-version=...`,
also works as `BASE_URL`.

```sh
export AZURE_OPENAI_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET azure_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'azure',
    BASE_URL 'https://my-resource.openai.azure.com',
    MODEL 'gpt-5.6-luna'
);

SELECT ai_complete(
    'Explain DuckDB to a data analyst in one sentence.',
    secret := 'azure_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'azure_ai',
    model := 'text-embedding-3-small'
)[1] AS first_embedding_value;
```

If your Azure deployment names differ from the model names above, use the
deployment name in `MODEL` or `model := ...`.
The default deployment name is `gpt-5.6-luna`, because Azure no longer offers
`gpt-4o` to new deployments.

`max_tokens` goes out as `max_completion_tokens`, which reasoning models require.
A `BASE_URL` with an `api-version` from before September 2024 gets the older
`max_tokens`. For a deployment with the name of a reasoning model, the extension
leaves out `temperature`, [as it does for OpenAI](#openai).

## Claude / Anthropic

```sh
export ANTHROPIC_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET claude_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'anthropic',
    MODEL 'claude-haiku-5-5'
);

SELECT ai_complete(
    'Explain DuckDB in one concise paragraph.',
    secret := 'claude_ai',
    max_tokens := 160
) AS answer;

SELECT ai_summarize(
    'DuckDB is an in-process analytical database built for fast local queries.',
    secret := 'claude_ai',
    max_tokens := 80
) AS summary;

SELECT ai_complete_json(
    'Extract DuckDB as a database profile.',
    secret := 'claude_ai',
    response_schema := '{
      "type": "object",
      "properties": {"name": {"type": "string"}},
      "required": ["name"],
      "additionalProperties": false
    }'
) AS profile;
```

For a gateway, set `ANTHROPIC_BASE_URL` or the secret `BASE_URL` to the same URL
as for Claude Code and the Anthropic SDKs, such as
`https://gateway.example.com/anthropic`. The extension adds `/v1/messages`. A URL
that already ends with `/v1` works too, and a URL that ends with `/messages` is
used as it is.

For `response_schema := ...`, the extension sends Anthropic's
`output_config.format` JSON Schema request shape. Claude is configured for
completion calls; embeddings are not configured for this provider.

The default model is `claude-haiku-5-5`. Set `model := 'claude-opus-5-6'`,
`claude-sonnet-5-6` or `claude-fable-5-2` for larger models, or
`claude-haiku-4-5` to keep the previous default. Claude 4.7 and later reject
sampling parameters, so the extension omits `temperature` for them, also when
another provider serves the model.

The 5.x models think before they answer, and that counts towards `max_tokens`.
The default limit is 16,000 tokens for Claude 4.7 and later, and 4,096 for
earlier models. Raise `max_tokens` if a call reports that the limit was reached.
Claude 4.7 and later also count about 30% more tokens for the same text.

Claude can decline a request. The call then fails with
`AI provider declined to answer (refusal)`, and the tokens still appear in
`ai_usage()`.

`ai_complete` does not run tools. When `request_options` has tools and the turn
stops for one, the call fails with `AI provider response stopped for a tool`. Use
[`ai_provider_call`](functions.md#native-provider-json) to continue such a turn.

Built-in estimates use standard text rates and model-specific cache-read
prices; long-context and other service charges require separate accounting.

## Gemini

Gemini chat and embeddings use Google's OpenAI-compatible endpoint.
For typed decisions, use the same credentials and `provider := 'gemini'`.
The extension sends text to Google's [Decisions API](https://aistudio.google.com/docs/decisions-api)
at `/v1beta/decisions` with the `x-goog-api-key` header. It selects
`gemini-decision-1` independently of the chat model. Pass
`model := 'gemini-decision-2'` or set `GEMINI_DECISION_MODEL` for the newer
model, which has the same price. Its probabilities differ, so
[tune your thresholds again](https://aistudio.google.com/docs/decisions-api).

```sql
SELECT ai_decision_request_json('My order is damaged.',
    {damaged: 'Does the customer report damage?'}, provider := 'gemini');
```

Replace `ai_decision_request_json` with `ai_decide` to call the model.
[Gemini Decision 1](https://aistudio.google.com/docs/models/gemini-decision-1)
and [2](https://aistudio.google.com/docs/models/gemini-decision-2)
charge for shared input once plus the questions, with zero output tokens.
Local response caching and `pack_rows` work in DuckDB. Google lists no
provider context caching or asynchronous Batch API for these models.

```sh
export GEMINI_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET gemini_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'gemini',
    MODEL 'gemini-3.8-flash'
);

SELECT ai_complete(
    'Write one sentence about DuckDB extensions.',
    secret := 'gemini_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'gemini_ai',
    model := 'gemini-embedding-2'
)[1] AS first_embedding_value;
```

Provider aliases `gcp`, `google`, and `google_gemini` also resolve to Gemini.
The default model is `gemini-3.8-flash`. The extension also omits temperature for Gemini 4. Gemini 3.8, 3.7 and 3.6 Flash and
3.5 Flash-Lite deprecate sampling parameters, so `duckdb_ai` omits
`temperature` for these models even when the generic SQL option is provided.
Built-in cost estimates use Google's introductory 3.8/3.7/3.6 Flash pricing through December 31, 2026 and roll over to the published standard rate
on January 1, 2027.

## Mistral

```sh
export MISTRAL_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET mistral_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'mistral',
    MODEL 'mistral-small-latest'
);

SELECT ai_complete(
    'Give one practical use case for DuckDB and AI functions.',
    secret := 'mistral_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'mistral_ai',
    model := 'mistral-embed'
)[1] AS first_embedding_value;
```

Mistral runs [connectors](https://docs.mistral.ai/resources/cookbooks/mistral-connectors-05-connectors-in-completions)
itself. A call with one returns the text that the model writes, without the result of the tool:

```sql
SELECT ai_complete(
    'Use deepwiki to describe the structure of the sqlite/sqlite repository.',
    secret := 'mistral_ai',
    request_options := '{"tools": [{"type": "connector", "connector_id": "my_deepwiki"}]}'
) AS answer;
```

## Z.ai

```sh
export ZAI_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET zai_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'zai',
    MODEL 'glm-4.7-flash'
);

SELECT ai_complete(
    'Summarize DuckDB in one sentence.',
    secret := 'zai_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'zai_ai',
    model := 'embedding-3'
)[1] AS first_embedding_value;
```

Provider aliases `zai` and `zhipu` resolve to the same provider.

## DeepSeek

```sh
export DEEPSEEK_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET deepseek_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'deepseek',
    MODEL 'deepseek-flash'
);

SELECT ai_complete(
    'Write one sentence about using SQL with language models.',
    secret := 'deepseek_ai'
) AS answer;

SELECT ai_classify(
    'Customer says the invoice is overdue.',
    'billing, support, sales, other',
    secret := 'deepseek_ai'
) AS category;
```

DeepSeek is configured for completion calls. Embeddings are not configured for
this provider. The default model is `deepseek-flash` (DeepSeek-V4.1-Flash).
DeepSeek retired `deepseek-v4-flash` on 2026-09-10 and currently routes it to
`deepseek-flash`. Thinking is on by default; for short row-by-row answers, pass
`request_options := '{"thinking":{"type":"disabled"}}'`. Built-in cost
estimates use the published peak-hour cache-miss rates; DeepSeek charges 50%
less during its documented off-peak windows.

## OpenRouter

```sh
export OPENROUTER_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET openrouter_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'openrouter',
    MODEL 'openai/gpt-5.6-luna'
);

SELECT ai_complete(
    'Explain DuckDB extensions in one sentence.',
    secret := 'openrouter_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'openrouter_ai',
    model := 'openai/text-embedding-3-small'
)[1] AS first_embedding_value;
```

OpenRouter model names include the upstream provider prefix, for example
`openai/gpt-5.6-luna`.

Set `OPENROUTER_HTTP_REFERER` and `OPENROUTER_X_TITLE` to send OpenRouter's
optional attribution headers.

## Groq

```sh
export GROQ_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET groq_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'groq',
    MODEL 'openai/gpt-oss-20b'
);

SELECT ai_complete(
    'Explain vectorized SQL execution in one sentence.',
    secret := 'groq_ai'
) AS answer;
```

Groq is configured for completion calls. Embeddings are not configured for this
provider.

## Together AI

```sh
export TOGETHER_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET together_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'together',
    MODEL 'Qwen/Qwen3.5-9B'
);

SELECT ai_complete(
    'Write one sentence about local-first analytics.',
    secret := 'together_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'together_ai',
    model := 'my-org/my-embedding-endpoint'
)[1] AS first_embedding_value;
```

`Qwen/Qwen3.5-9B` thinks before it answers. `ai_complete()` can switch this off
with `request_options := '{"reasoning":{"enabled":false}}'`.

Together removed its last serverless embedding model in September 2026, so
`ai_embed()` has no default model here. Pass `model := ...` with the name of your
dedicated endpoint, or use another embedding provider.

## Fireworks AI

```sh
export FIREWORKS_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET fireworks_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'fireworks',
    MODEL 'accounts/fireworks/models/glm-5p3-flash'
);

SELECT ai_complete(
    'Give one reason to enrich data inside SQL.',
    secret := 'fireworks_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'fireworks_ai',
    model := 'nomic-ai/nomic-embed-text-v1.5'
)[1] AS first_embedding_value;
```

Fireworks model IDs are passed through unchanged. This supports serverless base
models such as `accounts/fireworks/models/glm-5p3-flash`, fast routers such as
`accounts/fireworks/routers/kimi-k2p6-turbo`, account deployments, and embedding
models such as `fireworks/qwen3-embedding-8b`. Use a model ID available to the
configured Fireworks account.

## DeepInfra

```sh
export DEEPINFRA_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET deepinfra_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'deepinfra',
    MODEL 'meta-llama/Meta-Llama-3.1-8B-Instruct-Turbo'
);

SELECT ai_complete(
    'Summarize why open-weight hosted inference is useful.',
    secret := 'deepinfra_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'deepinfra_ai',
    model := 'BAAI/bge-large-en-v1.5'
)[1] AS first_embedding_value;
```

## Cerebras

```sh
export CEREBRAS_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET cerebras_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'cerebras',
    MODEL 'gpt-oss-120b'
);

SELECT ai_complete(
    'Explain fast inference for analytical workflows in one sentence.',
    secret := 'cerebras_ai'
) AS answer;
```

Cerebras is configured for completion calls. Embeddings are not configured for
this provider.

## Cohere

```sh
export COHERE_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET cohere_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'cohere',
    MODEL 'command-a-plus-05-2026'
);

SELECT ai_complete(
    'Classify this support note as billing, support, sales, or other.',
    secret := 'cohere_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'cohere_ai',
    model := 'embed-v4.0'
)[1] AS first_embedding_value;
```

## Cloudflare Workers AI

Cloudflare Workers AI's OpenAI-compatible endpoint is account scoped. Set
`CLOUDFLARE_ACCOUNT_ID`, or provide a full `BASE_URL`.

```sh
export CLOUDFLARE_API_KEY='...'
export CLOUDFLARE_ACCOUNT_ID='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET cloudflare_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'workers_ai',
    MODEL '@cf/zai-org/glm-4.7-flash'
);

SELECT ai_complete(
    'Explain edge-hosted inference in one sentence.',
    secret := 'cloudflare_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'cloudflare_ai',
    model := '@cf/baai/bge-base-en-v1.5'
)[1] AS first_embedding_value;
```

Aliases `cloudflare`, `workers_ai`, `cloudflare_workers_ai`, and
`cloudflare_ai` resolve to the same provider.

## Alibaba Cloud Model Studio / DashScope

DashScope exposes Qwen models through an OpenAI-compatible endpoint. The default
base URL uses the existing international compatible-mode endpoint; use a secret
`BASE_URL`, `DASHSCOPE_BASE_URL`, or `ALIBABA_MODEL_STUDIO_BASE_URL` for a
workspace-specific endpoint.

```sh
export DASHSCOPE_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET dashscope_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'qwen',
    MODEL 'qwen-plus'
);

SELECT ai_complete(
    'Write one sentence about analytics agents.',
    secret := 'dashscope_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'dashscope_ai',
    model := 'text-embedding-v4'
)[1] AS first_embedding_value;
```

Some Qwen models think by default and reject a response format while they do
(`Json mode response is not supported when enable_thinking is true`). Turn
thinking off for functions such as `ai_score` and `ai_extract_record`:

```sql
SELECT ai_score('The delivery was late.', 'is about shipping',
    secret := 'dashscope_ai', model := 'qwen3.6-plus',
    request_options := '{"enable_thinking": false}');
```

Aliases `dashscope`, `qwen`, `alibaba`, `alibaba_model_studio`, and
`model_studio` resolve to the same provider.

## Nebius Token Factory

```sh
export NEBIUS_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET nebius_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'nebius_token_factory',
    MODEL 'Qwen/Qwen3-30B-A3B-Instruct-2507'
);

SELECT ai_complete(
    'Summarize why managed open-weight inference matters.',
    secret := 'nebius_ai'
) AS answer;
```

Nebius is configured for completion calls. Embeddings are not configured for
this provider.

## SambaNova Cloud

```sh
export SAMBANOVA_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET sambanova_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'sambanova',
    MODEL 'MiniMax-M3.1-Flash'
);

SELECT ai_complete(
    'Explain fast open-weight inference in one sentence.',
    secret := 'sambanova_ai'
) AS answer;
```

Aliases `sambanova`, `sambanova_ai`, `samba_nova`, and `sambacloud` resolve to
the same provider. Embeddings are not configured for this provider.

## SiliconFlow

```sh
export SILICONFLOW_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET siliconflow_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'siliconflow',
    MODEL 'Qwen/Qwen2.5-72B-Instruct'
);

SELECT ai_complete(
    'Write one sentence about open model hosting.',
    secret := 'siliconflow_ai'
) AS answer;
```

Aliases `siliconflow` and `silicon_flow` resolve to the same provider.
Embeddings are not configured for this provider.

## Vercel AI Gateway

```sh
export AI_GATEWAY_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET vercel_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'vercel_ai_gateway',
    MODEL 'openai/gpt-5.6-luna'
);

SELECT ai_complete(
    'Explain model gateway routing in one sentence.',
    secret := 'vercel_ai'
) AS answer;

SELECT ai_embed(
    'DuckDB vector search',
    secret := 'vercel_ai',
    model := 'openai/text-embedding-3-small'
)[1] AS first_embedding_value;
```

Aliases `vercel`, `vercel_ai_gateway`, `vercel_gateway`, and `ai_gateway`
resolve to the same provider.

## Moonshot AI / Kimi

```sh
export MOONSHOT_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET kimi_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'kimi',
    MODEL 'kimi-k3'
);

SELECT ai_complete(
    'Explain code-oriented model inference in one sentence.',
    secret := 'kimi_ai'
) AS answer;
```

Aliases `moonshot`, `kimi`, `moonshot_ai`, and `kimi_api` resolve to the same
provider. Model IDs are passed through unchanged, including `kimi-k3`,
`kimi-k3.1-pro` and `kimi-k3.1-pro-highspeed`. Moonshot
[plans to retire](https://platform.kimi.ai/docs/pricing/chat) the K2 models, such as
`kimi-k2.6`, by the end of December 2026. Embeddings are not configured for this provider.

Kimi K2.5 and later have a fixed temperature, and the API rejects any other
value. The extension leaves out `temperature` for them.

## Baidu Qianfan / ERNIE

```sh
export QIANFAN_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET qianfan_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'ernie',
    MODEL 'ernie-5.1'
);

SELECT ai_complete(
    'Write one sentence about enterprise AI platforms.',
    secret := 'qianfan_ai'
) AS answer;
```

Aliases `qianfan`, `baidu`, `baidu_qianfan`, `ernie`, and `wenxin` resolve to
the same provider. Embeddings are not configured for this provider.

## Tencent TokenHub / Hunyuan

```sh
export TOKENHUB_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET hunyuan_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'tencent_hunyuan',
    MODEL 'hy3'
);

SELECT ai_complete(
    'Summarize governed model APIs in one sentence.',
    secret := 'hunyuan_ai'
) AS answer;
```

Aliases `hunyuan`, `tencent`, and `tencent_hunyuan` resolve to the same
provider. `HUNYUAN_API_KEY` and `TENCENT_HUNYUAN_API_KEY` remain accepted for
existing configurations. Set `TOKENHUB_BASE_URL` for the international or a
custom regional TokenHub endpoint. Embeddings are not configured for this
provider.

## StepFun

```sh
export STEPFUN_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET stepfun_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'step',
    MODEL 'step-3.5-flash'
);

SELECT ai_complete(
    'Write one sentence about fast chat models.',
    secret := 'stepfun_ai'
) AS answer;
```

Aliases `stepfun`, `step`, and `step_fun` resolve to the same provider.
Embeddings are not configured for this provider.

## Xiaomi MiMo

Provide `MIMO_API_KEY` to the DuckDB process. The extension sends this
credential in the `api-key` header. Preview a request locally first.

```sql
SELECT ai_completion_request_json('Reply OK', provider := 'mimo',
                                  model := 'mimo-v2.6-flash');
```

This next query sends a prompt to the [MiMo chat endpoint](https://mimo.mi.com/docs/en-US/api/chat/openai-api)
and may incur charges.

```sql
SELECT ai_complete('Explain a columnar database in one sentence.',
                   provider := 'mimo', model := 'mimo-v2.6-flash');
```

See [native APIs](#native-apis-for-reasoning-providers) for Messages and reasoning options.

## MiniMax

```sh
export MINIMAX_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET minimax_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'minimax',
    MODEL 'MiniMax-M3.1-Flash'
);

SELECT ai_complete(
    'Explain model choice for SQL enrichment in one sentence.',
    secret := 'minimax_ai'
) AS answer;
```

Aliases `minimax` and `mini_max` resolve to the same provider. Embeddings are
not configured for this provider.

MiniMax M3 and later have a fixed temperature, so the extension leaves out
`temperature` for them.

## Poe

```sh
export POE_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET poe_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'poe',
    MODEL 'GPT-5.4'
);

SELECT ai_complete(
    'Summarize model routing in one sentence.',
    secret := 'poe_ai'
) AS answer;
```

Aliases `poe` and `poe_api` resolve to the same provider. Embeddings are not
configured for this provider. Poe's Chat Completions compatibility layer ignores
`response_format`, so `duckdb_ai` rejects non-text `response_format` values and
`response_schema` for this provider instead of promising unenforced structured
output.

## Volcengine Ark / Doubao

```sh
export VOLCENGINE_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET doubao_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'doubao',
    MODEL 'doubao-seed-2-1-pro-260628'
);

SELECT ai_complete(
    'Explain hosted model APIs in one sentence.',
    secret := 'doubao_ai'
) AS answer;
```

Aliases `volcengine`, `volcano_engine`, `volcengine_ark`, `doubao`, and `ark`
resolve to the same provider. Embeddings are not configured for this provider.

## Hugging Face

```sh
export HF_TOKEN='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET huggingface_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'huggingface',
    MODEL 'openai/gpt-oss-120b'
);

SELECT ai_complete(
    'Write one sentence about open-source model routing.',
    secret := 'huggingface_ai'
) AS answer;
```

Aliases `hf`, `hugging_face`, `huggingface_hub`, and `hf_inference` resolve to
`huggingface`. Embeddings are not configured by default; use
`openai_compatible` with an embedding-capable router endpoint if needed.

## xAI / SpaceXAI

```sh
export XAI_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET xai_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'xai',
    MODEL 'grok-4.6'
);

SELECT ai_complete(
    'Summarize this SQL migration risk in one sentence.',
    secret := 'xai_ai'
) AS answer;
```

Aliases `xai`, `x.ai`, `x-ai`, and `grok` resolve to the same provider.
Embeddings are not configured for this provider.

## Perplexity

```sh
export PERPLEXITY_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET perplexity_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'perplexity',
    MODEL 'sonar'
);

SELECT ai_complete(
    'Give one current consideration for managed model APIs.',
    secret := 'perplexity_ai'
) AS answer;
```

Perplexity is configured for completion calls. Embeddings are not configured for
this provider.

Perplexity ended support for this API on September 27, 2026. `sonar` requests keep
working, because Perplexity passes them to its Agent API.

## NVIDIA NIM

```sh
export NVIDIA_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET nvidia_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'nvidia_nim',
    MODEL 'nvidia/nemotron-3-super-120b-a12b'
);

SELECT ai_complete(
    'Explain GPU-hosted inference in one sentence.',
    secret := 'nvidia_ai'
) AS answer;
```

Aliases `nvidia`, `nvidia_nim`, and `nim` resolve to the same provider.
Embeddings are not configured for this provider.

## Amazon Bedrock

Bedrock's OpenAI-compatible endpoint is regional. Set either a full base URL or
a region; the extension derives `https://bedrock-mantle.<region>.api.aws/v1`
from the region. AWS serves GPT-5 and later, Grok and Gemma 4 under `/openai/v1`
of the same host, so the extension uses that path for these models.

```sh
export AWS_BEARER_TOKEN_BEDROCK='...'
export AWS_REGION='us-east-1'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET bedrock_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'bedrock',
    MODEL 'openai.gpt-oss-120b'
);

SELECT ai_complete(
    'Summarize why governed enterprise inference matters.',
    secret := 'bedrock_ai'
) AS answer;
```

AWS recommends its `bedrock-runtime` endpoint for new applications. Set it as the
base URL, and use the model ID that the
[model card](https://docs.aws.amazon.com/bedrock/latest/userguide/model-cards.html)
lists for this endpoint. It can differ from the ID for `bedrock-mantle`:

```sh
export BEDROCK_BASE_URL='https://bedrock-runtime.us-east-1.amazonaws.com'
export BEDROCK_MODEL='us.openai.gpt-5.6-luna'
```

Aliases `bedrock`, `aws_bedrock`, `amazon_bedrock`, and `bedrock_mantle`
resolve to the same provider. Embeddings are not configured by default.

## Google Vertex AI

Vertex AI's OpenAI-compatible endpoint is project and location scoped. Set a
full base URL, or set `GOOGLE_CLOUD_PROJECT` and optionally
`GOOGLE_CLOUD_LOCATION`. The default location is `global`. A region such as
`europe-west4` and the multi-regions `us` and `eu` have
[hosts of their own](https://docs.cloud.google.com/vertex-ai/generative-ai/docs/learn/locations),
which the extension uses. For a model that you deployed yourself, set
`VERTEX_BASE_URL` to its endpoint, such as
`https://us-central1-aiplatform.googleapis.com/v1/projects/my-project/locations/us-central1/endpoints/1234567890`.

```sh
export GOOGLE_CLOUD_PROJECT='my-project'
export GOOGLE_CLOUD_LOCATION='global'
export VERTEX_AI_ACCESS_TOKEN="$(gcloud auth print-access-token)"
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET vertex_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'vertex',
    MODEL 'google/gemini-3.8-flash'
);

SELECT ai_complete(
    'Explain BigQuery and DuckDB together in one sentence.',
    secret := 'vertex_ai'
) AS answer;
```

Aliases `vertex`, `google_vertex`, `vertex_ai`, and `gcp_vertex` resolve to the
same provider. Embeddings are not configured for this provider. The default
model is `google/gemini-3.8-flash`, because Vertex retires Gemini 2.5 Flash in
October 2026. As on the Gemini API, the extension omits `temperature` for
Gemini 3.8, 3.7 and 3.6 Flash and 3.5 Flash-Lite.

## Databricks

Databricks Model Serving exposes chat endpoints through an OpenAI-compatible
API. Use a Databricks personal access token or service-principal token, and set
the model to the serving endpoint name.

```sh
export DATABRICKS_TOKEN='...'
export DATABRICKS_HOST='https://<workspace>.cloud.databricks.com'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET databricks_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'databricks',
    MODEL 'databricks-gpt-oss-120b'
);

SELECT ai_complete(
    'Explain Delta Lake in one sentence.',
    secret := 'databricks_ai'
) AS answer;
```

If `BASE_URL` is omitted, set `DATABRICKS_HOST`; the extension derives
`https://<workspace>/serving-endpoints`. You can also set a secret `BASE_URL`,
`DATABRICKS_BASE_URL`, or per-call `base_url := ...` to use a full
`/serving-endpoints`, `/ai-gateway/mlflow/v1`, or `/chat/completions` endpoint.
Aliases `mosaic`, `mosaic_ai`, and `databricks_ai` resolve to `databricks`.

Databricks reasoning models can return `message.content` as typed reasoning and
text blocks. `duckdb_ai` returns the text blocks and ignores reasoning summaries.
Databricks Claude Sonnet 5 and Claude Opus 5 model services reject sampling
temperature, so the extension omits `temperature` for those model IDs even when
the generic SQL option is set. Older Claude and other Databricks models retain
explicit temperature support.

## Snowflake Cortex REST

Snowflake Cortex REST exposes a Chat Completions API compatible with the OpenAI
request shape. Use a Snowflake Programmatic Access Token, OAuth token, or JWT
with a role that can call Cortex REST.

```sh
export SNOWFLAKE_PAT='...'
export SNOWFLAKE_ACCOUNT_URL='https://<account-identifier>.snowflakecomputing.com'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET snowflake_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'snowflake',
    MODEL 'claude-sonnet-4-5'
);

SELECT ai_complete(
    'Summarize why governed model inference matters.',
    secret := 'snowflake_ai'
) AS answer;
```

If `BASE_URL` is omitted, set `SNOWFLAKE_ACCOUNT_URL`, `SNOWFLAKE_HOST`, or
`SNOWFLAKE_ACCOUNT`; the extension derives
`https://<account>.snowflakecomputing.com/api/v2/cortex/v1`. You can also set a
secret `BASE_URL`, `SNOWFLAKE_BASE_URL`, or per-call `base_url := ...` to use a
full `/api/v2/cortex/v1` or `/chat/completions` endpoint. Snowflake model IDs
include values such as `claude-sonnet-4-5`, `llama4-maverick`, and
`llama3.3-70b`, depending on region and model access.

## OpenAI Privacy Filter

OpenAI Privacy Filter is an open-weight PII detection and masking model. The
extension calls it through a small HTTP service so the model can run either on
the same machine as DuckDB or in your own cloud deployment.

Use local hosting when unredacted PII should not leave the machine running
DuckDB:

```sh
# Host a wrapper around the openai/privacy-filter Python package.
# The wrapper should expose POST /redact.
export OPF_CHECKPOINT="$HOME/.opf/privacy_filter"
./serve-privacy-filter --host 127.0.0.1 --port 8080
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET privacy_filter_local (
    TYPE duckdb_ai,
    AI_PROVIDER 'openai_privacy_filter',
    BASE_URL 'http://localhost:8080'
);

SELECT ai_redact(
    'email alice@example.com token fake-token',
    secret := 'privacy_filter_local'
) AS redacted_text;
```

Use cloud hosting when multiple DuckDB clients should share one managed Privacy
Filter deployment:

```sql
CREATE OR REPLACE SECRET privacy_filter_cloud (
    TYPE duckdb_ai,
    AI_PROVIDER 'openai_privacy_filter',
    BASE_URL 'https://privacy-filter.example.com',
    API_KEY '...'
);

SELECT ai_redact(
    internal_note,
    secret := 'privacy_filter_cloud'
) AS redacted_note
FROM support_tickets;
```

The service contract is intentionally small:

```http
POST /redact
Content-Type: application/json
Authorization: Bearer ...    # optional

{"text":"email alice@example.com","model":"openai/privacy-filter"}
```

The response should include one of `redacted_text`, `masked_text`, `text`, or
`output`:

```json
{"redacted_text":"email [PRIVATE_EMAIL]"}
```

Aliases `privacy_filter`, `pii_filter`, and `opf` resolve to
`openai_privacy_filter`. The default base URL is `http://localhost:8080`; set
`OPENAI_PRIVACY_FILTER_BASE_URL`, `DUCKDB_AI_BASE_URL`, a secret `BASE_URL`, or a
per-call `base_url := ...` to point at a different local or cloud service. For
cloud auth, use a secret `API_KEY`, `OPENAI_PRIVACY_FILTER_API_KEY`, or
`DUCKDB_AI_API_KEY`.

## OpenAI-compatible / Local gateway

Use this path for vLLM, LM Studio, LiteLLM, Ollama's `/v1` endpoint, or any
gateway that exposes an OpenAI-compatible chat API.

For local Ollama's OpenAI-compatible endpoint:

```sh
ollama serve
ollama pull qwen3.8:27b
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET local_openai_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'local',
    BASE_URL 'http://localhost:11434/v1',
    MODEL 'qwen3.8:27b'
);

SELECT ai_complete(
    'Write one sentence about local AI models in DuckDB.',
    secret := 'local_openai_ai'
) AS answer;
```

At this endpoint, Ollama drops part of a prompt that is longer than its context
and answers the rest without an error. With `provider := 'ollama'`, such a
prompt fails with an error.

For a hosted OpenAI-compatible gateway, add an API key:

```sh
export OPENAI_COMPATIBLE_API_KEY='...'
./build/release/duckdb
```

```sql
LOAD ai;

CREATE OR REPLACE SECRET gateway_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'openai_compatible',
    BASE_URL 'https://gateway.example/v1',
    MODEL 'provider/model-name'
);

SELECT ai_complete(
    'Write one sentence about DuckDB.',
    secret := 'gateway_ai'
) AS answer;
```

LM Studio accepts a format with a schema only. Pass
`response_schema := '{"type": "object"}'` instead of
`response_format := 'json_object'`, and also to `ai_complete_json`.

Aliases `local`, `openai_compatible`, `openai-compatible`, `local_openai`,
`local-models`, and `local_models` all use the OpenAI-compatible protocol.

## llama.cpp

Use the `llamacpp` provider (aliases `llama.cpp`, `llama-cpp`, `llama_cpp`,
`llama-server`, `llama_server`) for a local
[llama.cpp](https://github.com/ggml-org/llama.cpp) `llama-server`. It uses the
OpenAI-compatible protocol and defaults to `http://localhost:8080/v1`, so no
base URL setup is needed for a default server:

```sh
llama-server -m model.gguf
./build/release/duckdb
```

```sql
LOAD ai;
SET duckdb_ai_provider = 'llama.cpp';

SELECT ai_complete('Write one sentence about DuckDB.') AS answer;
```

The request `model` defaults to `default`; `llama-server` ignores it and
answers with its loaded model, so no model configuration is needed either.
Set `LLAMACPP_BASE_URL` for a non-default host or port, and `LLAMACPP_API_KEY`
when the server runs with `--api-key`.

For `ai_embed`, start a server with an embedding model and `--embeddings`:

```sh
llama-server -m embedding-model.gguf --embeddings -ub 2048 --port 8081
```

```sql
SELECT ai_embed('DuckDB', provider := 'llama.cpp', base_url := 'http://localhost:8081/v1');
```

A text must fit into one physical batch, 512 tokens unless you raise it with `-ub`.
A chat model has no pooling of its own, so it also needs `--pooling mean`.

For `ai_decide`, start a server with a [decision model](#decision-models) and use
the `systemone` provider:

```sql
SELECT ai_decide('My order is late', {complaint: 'Is this a complaint?'},
    provider := 'systemone', base_url := 'http://localhost:8080/v1', model := 'default');
```

`llama-server` enforces `response_schema := ...`: it turns the JSON Schema into a
grammar for the reply.

For throughput, start `llama-server` with parallel slots (for example
`--parallel 4`) and match `max_concurrent_requests` so DuckDB keeps every slot
busy; llama.cpp reuses cached prompt prefixes automatically, so shared system
prompts stay cheap across rows.
