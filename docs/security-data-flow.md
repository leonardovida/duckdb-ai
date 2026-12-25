---
sidebar_position: 6
title: "Security and data flow"
sidebar_label: "Security and data flow"
description: "What data DuckDB AI sends to model providers, how credentials are resolved, egress controls, logging defaults and how to keep inference fully local."
keywords: ["DuckDB AI security", "LLM data privacy", "local LLM", "egress control", "PII redaction"]
---

# Security and data flow

The `ai` extension is a network-calling DuckDB extension. Treat every provider call as
an explicit data egress path from DuckDB to the configured provider or gateway.

## Defaults

- No telemetry is sent by default.
- Usage events stay in the current DuckDB database instance unless
  `duckdb_ai_log_endpoint` or `DUCKDB_AI_LOG_ENDPOINT` is configured.
- Usage logs omit prompt, input, and response text by default.
- API keys are read from environment variables or `TYPE duckdb_ai` secrets.
- An API key is only sent to the origin (scheme, host and port) it is
  configured for: the `BASE_URL` of the secret that holds it, otherwise the
  provider's built-in endpoint or base URL environment variable, plus any host
  listed in `DUCKDB_AI_ALLOWED_HOSTS`.
  A query-level `base_url`, `duckdb_ai_base_url` or external model `location`
  cannot redirect it.
- External model objects contain only safe routing metadata and the name of a
  `TYPE duckdb_ai` credential secret; they never contain credential material.
- `TYPE duckdb_ai` secrets redact `API_KEY` values when listed.
- Provider error messages redact the active API key before surfacing errors.
- Provider redirects are not followed for API calls.
- Provider and log URLs are restricted to HTTP(S), and URLs with embedded
  credentials or raw control characters are rejected.
- HTTP response bodies are bounded to 64 MiB by default; use
  `DUCKDB_AI_MAX_RESPONSE_BYTES` to configure a different bound up to 1 GiB.
- Caller-controlled HTTP header values reject CR, LF, and NUL characters.
- Provider response parsing uses DuckDB's vendored `yyjson` parser.

## Egress controls

Use `duckdb_ai_allowed_hosts` or per-call `allowed_hosts := ...` to restrict
provider and usage-log destinations:

```sql
SET duckdb_ai_allowed_hosts = 'ai-gateway.internal,api.openai.com';
```

Allowlist entries match URL hosts. Entries may be hostnames, `host:port`, full
URLs, `*.example.com`, or `*`. An entry with a port allows only that port, and an
entry without one allows every port.

The allowlist check runs before the HTTP request, including for usage-log
endpoints.

The `DUCKDB_AI_ALLOWED_HOSTS` environment variable is a ceiling set by whoever
starts the process. Every request must match it as well as any session
allowlist, so `duckdb_ai_allowed_hosts` and `allowed_hosts := ...` can narrow it
but not widen it.

The URL validation still runs when no host allowlist is configured. An
allowlist controls which HTTP(S) hosts are reachable; it does not enable other
libcurl protocols.

`SET enable_external_access = false` blocks every provider and usage-log
request, including requests to a local model server, with a `Permission Error`.
Endpoints listed in DuckDB's `allowed_directories` or `allowed_paths` stay
reachable, for example after
`SET allowed_directories = ['https://api.openai.com/']` before external access
is disabled.
Functions that only build or inspect requests, such as
`ai_completion_request_json`, keep working. Under `on_error := 'null'` a
blocked row returns `NULL` and `ai_usage()` records the reason. DuckDB also
stops reading the persistent secret directory once external access is off.
On a fresh database, set `allow_persistent_secrets = false` **before**
disabling external access. Even an offline plan with a provider name can
trigger DuckDB's first lookup of a matching secret. Temporary secrets are
available with persistent storage disabled.

