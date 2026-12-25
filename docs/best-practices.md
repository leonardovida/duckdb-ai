---
sidebar_position: 4
title: "Best practices"
sidebar_label: "Best practices"
description: "Production best practices for LLM calls in DuckDB SQL: provider choice, secrets, model defaults, structured output, SQL safety, redaction, rate limits, caching, logging and cost."
keywords: ["DuckDB LLM production", "AI batch enrichment", "LLM rate limits", "LLM cost control"]
---

# Best practices

Use this page as the operating guide for running duckdb-ai in notebooks,
batch jobs, local workflows, and managed environments.

## Choose the right provider path

Use the most constrained provider that fits the job:

| Workload | Recommended path | Why |
| --- | --- | --- |
| Local development without hosted credentials | `ollama` | Keeps prompts local and avoids provider costs. |
| Production chat, extraction, classification, and SQL assistant calls | A managed LLM provider such as `openai`, `azure`, `databricks`, `snowflake`, `anthropic`, `gemini`, `mistral`, `deepseek`, `zai`, or `openrouter` | Hosted models with provider-side quotas and access controls. |
| OpenAI-compatible gateways, vLLM, LM Studio, LiteLLM, or local Ollama `/v1` | `openai_compatible` or `local` | Uses the common chat-completions request shape. |
| Local llama.cpp `llama-server` | `llamacpp` or `llama.cpp` | Talks to `http://localhost:8080/v1` out of the box; the server answers with its loaded model. |
| PII redaction where raw text should stay local | `openai_privacy_filter` with local hosting | Sends raw text to a dedicated redaction service instead of a general chat model. |
| Fixed-choice questions at high volume (routing, triage, moderation) | A decision model through `ai_decide`: `openai`, `gemini`, `typesafe`, `cloudflare`, `perplexity`, `ollama` 0.35 or later, or `systemone` | Returns labels with confidences and probabilities instead of text, and answers several questions in one request. |
| PII redaction shared across teams | `openai_privacy_filter` with a private cloud service | Centralizes deployment, auth, scaling, and audit controls while preserving the dedicated redaction contract. |

`ai_redact` behaves differently for `openai_privacy_filter`: it sends the raw
input text to `POST /redact`. With other completion providers, it uses the
general task prompt for masking.

## Configure credentials safely

Prefer environment variables or DuckDB secrets. Avoid embedding API keys in SQL
files, notebooks, CI logs, or shell history.

```sql
CREATE OR REPLACE SECRET openai_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'openai',
    MODEL 'gpt-5.6-luna'
);

SELECT ai_complete('hello', secret := 'openai_ai');
```

When a secret includes `API_KEY`, `ai_secrets()` reports only whether a key is
present. It does not print the key value.

Use provider-specific environment variables for local development:

| Provider | Credential env var | Base URL env var |
| --- | --- | --- |
| `openai` | `OPENAI_API_KEY` | `OPENAI_BASE_URL` |
| `azure` | `AZURE_OPENAI_API_KEY` | `AZURE_OPENAI_BASE_URL` or `AZURE_OPENAI_ENDPOINT` |
| `anthropic` / `claude` | `ANTHROPIC_API_KEY` or `CLAUDE_API_KEY` | `ANTHROPIC_BASE_URL` or `CLAUDE_BASE_URL` |
| `bedrock` | `AWS_BEDROCK_API_KEY`, `AWS_BEARER_TOKEN_BEDROCK`, or `BEDROCK_API_KEY` | `AWS_BEDROCK_BASE_URL`, `BEDROCK_BASE_URL`, `AWS_BEDROCK_REGION`, `AWS_REGION`, or `AWS_DEFAULT_REGION` |
| `cerebras` | `CEREBRAS_API_KEY` | `CEREBRAS_BASE_URL` |
| `cloudflare` / `workers_ai` | `CLOUDFLARE_API_KEY`, `CLOUDFLARE_API_TOKEN`, or `CLOUDFLARE_AUTH_TOKEN` | `CLOUDFLARE_ACCOUNT_ID`, `CLOUDFLARE_WORKERS_AI_BASE_URL`, `CLOUDFLARE_AI_BASE_URL`, or `CLOUDFLARE_BASE_URL` |
| `cohere` | `COHERE_API_KEY` | `COHERE_BASE_URL` |
| `dashscope` / `qwen` | `DASHSCOPE_API_KEY`, `ALIBABA_API_KEY`, or `QWEN_API_KEY` | `DASHSCOPE_BASE_URL`, `ALIBABA_MODEL_STUDIO_BASE_URL`, or `QWEN_BASE_URL` |
| `databricks` | `DATABRICKS_TOKEN` | `DATABRICKS_HOST` or `DATABRICKS_BASE_URL` |
| `deepinfra` | `DEEPINFRA_API_KEY` | `DEEPINFRA_BASE_URL` |
| `deepseek` | `DEEPSEEK_API_KEY` | `DEEPSEEK_BASE_URL` |
| `fireworks` | `FIREWORKS_API_KEY` | `FIREWORKS_BASE_URL` |
| `gemini` | `GEMINI_API_KEY` | `GEMINI_BASE_URL` |
| `groq` | `GROQ_API_KEY` | `GROQ_BASE_URL` |
| `huggingface` / `hf` | `HF_TOKEN`, `HUGGINGFACE_API_KEY`, or `HUGGING_FACE_HUB_TOKEN` | `HUGGINGFACE_BASE_URL` |
| `hunyuan` / `tencent_hunyuan` | `HUNYUAN_API_KEY` or `TENCENT_HUNYUAN_API_KEY` | `HUNYUAN_BASE_URL` or `TENCENT_HUNYUAN_BASE_URL` |
| `minimax` | `MINIMAX_API_KEY` or `MINI_MAX_API_KEY` | `MINIMAX_BASE_URL` |
| `mistral` | `MISTRAL_API_KEY` | `MISTRAL_BASE_URL` |
| `moonshot` / `kimi` | `MOONSHOT_API_KEY` or `KIMI_API_KEY` | `MOONSHOT_BASE_URL` or `KIMI_BASE_URL` |
| `nebius` / `nebius_token_factory` | `NEBIUS_API_KEY` or `TOKEN_FACTORY_API_KEY` | `NEBIUS_BASE_URL` or `TOKEN_FACTORY_BASE_URL` |
| `nvidia` / `nvidia_nim` | `NVIDIA_API_KEY` | `NVIDIA_BASE_URL` |
| `openrouter` | `OPENROUTER_API_KEY` | `OPENROUTER_BASE_URL` |
| `perplexity` | `PERPLEXITY_API_KEY` | `PERPLEXITY_BASE_URL` |
| `poe` | `POE_API_KEY` | `POE_BASE_URL` |
| `qianfan` / `ernie` | `QIANFAN_API_KEY`, `BAIDU_QIANFAN_API_KEY`, or `BAIDU_API_KEY` | `QIANFAN_BASE_URL` or `BAIDU_QIANFAN_BASE_URL` |
| `sambanova` | `SAMBANOVA_API_KEY` | `SAMBANOVA_BASE_URL` or `SAMBANOVA_URL` |
| `siliconflow` | `SILICONFLOW_API_KEY` | `SILICONFLOW_BASE_URL` |
| `snowflake` | `SNOWFLAKE_PAT` or `SNOWFLAKE_TOKEN` | `SNOWFLAKE_ACCOUNT_URL`, `SNOWFLAKE_HOST`, `SNOWFLAKE_ACCOUNT`, or `SNOWFLAKE_BASE_URL` |
| `stepfun` / `step` | `STEPFUN_API_KEY` or `STEP_API_KEY` | `STEPFUN_BASE_URL` or `STEP_BASE_URL` |
| `together` | `TOGETHER_API_KEY` | `TOGETHER_BASE_URL` |
| `vercel` / `vercel_ai_gateway` | `AI_GATEWAY_API_KEY`, `VERCEL_AI_GATEWAY_API_KEY`, or `VERCEL_OIDC_TOKEN` | `AI_GATEWAY_BASE_URL`, `VERCEL_AI_GATEWAY_BASE_URL`, or `VERCEL_BASE_URL` |
| `vertex` / `google_vertex` | `VERTEX_AI_ACCESS_TOKEN`, `GOOGLE_CLOUD_ACCESS_TOKEN`, `GOOGLE_OAUTH_ACCESS_TOKEN`, or `VERTEX_API_KEY` | `VERTEX_AI_BASE_URL`, `GOOGLE_VERTEX_BASE_URL`, `GOOGLE_CLOUD_PROJECT`, or `VERTEX_BASE_URL` |
| `volcengine` / `doubao` | `VOLCENGINE_API_KEY`, `ARK_API_KEY`, or `DOUBAO_API_KEY` | `VOLCENGINE_BASE_URL`, `ARK_BASE_URL`, or `DOUBAO_BASE_URL` |
| `xai` / `grok` | `XAI_API_KEY` | `XAI_BASE_URL` |
| `zai` | `ZAI_API_KEY` | `ZAI_BASE_URL` |
| `openai_privacy_filter` | `OPENAI_PRIVACY_FILTER_API_KEY` | `OPENAI_PRIVACY_FILTER_BASE_URL` |
| `openai_compatible` / `local` | `OPENAI_COMPATIBLE_API_KEY` | `OPENAI_COMPATIBLE_BASE_URL` |
| `llamacpp` / `llama.cpp` | `LLAMACPP_API_KEY` | `LLAMACPP_BASE_URL` |

