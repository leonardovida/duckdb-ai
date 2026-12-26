---
title: Use DuckDB AI from coding agents
sidebar_label: Agent guide
keywords: ["DuckDB AI agent", "LLM SQL for coding agents", "Claude Code DuckDB", "llms.txt", "DuckDB function discovery"]
description: Discover DuckDB AI SQL functions, configure model providers, preview requests without credentials, and verify integrations with local mocks.
---

# Use DuckDB AI from coding agents

Use this guide when an agent writes SQL against the `ai` extension or changes
its source. Start with the installed API: source documentation may describe
features that have not reached the DuckDB community package yet.

## Identify the package and installed API

| Name | Meaning |
| --- | --- |
| `duckdb-ai` | Repository and project name |
| `ai` | Extension name in `INSTALL` and `LOAD` |
| `ai_*` | SQL function prefix |
| `duckdb_ai_*` | DuckDB setting prefix |
| `TYPE duckdb_ai` | DuckDB secret type |

After installation, run these checks in the connection that will run AI SQL:

```sql
LOAD ai;

SELECT extension_name, extension_version, loaded
FROM duckdb_extensions()
WHERE extension_name = 'ai';

SELECT function_name, function_type, parameters, parameter_types, return_type
FROM duckdb_functions()
WHERE starts_with(function_name, 'ai_')
ORDER BY function_name;
```

Use [the function reference](functions.md) for named options and full signatures.
The runtime function catalog may display generic parameter names and separate
overloads. Table functions such as `ai_usage()` and `ai_complete_record()` belong
in `FROM`. `ai_extract_record()` and `ai_decide()` are scalars that return one
`STRUCT` per input row.

### Check version-sensitive workflows