For a shared server, such as one serving remote clients over Quack, see
[Run on a Quack server](quack-server.md). To run SQL that you do not control with
a fixed budget, [lock the tenant](functions.md#pragma-ai_lock_tenant) of its
connection.

## Data sent by function family

| Function family | Data sent |
| --- | --- |
| `ai_complete`, `ai_try_complete`, `ai_complete_json`, `ai_rerank`, task wrappers, aggregates, and SQL assistant functions | Prompt text, configured system prompt, model name, response-format hints, and provider options needed by the selected provider API. |
| `ai_chat`, `ai_chat_stream`, `ai_chat_start` | Every message in the list, with its role, and the system prompt. Other fields of the message are not sent. |
| Any of these with `fallback` | The same data goes to each model in the list until one answers. |
| `ai_complete_record`, `ai_extract_record`, `ai_complete_json` | Prompt or row text plus the supplied JSON Schema. |
| `ai_decide`, `ai_jev`, and `ai_classify`/`ai_filter` with `typesafe` | Row text in `input`, `state` or the question record, plus labels, descriptions and instructions. TypeSafe batches up to 32 rows per request. Other providers receive one row by default. With `pack_rows := true`, every question shares the input records. Never pack across tenants or security boundaries. |
| `ai_batch_submit`, `ai_batch_resume` | Submission uploads text and custom IDs, then creates a remote job. Resume sends saved job and file IDs to the configured OpenAI origin. The local job table retains plaintext inputs and results. The provider also retains files according to its own policy. |
| `ai_eval`, `ai_auto`, `ai_complete` and `ai_decide` with an eval | The rendered prompt or question and input go to the configured candidates. Expected answers stay in DuckDB. Automatic refresh may evaluate changed cases before a production call. A dry run sends nothing. |
| `ai_trace_read`, `ai_trace_ingest`, `ai_trace_summary`, `ai_trace_questions`, `ai_trace_cases` | No provider calls. File readers, views and attached catalogs can access external storage. Redact even metadata upstream. Tenant filters require separate storage and access controls for isolation. |
| `ai_trace_drafts` | Sends sampled inputs and instructions to the specified provider. Review queues retain plaintext inputs, drafts, errors and human corrections. Model output never counts as a reviewed reference by itself. |
| `ai_eval_judge` | Sends the input, answer, reference and rubric to the judge you specify. |
| `ai_eval_score`, `ai_eval_report`, `ai_eval_history`, `ai_eval_details`, `ai_eval_slices` | No model calls for stored rows. A view can still invoke its own external functions. |
| `ai_provider_call` | The full request body you supply. |
| `ai_embed`, `ai_similarity`, and optimized classification | Input text to embed and model name. Inputs with the same options are packed by count, estimated tokens, and bytes. `ai_similarity` uses a bounded query-local cache to send each distinct value once across vector chunks. |
| `ai_redact` with `openai_privacy_filter` | Raw input text and model name to `POST /redact`. |
| `ai_generate_chunks`, `ai_prep_search(..., enrich := false)`, `ai_completion_request_json`, `ai_embedding_request_json`, `ai_decision_request_json`, `ai_decision_plan`, `ai_cache_stats`, `ai_estimate_cost`, `ai_evaluate_binary`, `ai_schema_prompt`, `ai_is_read_only_sql`, `ai_validate_read_only_sql`, `ai_count_tokens`, `ai_recommended_batch_size`, `ai_tenants`, metadata functions, and catalog table functions | No provider network call. |
| `ai_sql`, `ai_query_data`, `ai_explain_sql`, `ai_fix_sql` with `sample_rows := N` | Up to N real rows per included table are added to the schema context. Omit `sample_rows` for sensitive tables, or build a table without the sensitive columns, for example `CREATE TABLE tickets_for_sql AS SELECT * EXCLUDE (internal_note) FROM support_tickets;`. Views are described only when `include_tables` names them, and are never sampled, so a view without the sensitive columns also works. |
| `ai_query_data` | The natural-language question and generated schema context are sent during bind; generated SQL is validated as one read-only DuckDB `SELECT` before execution. SQL assistant schema context is sent in the provider system message when the provider protocol supports it. Successful generated SQL is cached in memory for repeated binds with the same question, schema context, and output-affecting options. |
| `ai_parse_document` | Binary document content encoded as base64, MIME type, parser profile, and optional page selection are sent to `DUCKDB_AI_CONTROL_PLANE_URL`. |
| Endpoint provisioning functions | Safe external-model metadata, operation IDs, and explicit spend ceilings are sent to `DUCKDB_AI_CONTROL_PLANE_URL`. Cloud credentials are not read or sent by the extension. |

## Evaluation data

Use trusted databases and limit write access to the case and policy tables.
Anyone able to edit them can change the inputs, providers and routing
criteria for future runs. The runner stores prompts, references, predictions,
errors, costs and hashes in plaintext. Hashes are identifiers, not access
controls. Evaluation requests disable optional text logging. Explicit
judge calls follow normal logging settings. Clearing the response cache or
usage history leaves evaluation data intact.

## Optional control plane

Endpoint provisioning and remote document parsing are disabled until
`DUCKDB_AI_CONTROL_PLANE_URL` is configured. The optional
`DUCKDB_AI_CONTROL_PLANE_TOKEN` is sent as a bearer token and should be scoped to
the companion service, not to a cloud provider. Applied provisioning requires
an explicit `dry_run := false` and positive hourly spend ceiling. Registration,
query binding, and first inference never provision resources.

## Logging

Outbound usage logs are disabled unless a log endpoint is configured. Default
payloads contain function name, query id, provider, protocol, model, character
counts, token counts, elapsed time, HTTP status, whether the answer came from the
cache, optional tags, and optional estimated cost. The `otlp_json` format also has
the time of the call. Text fields are included only when
`duckdb_ai_log_include_text` or `DUCKDB_AI_LOG_INCLUDE_TEXT=1` is enabled.

When strict logging is disabled, outbound usage logs are queued in memory and
sent asynchronously on a best-effort basis. A database that closes waits up to 5
seconds for the queue. Enabling `duckdb_ai_log_strict` or
`DUCKDB_AI_LOG_STRICT=1` posts logs synchronously and fails the SQL query if the
collector request fails.

## Proxy and TLS

Provider HTTP calls use libcurl, which reads `HTTPS_PROXY`, `http_proxy`,
`NO_PROXY`, `SSL_CERT_FILE` and `CURL_CA_BUNDLE`. See
[corporate proxy and TLS](best-practices.md#corporate-proxy-and-tls).

## Vulnerabilities

Report suspected vulnerabilities using the process in the repository
`SECURITY.md`. Do not include API keys, provider credentials, private data, or
full model prompts in public issues.
