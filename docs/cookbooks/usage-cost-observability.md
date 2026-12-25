---
sidebar_position: 9
title: "Monitor AI usage, failures, and cost"
sidebar_label: "Usage, failures and cost"
description: "Monitor DuckDB AI provider calls: latency, retries, failures, cache hits, token counts and estimated cost with ai_usage()."
keywords: ["LLM cost monitoring", "ai_usage", "token usage DuckDB", "AI observability"]
---

# Monitor AI usage, failures, and cost

Use this cookbook when a production job needs basic operational visibility:
calls, latency, failures, retries, cache hits, token counts, and estimated cost.

`ai_usage()` is in-process state for the current DuckDB database instance, so
capture it before the process exits or before you call `ai_clear_usage()`. It
keeps only the latest 1,024 events. For larger jobs, snapshot it after each
batch, check `dropped_events` in `ai_usage_summary()`, and record
`ai_usage_totals()`, whose counters survive dropped events.

## Prerequisites

- Configure provider credentials in the environment, for example
  `OPENAI_API_KEY`. See the [provider guides](../provider-guides.md).
- Set a run id before provider calls.
- Decide where usage snapshots should be persisted.

```sql
INSTALL ai FROM community;
LOAD ai;

SET VARIABLE run_id = 'usage-monitoring-2026-07-07T100000Z';
SET duckdb_ai_use_builtin_model_prices = true;
```

`SELECT * FROM ai_model_prices()` lists the built-in prices. A model with no
row there gets `estimated_cost_usd = NULL`. If the built-in prices do not match
your provider contract, pass explicit prices on the production calls instead.
Replace the example numbers with your own:

```sql
SELECT ai_complete(
    'Summarize one production incident.',
    provider := 'openai',
    model := 'gpt-5.6-luna',
    input_token_price_per_million := 0.20,
    output_token_price_per_million := 1.20
);
```

## Tag calls by customer or job

Set `log_tags` so that `ai_usage()` can attribute each call. In an application,
set it on the connection before each request. For a job, set it once.

```sql
SET SESSION duckdb_ai_log_tags = 'customer=42';
```

Tags are plain text and are copied to outbound logs. Use an internal ID rather
than a name or an email address, and never a secret.

## Send tags to outbound logs

Outbound logs are optional. They omit prompt, input, and response text by
default. Replace the endpoint below with your own collector: once it is set,
every later call in the session tries to send a log event there.

```sql
SET duckdb_ai_log_endpoint = 'https://collector.example/ai-usage';
SET duckdb_ai_log_format = 'otlp_json';
SET duckdb_ai_log_tags = 'service=support-pipeline,env=prod';
SET duckdb_ai_log_strict = false;
```

Use strict logging only when the SQL query should fail if the collector is
unavailable. To stop sending logs, run `RESET duckdb_ai_log_endpoint;`.

## Snapshot local usage events

Capture events after each production run, or after each batch for jobs with
more than 1,024 calls:

```sql
CREATE TABLE IF NOT EXISTS ai_usage_events AS
SELECT
    getvariable('run_id') AS run_id,
    now() AS captured_at,
    *
FROM ai_usage()
LIMIT 0;

INSERT INTO ai_usage_events
SELECT
    getvariable('run_id') AS run_id,
    now() AS captured_at,
    *
FROM ai_usage();

SELECT max(dropped_events) AS dropped_events
FROM ai_usage_summary();
```

New versions add columns to the end of `ai_usage()`. If your `ai_usage_events`
table is older, add each missing column once, in this order: `tags` (0.13.0) with
`ALTER TABLE ai_usage_events ADD COLUMN tags VARCHAR;`, and `tenant` (the release
after 0.13.1) with `ALTER TABLE ai_usage_events ADD COLUMN tenant VARCHAR;`.

If `dropped_events` is above 0, some events were evicted before the snapshot,
so the totals below are low. Snapshot more often.

Persist this run's snapshot before clearing the usage buffer. `PARTITION_BY
(run_id)` writes it to its own `run_id=<value>/` folder:

```sql
COPY (
    SELECT *
    FROM ai_usage_events
    WHERE run_id = getvariable('run_id')
)
TO 's3://support-prod/ai/observability/usage'
(FORMAT parquet, COMPRESSION zstd, PARTITION_BY (run_id), OVERWRITE_OR_IGNORE true);