Use [the installation guide](installation.md#check-the-installed-api) when the
function is missing. For 0.11.0 and newer, start model selection with
`ai_eval(..., dry_run := true)`. Running the comparison or using an unpinned
`ai_auto` on changed cases can make provider calls. Use
[`ai_eval_report`](choose-a-function.md#compare-saved-outcomes-locally) to
grade stored outcomes offline. Treat [trace drafting](cookbooks/trace-evaluations.md)
as a separate transfer of sampled text to a model.

## Check the configuration

Run this before the first model call, and again whenever a call fails or
reaches an unexpected provider. It makes no request. It needs 0.12.0 or
later.

```sql
SELECT family, ready, provider, model, api_key, problem FROM ai_config();
```

`problem` says what to fix. To check a specific call, pass its options:
`FROM ai_config(provider := 'openai', secret := 'my_secret')`. `ready = true`
does not prove that the server is running or the key is valid. If a call still
fails, look up the message in [troubleshooting](troubleshooting.md).

Error messages name the option, provider or variable to change. A misspelled
option or provider returns the closest match and the full list, so read the
whole message before retrying.

## Configure the intended provider

Read [the provider matrix](provider-guides.md#provider-matrix), then choose the
provider, an available model, and any required base URL. Use an embedding model
for `ai_embed` and `ai_similarity`; `ai_rerank` uses a completion model.

Keep keys in a process environment or a secret manager. If a named DuckDB secret
is used, pass `secret := 'name'` explicitly to make the intended configuration
clear. Do not put credentials into prompts, `request_options`, source files, or
test output. The hosted example in the [repository README](https://github.com/leonardovida/duckdb-ai#connect-a-hosted-provider) uses
`OPENAI_API_KEY` from the process environment.

Use explicit per-call `provider` and `model` options for isolated examples.
For repeated queries, configure session defaults or a named secret. Session
settings outrank the `MODEL` stored in a secret, so a leftover
`SET duckdb_ai_model` sends that model to whatever provider the secret names.
Check [the resolution order](functions.md#provider-settings-and-secrets)
before combining them, and `RESET` settings you no longer need.

For `ai_decide`, the session settings `duckdb_ai_model` and
`duckdb_ai_base_url` are ignored, and so is the `MODEL` of a chat provider's
secret. Pass `model := ...` or set `<PROVIDER>_DECISION_MODEL` (for example
`OLLAMA_DECISION_MODEL`). Only `openai`, `gemini`, `typesafe`, `cloudflare`, `perplexity`,
`ollama` (0.35 or later) and `systemone` support it.

## Preview before making a model call

This query constructs JSON locally and needs no API key:

```sql
SELECT ai_completion_request_json(
    'Reply OK',
    provider := 'openai',
    model := 'gpt-5.6-luna',
    max_tokens := 64
);
```

Check the model, messages, and token-limit field. `ai_embedding_request_json`
provides the equivalent preview for embeddings. A correct preview proves request
construction, not authentication, model availability, or successful inference.

For an authorized live check, use one short prompt and a bounded `max_tokens`.
Reasoning models may spend the budget before producing visible text; use their
documented reasoning controls rather than repeatedly increasing the cap.
Inspect `ai_usage()` for status and token counts. A missing-key or insufficient-
credit response does not verify a successful completion.

## Handle results and data access deliberately

- Use `ai_model_catalog()` to find model IDs by task and `ai_decision_request_json`
  to check decision questions offline. With `return_result := true`, keep
  `r.value` typed and filter `r.error IS NOT NULL` for retries. See
  [pipeline results](functions.md#pipeline-results).
- Use `ai_try_complete` for `STRUCT(response, error)` results when individual
  failures should not abort a batch. Materialize results before separating
  successful and failed rows to avoid repeating model calls.
- Use `ai_complete_json` with `response_schema` for validated JSON, or the record
  functions for typed output. `ai_extract` alone does not establish a JSON Schema
  contract.
- Limit SQL assistant context with `include_tables` and review any sampled data
  before sending it to a hosted provider. `ai_sql` returns SQL text;
  `ai_query_data` runs generated SQL as a subquery. Read-only validation does not
  replace DuckDB permissions or external-access restrictions.
- Loading the extension does not start inference. Model calls and configured
  logging endpoints can send data outside the process. A locally hosted model
  is private only within the deployment and logging configuration you chose.

See [security and data flow](security-data-flow.md) for the data sent by each
function family, and [runtime behavior](runtime-behavior.md) for retries,
rate limits, caching, and cancellation.

## Avoid repeated or unbounded model calls

Decide first whether the SQL is for a pipeline, an application or a dashboard.
[Choose your setup](choose-your-setup.md) has tested SQL for each. Never put a
model call in a view that a dashboard refreshes.

For more than a handful of rows, prefer
[`ai_enrich`](functions.md#ai_enrichsource-) (from 0.13.0) over a query with a
row function. Follow these steps:

1. Run it with `dry_run := true` and report `calls` and `text_cost_usd_estimate`
   to the user. The estimate covers only the text of the rows.
2. Run the same statement without `dry_run`.
3. Read `status`. `done` means that no work is left. For `partial`, read
   `first_error`, `failed` and `remaining`, fix the cause and run it again.
4. Do not add `refresh := true` or raise `max_calls` to get past an error
   without asking. Both can send every row again.

- For an application, set `deadline_ms`, `tenant` and `fallback` instead of
  writing retry loops, and use `ai_chat` for a conversation (from 0.13.0). Start
  from [the chatbot guide](cookbooks/customer-chat.md). Never join chat turns into
  one prompt string.
- Model functions run once per input row. Bound the input in a subquery, for
  example `FROM (SELECT * FROM t ORDER BY id LIMIT 100)`, and paginate, join and
  group there too. In 0.13.1 and earlier an outer `ORDER BY ... LIMIT` or
  `OFFSET` calls the model for every row of the table, and so does `ai_filter`
  next to `NOT IN (SELECT ...)` in a `WHERE`. Later versions call it
  [only for the rows that are left](runtime-behavior.md#rows-that-cost-a-call).
- Model functions are `VOLATILE`: re-running a query, or referencing the same
  call in several places, calls the provider again. Save results with
  `CREATE TABLE ... AS SELECT ...` and read fields from that table.
- `cache := true` (or `SET duckdb_ai_cache = true`) adds an opt-in in-memory
  response cache for the current DuckDB instance. It does not persist across
  processes.
- Run `ai_decision_plan` to estimate requests without inference. Only enable
  `pack_rows` for records allowed to share context. Inspect `ai_cache_stats()`
  and use `ai_evaluate_binary` on labeled outcomes.
- Use `ai_count_tokens` and `ai_recommended_batch_size` to size batches before
  calling a rate-limited provider.

## Evaluate before routing

Use [a labeled table](cookbooks/automatic-evals.md) with `ai_eval`.
Preview using `dry_run := true` first. The comparison and later automatic
refreshes can send many requests. Use only approved providers and inspect
`selected`, `reason`, coverage and holdout quality before serving.
Never treat synthetic or unreviewed answers as human labels.
`ai_eval_report` accepts already graded model or agent outcomes.

## Chain several AI steps

When a task needs more than one model call per row:

- First try to merge steps: `ai_decide` answers several typed questions in one
  request, and `ai_extract_record` returns several fields in one call. Keep
  `ai_redact` as its own step.
- Call each model function once per row in a subquery, then read its fields
  outside: `SELECT r.response, r.error FROM (SELECT ai_try_complete(x) AS r ...)`.
  Writing `(ai_try_complete(x)).response, (ai_try_complete(x)).error` calls the
  model twice.
- Do not reuse a model call's alias in the same `SELECT`
  (`SELECT ai_redact(x) AS clean, ai_summarize(clean)` is a binder error). Use a
  subquery or a step table.
- Pass NULL to skip a row: NULL inputs make no call. `coalesce(x, '')` turns a
  skip into a paid request for an empty string (or an error for `ai_complete`).
- Feed the next step only successful rows (`WHERE error IS NULL`), and put
  conditional steps behind `CASE` or `WHERE`; only matching rows are sent.
- Save every step with its own `ai_enrich` call. The target of one step can be the
  source of the next, so reruns do not pay again.

The [chain AI steps cookbook](cookbooks/chain-ai-steps.md) has a complete,
tested pipeline.

## Machine-readable documentation

The documentation site publishes two plain-text files for LLMs and agents,
regenerated on every docs build:

- [`llms.txt`](https://leonardovida.github.io/duckdb-ai/llms.txt): an index of
  every page with a one-line description.
- [`llms-full.txt`](https://leonardovida.github.io/duckdb-ai/llms-full.txt):
  the full Markdown text of every page in one file.

Fetch `llms-full.txt` when you need the complete function reference in context.
It documents the source on `main`, so confirm the installed version as shown
above before relying on a recently added function.

## Verify source changes

Read the repository's [AGENTS.md](https://github.com/leonardovida/duckdb-ai/blob/main/AGENTS.md) and
[CONTRIBUTING.md](https://github.com/leonardovida/duckdb-ai/blob/main/CONTRIBUTING.md) before editing. Keep tests deterministic:

```sh
GEN=ninja make release
GEN=ninja make test
GEN=ninja make smoke
```

`make smoke` checks request and response shapes against
local HTTP mocks. It does not prove that a live provider accepts the request or
returns every possible response.

For docs changes, run `npm run typecheck` and `npm run build` from `website/`.
Report the version or commit tested and distinguish local mock checks, live
checks, hosted CI, and published artifacts. Do not describe an unmerged change
as available in community installs.
