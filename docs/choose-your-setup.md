---
title: "Choose your setup: pipeline, application or dashboard"
sidebar_label: "Choose your setup"
description: "Recommended DuckDB AI settings and SQL patterns for ETL pipelines, customer-facing applications, dashboards and hosted MotherDuck."
---

# Choose your setup

Every model call costs time and money, so the main decision is **when** the
call runs.

| You are building | Call the model | Readers see |
| --- | --- | --- |
| [A pipeline](#pipelines) | In a scheduled job, once per new or changed row | A saved table |
| [An application](#applications) | During the request, for a few rows at most | The answer, or a fallback |
| [A dashboard](#dashboards) | Never during a refresh | The table the pipeline saved |

If you are unsure, start with a pipeline. Its result table can feed
applications and dashboards.

## Pipelines

[`ai_enrich`](functions.md#ai_enrichsource-) saves one result per row and calls
the model only for rows that are new, changed or failed. Run this on every
schedule. It assumes a `tickets` table with a unique `id` and a `message`:

```sql
SET duckdb_ai_log_tags = 'job=ticket-labels';

FROM ai_enrich('tickets', key := 'id', input := 'message',
               task := 'classify', labels := ['billing', 'support'],
               target := 'ticket_labels');
```

- **Check the cost first** with `dry_run := true`. A run that needs more than
  10,000 calls stops before it sends anything, until you raise `max_calls`.
- **Check `status` after each run.** `partial` means that another run has work
  to do. Failed rows keep their previous `value` and show the `error`.
- **After you change the prompt, labels or model**, pass `refresh := true`
  once. Without it the run stops, so you never pay for every row by accident.
- **Run one writer at a time** if several processes write to the same table.

To write this logic yourself, for example to add columns, see
[incremental SQL without `ai_enrich`](cookbooks/resumable-enrichment.md#plain-sql).

Brief failures are already [retried twice](runtime-behavior.md#cancellation-and-retries).
For large jobs, read [batch planning](cookbooks/batch-planning.md) and consider
[OpenAI Batch](functions.md#asynchronous-openai-batches).

## Applications

A person is waiting, so bound the time and the number of calls. Run this on
each connection, with an ID for the current customer:

```sql
SET SESSION duckdb_ai_tenant = 'customer-42';
SET duckdb_ai_deadline_ms = 10000;
SET duckdb_ai_tenant_max_concurrent_requests = 4;
SET duckdb_ai_max_requests_per_query = 20;
```

`duckdb_ai_deadline_ms` limits each call with its retries. The tenant settings
keep one busy customer from slowing down the others (both from 0.13.0).

Then handle a failure in your code instead of letting the query fail:

```sql
SELECT r.value AS team, r.error
FROM (
    SELECT ai_classify('I was charged twice.', ['billing', 'support'],
                       return_result := true) AS r
);
```

- **Keep keys on the server** in the environment or a secret. Set
  `DUCKDB_AI_ALLOWED_HOSTS` so that a query cannot send data elsewhere.
- **Pass user text as a query parameter.** Do not build SQL from it.
- **Do not let customers run free SQL** on a connection that has your keys.
  `tenant` separates limits, cached answers and usage. It is not an access control.
  If you must run their SQL, [lock the tenant](functions.md#pragma-ai_lock_tenant) first.
- **Set the tenant again whenever a pooled connection changes customer**, or pass
  `tenant := $customer` with each call.
- **Name a second model** with [`fallback`](runtime-behavior.md#fallback-models)
  when an answer matters more than which model gives it.
- **Keep long work out of the request.** Put it in a pipeline and show the result.

`duckdb_ai_tenant_budget_usd` limits the cost of each customer, and
[`ai_tenants()`](functions.md#ai_tenants) shows it. Both count in memory and start
again after a restart. For a monthly limit, [save the usage events
regularly](cookbooks/usage-cost-observability.md): `ai_usage()` keeps 1,024 events,
with the customer in `tenant`.

For a chat, follow [the chatbot guide](cookbooks/customer-chat.md). It covers
history, search with sources and text that appears while it is written.

## Dashboards

Point the dashboard at saved results. A model call inside a view runs again on
every refresh, for every viewer and every filter change.

```sql
CREATE OR REPLACE VIEW tickets_by_team AS
SELECT coalesce(l.value, 'not labeled yet') AS team, count(*) AS tickets
FROM tickets t
LEFT JOIN ticket_labels l USING (id)
GROUP BY ALL;

SELECT * FROM tickets_by_team ORDER BY team;
```

`duckdb_ai_cache = true` avoids repeated calls while one DuckDB process keeps
running. The cache is in memory, so a restart pays again. It does not replace a
saved table.

## Hosted MotherDuck

MotherDuck [does not run community extensions on its servers](https://motherduck.com/docs/concepts/extensions/duckdb-extensions/).
You have two options:

- **Use `ai` in a pipeline that you run.** Label the rows in your own DuckDB
  process, write the finished table to MotherDuck, and let dashboards and
  applications read it there. The process can be a [MotherDuck
  Flight](https://motherduck.com/docs/concepts/compute/flights/#run-a-local-duckdb-with-community-extensions),
  which can install community extensions in a local DuckDB. Use DuckDB 2.0.1,
  because [MotherDuck does not accept 2.0.0 clients](https://motherduck.com/docs/about-motherduck/release-notes/).
- **Use MotherDuck's own [AI functions](https://motherduck.com/docs/sql-reference/motherduck-sql-reference/ai-functions/)**,
  such as `prompt` and `embedding`, when the call must run on its servers.

`ai` does not run in the browser either, because there is no WebAssembly build.

## Next steps

- [Check your configuration](troubleshooting.md) with `ai_config()`.
- [See what leaves DuckDB](security-data-flow.md) before you use customer data.
- [Share one server](quack-server.md) between several clients.