`DUCKDB_AI_API_KEY`, `DUCKDB_AI_BASE_URL`, and `DUCKDB_AI_MODEL` are generic
fallbacks. A provider's own variable always wins over them. Use them only when
one process talks to one provider; provider-specific variables are clearer in
mixed-provider environments.

For embeddings, `<PROVIDER>_EMBEDDING_MODEL` (for example
`OPENAI_EMBEDDING_MODEL`) or `DUCKDB_AI_EMBEDDING_MODEL` sets the model without
changing the chat model in `<PROVIDER>_MODEL`.

Run `SELECT * FROM ai_config();` to see which provider, model, URL and key
source each kind of call would use. It makes no request and never shows a key.

## Set defaults deliberately

Use global defaults for short interactive sessions:

```sql
SET duckdb_ai_provider = 'openai';
SET duckdb_ai_model = 'gpt-5.6-luna';
SET duckdb_ai_timeout_seconds = 120;
```

Use family-specific model settings when different function groups need different
models:

```sql
SET duckdb_ai_completion_model = 'gpt-5.6-luna';
SET duckdb_ai_task_model = 'gpt-5.6-luna';
SET duckdb_ai_sql_assistant_model = 'gpt-5.6';
SET duckdb_ai_aggregate_model = 'gpt-5.6-luna';
SET duckdb_ai_embedding_model = 'text-embedding-3-small';
```