SELECT * FROM ai_clear_usage();
```

## Summarize cost and latency

Aggregate by provider, model, function, and status:

```sql
SELECT
    provider,
    model,
    function_name,
    status,
    count(*) AS calls,
    sum(prompt_tokens) AS prompt_tokens,
    sum(completion_tokens) AS completion_tokens,
    sum(total_tokens) AS total_tokens,
    sum(estimated_cost_usd) AS estimated_cost_usd,
    avg(elapsed_ms) AS avg_elapsed_ms,
    quantile_cont(elapsed_ms, 0.95) AS p95_elapsed_ms
FROM ai_usage_events
GROUP BY ALL
ORDER BY estimated_cost_usd DESC NULLS LAST;
```

Aggregate by customer or job:

```sql
SELECT tags, count(*) AS calls, sum(estimated_cost_usd) AS estimated_cost_usd
FROM ai_usage_events
GROUP BY tags
ORDER BY estimated_cost_usd DESC NULLS LAST;
```

These are estimates. Reconcile them with the provider's bill before you charge
a customer.

Find calls that failed or retried:

```sql
SELECT
    event_id,
    function_name,
    provider,
    model,
    http_status,
    retries,
    error
FROM ai_usage_events
WHERE status <> 'ok'
   OR retries > 0
ORDER BY event_id DESC;
```

## Build alertable checks

These queries are useful as scheduler assertions after a run.

```sql
WITH totals AS (
    SELECT
        count(*) AS calls,
        count(*) FILTER (WHERE status <> 'ok') AS failed_calls,
        sum(estimated_cost_usd) AS estimated_cost_usd
    FROM ai_usage_events
)
SELECT
    calls,
    failed_calls,
    failed_calls::DOUBLE / nullif(calls, 0) AS failure_rate,
    estimated_cost_usd
FROM totals;
```

Alert when `failure_rate` or `estimated_cost_usd` crosses your job budget.

## Reconcile usage to output rows

Usage events are call-level, while output rows are job-level. Store both with the
same run id so they can be reconciled later.

This query assumes you ran the
[audited lakehouse output](audited-lakehouse-output.md) cookbook earlier in the
same DuckDB session and kept its `run_id` (skip this page's
`SET VARIABLE run_id`), so that its `ai_ticket_enriched` table and this page's
`ai_usage_events` table share run ids. On its own, it fails because
`ai_ticket_enriched` does not exist. With different run ids, it returns no
rows.

```sql
SELECT
    output.run_id,
    count(*) AS output_rows,
    usage.calls,
    usage.failed_calls,
    usage.estimated_cost_usd
FROM ai_ticket_enriched AS output
JOIN (
    SELECT
        run_id,
        count(*) AS calls,
        count(*) FILTER (WHERE status <> 'ok') AS failed_calls,
        sum(estimated_cost_usd) AS estimated_cost_usd
    FROM ai_usage_events
    GROUP BY run_id
) AS usage
    ON output.run_id = usage.run_id
GROUP BY output.run_id, usage.calls, usage.failed_calls, usage.estimated_cost_usd;
```

## Clean up

Stop sending outbound logs when you are done:

```sql
RESET duckdb_ai_log_endpoint;
RESET duckdb_ai_log_format;
RESET duckdb_ai_log_tags;
RESET duckdb_ai_log_strict;
```

## Related cookbooks

- [Run production batch enrichment from S3 or Parquet](production-batch-enrichment.md)
- [Enrich rows from Postgres or MySQL](source-database-enrichment.md)
- [Write audited AI outputs to lakehouse tables](audited-lakehouse-output.md)
- [Evaluate before a batch run](evaluate-before-batch.md), which uses
  `ai_usage()` to compare the cost of candidate prompts and models

## Learn more

- [SQL function reference: usage functions](../functions.md#usage-and-catalog-table-functions)
- [Best practices: logging and cost](../best-practices.md#log-usage-without-leaking-text)
- [Runtime behavior: usage and cache state](../runtime-behavior.md#runtime-state-scope)
