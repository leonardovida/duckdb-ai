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

Save one result per row, with a hash of the input and a version for the prompt.
The next run then calls the model only for rows that are new, changed or
failed.

Create the result table once:

```sql
CREATE TABLE IF NOT EXISTS ticket_labels (
    id BIGINT PRIMARY KEY,
    input_hash VARCHAR,
    version VARCHAR,
    team VARCHAR,
    error VARCHAR,
    labeled_at TIMESTAMPTZ
);
```

Run this on every schedule. It assumes a `tickets` table with a unique `id`
and a `message`:

```sql
SET duckdb_ai_log_tags = 'job=ticket-labels';
SET duckdb_ai_stop_after_failures = 20;

INSERT OR REPLACE INTO ticket_labels
SELECT id, input_hash, 'v1', r.value, r.error, now()
FROM (
    SELECT id, md5(message) AS input_hash,
           ai_classify(message, ['billing', 'support'], return_result := true) AS r
    FROM (
        SELECT t.id, t.message
        FROM tickets t
        LEFT JOIN ticket_labels saved
          ON saved.id = t.id AND saved.input_hash = md5(t.message)
             AND saved.version = 'v1' AND saved.error IS NULL
        WHERE saved.id IS NULL AND t.message IS NOT NULL
        ORDER BY t.id
        LIMIT 500
    )
);
```

- **Repeat it until it inserts no rows.** `LIMIT` sits below the model call, so
  one run makes at most 500 calls plus retries. A crash loses only that batch.
- **Change `v1` in both places** when you change the prompt, labels or model.
- **Failed rows stay visible** in `error` and are tried again next time. The
  batch does not stop at the first one.
- **Run one writer at a time.** Two copies of this job can pay for the same rows.

Brief failures are already [retried twice](runtime-behavior.md#cancellation-and-retries).
For large jobs, read [batch planning](cookbooks/batch-planning.md) and consider
[OpenAI Batch](functions.md#asynchronous-openai-batches).

## Applications

A person is waiting, so bound the time and the number of calls. Run this on
each connection, with an ID for the current customer:

```sql
SET SESSION duckdb_ai_log_tags = 'customer=42';
SET duckdb_ai_timeout_seconds = 10;
SET duckdb_ai_retry_count = 1;
SET duckdb_ai_max_requests_per_query = 20;
```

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
  `log_tags` attributes usage. It is not an access control.
- **Set the tag again whenever a pooled connection changes customer.**
- **Keep long work out of the request.** Put it in a pipeline and show the result.

`SELECT tags, sum(estimated_cost_usd) FROM ai_usage() GROUP BY tags;` shows the
estimated cost per customer. The buffer keeps 1,024 events, so
[save it regularly](cookbooks/usage-cost-observability.md). There is no limit
per customer: `duckdb_ai_budget_usd` covers the whole database and starts again
after a restart.

For a chat screen that shows text as it is written, call the provider from your
application. SQL returns the answer only when it is complete.

## Dashboards

Point the dashboard at saved results. A model call inside a view runs again on
every refresh, for every viewer and every filter change.

```sql
CREATE OR REPLACE VIEW tickets_by_team AS
SELECT coalesce(l.team, 'not labeled yet') AS team, count(*) AS tickets
FROM tickets t
LEFT JOIN ticket_labels l ON l.id = t.id AND l.input_hash = md5(t.message)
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
  applications read it there.
- **Use MotherDuck's own [AI functions](https://motherduck.com/docs/sql-reference/motherduck-sql-reference/ai-functions/)**,
  such as `prompt` and `embedding`, when the call must run on its servers.

`ai` does not run in the browser either, because there is no WebAssembly build.

## Next steps

- [Check your configuration](troubleshooting.md) with `ai_config()`.
- [See what leaves DuckDB](security-data-flow.md) before you use customer data.
- [Share one server](quack-server.md) between several clients.