A per-call `model := ...` or `profile := ...` overrides these settings, and
the settings override the `MODEL` stored in a secret. The full order is in
[provider settings and secrets](functions.md#provider-settings-and-secrets).

For repeatable jobs, prefer secrets and explicit per-job settings over relying
on ambient environment variables.

## Restrict provider egress

Use an allowlist when the extension should only call approved providers or an
internal AI gateway:

```sql
SET duckdb_ai_allowed_hosts = 'ai-gateway.internal,api.openai.com';

SELECT ai_complete(
    'Summarize this.',
    provider := 'openai',
    allowed_hosts := 'api.openai.com'
);
```

Allowlist entries match the URL host. Entries may be hostnames, `host:port`,
full URLs, `*.example.com`, or `*`. An entry with a port allows only that port,
so `localhost:11434` keeps requests away from other services on the same
machine. The same control applies to outbound usage log endpoints.

## Preview requests before calling providers

Use request-preview functions in tests, reviews, and provider debugging:

```sql
SELECT ai_completion_request_json(
    'Summarize this.',
    provider := 'snowflake',
    model := 'claude-sonnet-4-5'
);

SELECT ai_embedding_request_json(
    'DuckDB vector search',
    provider := 'openai',
    model := 'text-embedding-3-small'
);
```

These functions do not make network calls. They are the safest way to confirm
model selection, message structure, response-format hints, and provider aliases.

## Prefer structured output for data pipelines

For pipelines, avoid parsing prose. For one value per row, use
`ai_extract_record`, which returns a typed `STRUCT` from a JSON Schema:

```sql
SELECT ticket_id, r.urgency, r.product_area
FROM (
    SELECT ticket_id,
           ai_extract_record(subject || chr(10) || body, '{
             "type": "object",
             "properties": {
               "urgency": {"type": "string", "enum": ["low", "medium", "high"]},
               "product_area": {"type": "string"}
             },
             "required": ["urgency", "product_area"],
             "additionalProperties": false
           }', provider := 'openai') AS r
    FROM support_tickets
);
```

`ai_complete_record` is a table function for one self-contained prompt: its
arguments must be constants, so it cannot read a column.

```sql
SELECT *
FROM ai_complete_record(
    'Extract name and urgency from: customer says checkout is down',
    '{
      "type": "object",
      "properties": {
        "name": {"type": "string"},
        "urgency": {"type": "string"}
      },
      "required": ["name", "urgency"],
      "additionalProperties": false
    }',
    provider := 'openai'
);
```

Keep schemas narrow. Add `required`, `additionalProperties: false`, bounded
strings, enum-like labels, and typed arrays when you need stable downstream
columns. OpenAI guarantees the format of a reply only when `required` lists every
property. See [response schemas](provider-guides.md#response-schemas).

## Keep generated SQL bounded

Use `ai_schema_prompt` to inspect exactly what table context the SQL assistant
will see:

```sql
SELECT summary
FROM ai_schema_prompt(
    include_tables := ['main.support_tickets'],
    sample_rows := 3
);
```

Always pass `include_tables` or `exclude_tables`. Avoid sending an entire
database catalog when the question only needs one schema or table.
`sample_rows := N` sends up to N real rows per table to the provider, so omit
it for sensitive tables.

Generated SQL is validated as one read-only DuckDB `SELECT`, but you should
still inspect generated queries before using them in important workflows:

```sql
WITH generated AS (
    SELECT ai_sql(
        'Count open tickets by priority',
        include_tables := ['main.support_tickets']
    ) AS sql
)
SELECT ai_validate_read_only_sql(sql, true) -- true also checks that it binds
FROM generated;
```

## Treat redaction as a privacy control, not a proof

Use `openai_privacy_filter` for dedicated PII masking when raw text should not
be sent to a general chat model. Host it locally so raw text never leaves the
machine:

```sql
CREATE OR REPLACE SECRET privacy_filter_local (
    TYPE duckdb_ai,
    AI_PROVIDER 'openai_privacy_filter',
    BASE_URL 'http://localhost:8080'
);
```

For high-sensitivity domains, evaluate redaction output on representative data,
keep human review paths, and avoid treating model redaction as a compliance
certificate.

## Control cost and throughput

A completion typically sends one request per row. Embedding functions can
pack many inputs into one HTTP request, including when a model column
alternates between models. Batching saves round trips. Token charges still
depend on how much text you send. Check `request_attempts` in
`ai_usage_totals()` for transport attempts, including retries.

To reduce cost and latency, start with these steps.

- Filtering rows before AI calls.
- Deduplicating repeated input text.
- Asking several fixed-choice questions about the same text in one `ai_decide`
  call instead of separate `ai_classify`, `ai_filter` and `ai_score` calls.
- Using `ai_agg` or `ai_summarize_agg` when one grouped call is enough.
- Persisting embeddings instead of recomputing pairwise similarity.
- Setting lower `max_tokens` values for classification and extraction tasks.

For batch workloads, set per-database concurrency and pacing:

```sql
SET duckdb_ai_max_concurrent_requests = 4;
SET duckdb_ai_min_request_interval_ms = 100;
SET duckdb_ai_token_limit_per_minute = 200000;
```

Row-wise provider scalar functions can run provider work concurrently within a
DuckDB vector chunk while still respecting the per-database request and token
pacing controls. See [Runtime behavior](runtime-behavior.md) for the exact
function coverage and worker limits.

Response caching is opt-in and in-memory for the current DuckDB database
instance. Enable it when repeated prompts or embeddings should not repay the
same provider call:

```sql
SET duckdb_ai_cache = true;
SELECT ai_complete('Summarize this repeated prompt.');
SELECT * FROM ai_clear_cache();
```

For decisions, [compare independent and packed rows](cookbooks/batch-planning.md)
with `ai_decision_plan` first. Count unpriced requests alongside estimated cost.
Use [query limits](runtime-behavior.md#limit-requests-per-query) if you need a
hard ceiling on HTTP attempts. Materialize the answers and compare coverage
and errors against independent calls on a labeled sample.

For other workloads, use `ai_count_tokens` and `ai_recommended_batch_size` before large jobs. Keep
provider limits in a small table so the numbers are easy to update when your
account tier changes:

```sql
CREATE OR REPLACE TABLE ai_provider_limits AS
SELECT
    'openai' AS provider,
    'gpt-5.6-luna' AS model,
    200000::BIGINT AS token_limit_per_minute,
    500::BIGINT AS request_limit_per_minute;

WITH prompt_stats AS (
    SELECT avg(ai_count_tokens(subject || ': ' || body)) AS input_tokens_per_row
    FROM support_tickets
)
SELECT ai_recommended_batch_size(
    input_tokens_per_row,
    200,
    token_limit_per_minute,
    request_limit_per_minute
) AS recommended_rows_per_minute
FROM prompt_stats, ai_provider_limits
WHERE provider = 'openai' AND model = 'gpt-5.6-luna';
```

Brief failures are retried twice by default. See
[which failures are retried](runtime-behavior.md#cancellation-and-retries).
Raise `retry_count` for a long unattended job, or lower it when a person is
waiting:

```sql
SELECT ai_complete(
    'Summarize this.',
    retry_count := 5,
    retry_backoff_ms := 1000
);
```

Retry sleeps are interruptible and provider `Retry-After` headers take
precedence over the configured backoff, up to 60 seconds per wait. Provider redirects are not followed.

Use `on_error := 'null'` for exploratory enrichment where a missing output
is acceptable:

```sql
SELECT ai_classify(
    subject,
    'billing, support, sales, other',
    on_error := 'null'
)
FROM support_tickets;
```

For production enrichment, prefer `ai_try_complete` so failed rows keep their
error reason:

```sql
CREATE TEMP TABLE ticket_ai_attempts AS
SELECT
    ticket_id,
    ai_try_complete(
        subject || ': ' || body,
        provider := 'openai',
        model := 'gpt-5.6-luna',
        max_tokens := 200,
        token_limit_per_minute := 200000
    ) AS result
FROM support_tickets;

CREATE OR REPLACE TABLE ticket_summaries AS
SELECT ticket_id, result.response AS summary
FROM ticket_ai_attempts
WHERE result.error IS NULL;

CREATE OR REPLACE TABLE ticket_ai_failed_rows AS
SELECT ticket_id, result.error AS error_reason, current_timestamp AS failed_at
FROM ticket_ai_attempts
WHERE result.error IS NOT NULL;
```

Use the same rejected-row `SELECT` inside `COPY (...) TO 'failed_rows.parquet'`
or an `s3://...` target when failures should live outside the DuckDB database.

## Chain steps without paying twice

Multi-step pipelines multiply calls per row. Merge steps where one call can
answer several questions (`ai_decide`, multi-field `ai_extract_record`), call
each model function once per row in a subquery, send only successful rows
downstream, and save every step to a table so reruns retry only missing rows.
See [chain AI steps](cookbooks/chain-ai-steps.md).

## Export provider-native batch requests for offline jobs

The row functions call the provider while the DuckDB query runs. For overnight
jobs, the [OpenAI Batch API](https://developers.openai.com/api/docs/guides/batch/)
costs half as much and answers within 24 hours.
[`ai_batch_submit`](functions.md#asynchronous-openai-batches) sends a list of
texts as one job and `ai_batch_resume` imports the answers.

If the job needs a system prompt or a response schema, or runs at another
provider, materialize request bodies with the request-preview functions, then
submit and poll them with your job runner or provider SDK:

```sql
COPY (
    SELECT
        'ticket-' || ticket_id AS custom_id,
        'POST' AS method,
        '/v1/chat/completions' AS url,
        ai_completion_request_json(
            subject || chr(10) || body,
            provider := 'openai',
            model := 'gpt-5.6-luna',
            system_prompt := 'Summarize this support ticket in one sentence.'
        )::JSON AS body
    FROM support_tickets
) TO 'openai-batch-requests.jsonl' (FORMAT json);
```

Each line has the `custom_id`, `method`, `url` and `body` object that the
OpenAI Batch API expects.

Store `custom_id` with the provider response and join it back to the source
table after the batch finishes. Keep `response_schema` or downstream DuckDB
validation in the exported request path so the offline job has the same shape
checks as interactive SQL enrichment.

## Use provider-side prompt caching for stable prefixes

Keep static instructions, schemas, and catalog context byte-stable across rows.
`ai_complete_json` and `ai_complete_record` put their JSON instructions and
schema in the system message so the row-specific text stays last. Task wrappers
put their static task instructions in the system message, and SQL assistant
functions put their static rules and schema context there for the same reason.

For providers that expose cache controls, opt in with `prompt_cache := true` or
`DUCKDB_AI_PROMPT_CACHE=1`:

```sql
SELECT ai_complete_json(
    body,
    provider := 'openai',
    prompt_cache := true,
    response_schema := '{"type":"object","properties":{"summary":{"type":"string"}}}'
)
FROM documents;
```

OpenAI receives a stable `prompt_cache_key`. GPT-5.6 and GPT-6 requests also mark
the end of the system message as an explicit cache breakpoint and disable the
implicit breakpoint on the changing user message. Anthropic receives ephemeral cache
control on the system prompt, and xAI receives the matching
`x-grok-conv-id` header for chat-completion calls. OpenAI-compatible prompt
caching generally needs a stable prefix of at least 1,024 tokens before
cached-token discounts appear.

`ai_usage()` shows the tokens read from the provider's cache as
`cached_prompt_tokens` and those written to it as
`cache_creation_prompt_tokens`. Anthropic counts both separately from
`prompt_tokens`, and the other providers count them as part of it.
`total_tokens` always includes them.

This is separate from the extension's exact-response cache. Use `cache := true`
when identical prompts may repeat inside or across chunks in the same database
process. Concurrent identical misses are coalesced into one provider request,
and `cache_ttl_seconds := ...` or `DUCKDB_AI_CACHE_TTL_SECONDS` can expire
entries by age.

## Log usage without leaking text

`ai_usage()` keeps recent events in process:

```sql
SELECT function_name, query_id, provider, model, elapsed_ms, http_status, estimated_cost_usd
FROM ai_usage()
ORDER BY event_id DESC;
```

Outbound usage logs omit prompt, input, and response text by default:

```sql
SET duckdb_ai_log_endpoint = 'https://collector.example/ai-usage';
SET duckdb_ai_log_format = 'generic_json';
SET duckdb_ai_log_tags = 'app=support-triage,env=prod';
SET duckdb_ai_log_sample_rate = 0.25;
```

Only enable text logging when you have a documented retention and access-control
reason:

```sql
SET duckdb_ai_log_include_text = true;
```

By default, outbound usage logs are queued asynchronously and sent on a
best-effort basis. When DuckDB closes, for example at the end of a script, it waits
up to 5 seconds for the logs that are still in the queue. `dropped_log_events` in
`ai_usage_summary()` counts the logs that were lost. Use `duckdb_ai_log_strict = true`
only when losing a usage log must fail the SQL query; strict logs are posted
synchronously.

## Corporate proxy and TLS

Provider HTTP calls use libcurl and read the standard environment variables. Set
them before you start DuckDB:

| Variable | Use |
| --- | --- |
| `HTTPS_PROXY` | Proxy for `https://` endpoints, for example `http://user:password@proxy.internal:3128`. |
| `http_proxy` | Proxy for `http://` endpoints. libcurl ignores the upper-case `HTTP_PROXY`. |
| `NO_PROXY` | Hosts to call directly. Add `localhost,127.0.0.1` when you use `http_proxy` or `ALL_PROXY` and a model server on this machine. |
| `SSL_CERT_FILE` or `CURL_CA_BUNDLE` | PEM file with the certificate authorities to trust, instead of the ones of the system. If both are set, `CURL_CA_BUNDLE` is used. |

A proxy that inspects traffic signs certificates with its own authority. If your
system does not trust that authority, provider calls fail with a certificate
error until the file contains it. The file also applies to a proxy with an
`https://` address.

Without the file, the authorities come from:

- **Windows**: the certificate store. An authority that your company installed
  there works. A certificate that does not say where to check whether it was
  revoked is accepted, as in browsers.
- **Linux**: the certificate bundle of the distribution, such as
  `/etc/ssl/certs/ca-certificates.crt`.
- **macOS**: `/etc/ssl/cert.pem`. It does not contain the authorities of the
  Keychain, so export them to a file:

```sh
{ cat /etc/ssl/cert.pem; security find-certificate -a -p /Library/Keychains/System.keychain; } > ~/company-ca.pem
export SSL_CERT_FILE=~/company-ca.pem
```

Prefer an internal gateway plus `duckdb_ai_allowed_hosts` when company policy
requires all model traffic to pass through managed egress.

## Estimate cost carefully

Cost estimates are optional. Use explicit prices for a job, or opt into the
built-in catalog when it covers your model:

```sql
SET duckdb_ai_use_builtin_model_prices = true;
SELECT * FROM ai_model_prices();
```

Treat `ai_model_prices()` as a convenience catalog, not a billing source of truth.
Provider pricing and regional availability change; verify prices with the
provider before using estimates for chargeback or budgeting.
