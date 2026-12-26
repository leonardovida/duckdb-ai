---
sidebar_position: 5
title: "Runtime behavior"
sidebar_label: "Runtime behavior"
description: "How DuckDB AI runs provider calls: function volatility, concurrency, retries, timeouts, response caching, cancellation, token limits and egress allowlists."
keywords: ["DuckDB AI runtime", "LLM retries", "LLM caching", "concurrency", "timeouts"]
---

# Runtime behavior

This page documents how the `ai` extension executes provider calls at runtime. It is
the operational reference for the retry, caching, concurrency and egress
controls used by the SQL functions.

## Function stability

Model-backed scalar and aggregate functions are registered as `VOLATILE` in
DuckDB. The planner must not constant-fold or reuse their results as if provider
calls were deterministic.

Local helper functions such as `ai_count_tokens()` and
`ai_is_read_only_sql()` remain deterministic and do not call providers.

## Rows that cost a call

A model function runs once for each row that DuckDB passes to it. DuckDB
computes the columns of a `SELECT` before it sorts and limits the rows, so the
extension moves model calls to a later step of the query plan. This query makes
10 calls, however many tickets there are:

```sql
SELECT ticket_id, ai_summarize(body) AS summary
FROM tickets
ORDER BY created_at DESC
LIMIT 10;
```

The model sees only the rows that are left after `WHERE`, `LIMIT`, `OFFSET`,
`DISTINCT ON`, `QUALIFY`, `USING SAMPLE` and `WHERE x IN (SELECT ...)`. This
includes model calls in a view, a subquery or a `WITH` query. Version 0.13.1 and
earlier do this for `WHERE`, and for `LIMIT` without `ORDER BY` and `OFFSET`.

If a model decides in `WHERE`, the conditions that need no model run first, in
whatever order you write them. They can read other tables. This query calls the
model only for tickets that have no label yet:

```sql
SELECT ticket_id
FROM tickets
WHERE ai_filter(body, 'is about billing')
  AND ticket_id NOT IN (SELECT ticket_id FROM ticket_labels);
```

The same goes for `IN`, `EXISTS` and
`created_at > (SELECT max(created_at) FROM ticket_labels)`. A condition that is
false for the whole query, such as `(SELECT sum(cost) FROM spent) < 10` for a
budget, stops it before the first call. Version 0.13.1 and earlier call the model
before they read other tables.

- Several model conditions run in the order in which you write them. Start with
  the one that drops the most rows.
- A condition can rely on the model, as in
  `ai_filter(body, 'is a number') AND body::INTEGER > 5`. The model then also
  sees the rows on which the cast fails, and the query fails only if it keeps one
  of them. `TRY_CAST(body AS INTEGER) > 5` drops these rows without a call. Use it
  also for a long `IN` list, because DuckDB runs `body::INTEGER IN (1, 2, ...)`
  before the model. Version 0.13.1 and earlier run every such cast first.
- You can read a prompt or a threshold from another table, for example with
  `ai_filter(body, (SELECT question FROM settings))`.

Rows that a join drops need no call. This holds for both tables, for a view that
calls a model, and for the groups of `ai_agg()`. This query summarizes only the
tickets of customers in Italy:

```sql
CREATE VIEW ticket_summaries AS
SELECT ticket_id, customer_id, ai_summarize(body) AS summary FROM tickets;

SELECT customers.name, summary
FROM ticket_summaries
JOIN customers USING (customer_id)
WHERE country = 'IT';
```

In a subquery of `IN`, `EXISTS`, `NOT IN` or `NOT EXISTS`, the model sees only
rows that can match a row of the outer query. Version 0.13.1 and earlier call the
model for every row of the view or subquery. Later versions can still do so if
the other table is more than 100 times larger and has over 1 million rows, or if
both tables have over 1,000 rows and are joined only on a range such as
`BETWEEN`.

A subquery can also look up an answer for each row of the outer query. The model
then answers once for each row of the view that is needed, however many rows look
it up. This query makes 1 call per customer, also for customers with many
tickets:

```sql
CREATE VIEW customer_profiles AS
SELECT customer_id, ai_summarize(notes) AS profile FROM customers;

SELECT ticket_id, (
    SELECT profile FROM customer_profiles
    WHERE customer_profiles.customer_id = tickets.customer_id
) AS profile
FROM tickets;
```

The same goes for `EXISTS`, for `LATERAL` and for a view with `ai_agg()`. Version
0.13.1 and earlier make a new call for each ticket. A model function that you
write in such a subquery yourself, as in
`(SELECT ai_summarize(notes) FROM customers WHERE ...)`, still runs for each
ticket.

A `LIMIT` after the join drops rows as well. This query makes 10 calls, for the
latest 10 tickets that have a customer:

```sql
SELECT customers.name, summary
FROM ticket_summaries
JOIN customers USING (customer_id)
ORDER BY ticket_id DESC
LIMIT 10;
```

You can sort by columns of either table, as in
`ORDER BY customers.revenue DESC LIMIT 10`. If both tables are views that call a
model, the query makes up to 20 calls: 10 for each view. If a view combines
several tables with `UNION ALL`, the model sees up to 10 rows of each. Version
0.13.1 and earlier summarize every ticket.

A row also needs no call if the answer cannot change its result. This query calls
the model only for tickets without a `manual_label`, although the view asks it
about every ticket:

```sql
CREATE VIEW labeled_tickets AS
SELECT ticket_id, manual_label,
    ai_classify(body, ['billing', 'technical']) AS ai_label
FROM tickets;

SELECT ticket_id, coalesce(manual_label, ai_label) AS label
FROM labeled_tickets;
```

The same goes for `CASE WHEN is_open THEN ai_label END`, for both sides of `AND`
and `OR`, and for aggregates such as
`count(*) FILTER (WHERE is_open AND ai_filter(body, 'is urgent'))`. Version
0.13.1 and earlier skip these rows only if the model function itself is inside
the `CASE` or `coalesce()`.

The columns that decide can also come from a joined table. This query calls the
model only for tickets that have no label in `manual_labels`:

```sql
SELECT t.ticket_id, coalesce(m.label, t.ai_label) AS label
FROM labeled_tickets AS t
LEFT JOIN manual_labels AS m USING (ticket_id);
```

Version 0.13.1 and earlier call the model for every ticket in this query.

`INSERT OR IGNORE`, `INSERT ... ON CONFLICT DO NOTHING` and `MERGE INTO` need an
answer only for the rows that they write. If `ticket_labels` has a primary key,
this statement calls the model only for new tickets each time it runs:

```sql
INSERT INTO ticket_labels (ticket_id, label)
SELECT ticket_id, ai_classify(body, ['billing', 'technical'])
FROM tickets
ON CONFLICT DO NOTHING;
```

A model function in an action of `MERGE INTO` runs for the rows of that action.
This statement also asks again about tickets whose text has changed:

```sql
MERGE INTO ticket_labels AS l
USING tickets AS t ON l.ticket_id = t.ticket_id
WHEN MATCHED AND l.body <> t.body THEN
    UPDATE SET body = t.body, label = ai_classify(t.body, ['billing', 'technical'])
WHEN NOT MATCHED THEN
    INSERT (ticket_id, body, label)
    VALUES (t.ticket_id, t.body, ai_classify(t.body, ['billing', 'technical']));
```

Version 0.13.1 and earlier call the model for every ticket in both statements.

These queries need more calls than they return rows:

- The answer decides which rows are left, for example in `WHERE`, `ORDER BY` or
  `GROUP BY`.
- An `ORDER BY ... LIMIT` follows a `GROUP BY` that reads the answers or a
  `FULL JOIN`, or one sort expression reads both tables of a join, as in
  `ORDER BY customers.revenue * tickets.priority`. Join, group and limit the input
  first and call the model on the result. Do the same if you join on a range such
  as `BETWEEN` and sort by the other table.
- A column of a joined table decides which answers are needed, as in the query
  with `manual_labels`, but the join has no `=` condition or is an `ASOF JOIN`,
  the joined table calls a model too, or the condition can fail. A cast such as
  `m.score::INTEGER > 2` can fail, and so can
  `m.labeled_at + INTERVAL 7 DAY < now()`. `TRY_CAST(m.score AS INTEGER) > 2`
  cannot. Call the model after the join instead.
- `WITH ... AS MATERIALIZED` and `CREATE TABLE ... AS` compute all of their rows.
- Two parts of a query read the same answer of a `WITH` table. The model then sees
  all rows of that table. If only one part reads the answer, it sees the rows that
  this part needs. In version 0.13.1 and earlier it sees all rows of each `WITH`
  table that a query reads twice.
- A `SECURE VIEW` that calls a model is part of a join or a subquery, or a `LIMIT`
  follows it. Only `WHERE` conditions on its columns run before the model.

A `LIMIT` ends the query as soon as enough rows match. For
`WHERE ai_filter(...) LIMIT 5` the model sees 16 rows first, then 32, 64 and so
on, up to 2,048 at a time. With an `ORDER BY`, DuckDB sorts the rows before the
model sees them. This query starts with the latest tickets and stops when 10 of
them are urgent:

```sql
SELECT ticket_id, body
FROM tickets
WHERE ai_filter(body, 'is urgent')
ORDER BY created_at DESC
LIMIT 10;
```

`ORDER BY random() LIMIT 10` returns a random sample of the matches in the same
way. The model still sees every row if the sort key is an answer.

Queries with a `LIMIT` read the rows with 1 DuckDB thread, because each thread
would pay for enough rows of its own. The requests of a block still run at the
same time. Only a table with more than 10 million rows is read with all threads
if other conditions also drop rows of it.

In 0.13.1 and earlier, a query with an `ORDER BY` calls the model for every row.
Without one, each thread starts with 2,048 rows. The first block also has 2,048
rows if you load another extension with rules for query plans after `ai`.

Each place where you write a model function costs its own call:
`SELECT ai_complete(body), ai_complete(body)` makes 2 calls per row, and the 2
answers can differ. DuckDB copies some calls that you write once. These copies
share one call and one answer:

- The fields of a record: `unnest(ai_extract_record(...))`.
- A macro that uses its argument several times. `NULLIF(ai_complete(body), '')`
  and `split_part(...)` are such macros.
- `CASE ai_classify(...) WHEN 'billing' THEN ... WHEN 'technical' THEN ... END`.
- An aggregate that `HAVING` or `SELECT` repeats, such as `max(ai_score(...))`.

`VALUES` lists and lambdas are the exceptions. There, each copy makes its own
call, so compute the answer in a subquery first. Version 0.13.1 and earlier make
a call for every copy.

DuckDB checks a join condition for each pair of rows. A model call that reads
only one of the 2 tables still runs once per row of that table. This query asks
for 1 score per ticket and gives each ticket the highest level that it reaches:

```sql
SELECT ticket_id, level
FROM tickets
ASOF JOIN levels ON ai_score(body, 'needs an answer today') >= min_score;
```

Rows that the other conditions of the join rule out, such as
`tickets.team = levels.team`, make no call. A call that reads both tables, such
as `ai_filter(a.name || ' and ' || b.name, 'are the same company')`, runs for
each pair that the other conditions leave. With a `LIMIT` or in a recursive
query, a call can also run for each pair if that needs fewer calls. Version
0.13.1 and earlier can call the model for each pair, so a ticket could match 2
levels or none.

To set a limit that no query can pass, use
[`max_requests_per_query`](#limit-requests-per-query).

## Prompt shape

Completion functions accept one user prompt plus an optional system prompt.
Task wrappers and SQL assistant functions build provider messages from their SQL
arguments: static instructions and schema context are placed in the system
message when the selected provider protocol supports it, while row-specific text
stays in the user message.

For a conversation, use [`ai_chat`](functions.md#ai_chatmessages-model-provider).
It sends each stored turn as its own message with its own role. Do not join the
turns into one prompt: a user can then write a line that looks like an answer of
the assistant, and the provider cannot reuse the earlier turns from its prompt
cache.

## Runtime state scope

Usage events, response-cache entries, and provider pacing state are scoped to
the current DuckDB database instance. Separate embedded DuckDB databases in the
same process do not share these buffers.

The affected state includes:

- `ai_usage()` and `ai_clear_usage()`,
- opt-in response cache entries used by `cache := true` or `duckdb_ai_cache`,
- bounded query-local embeddings used to deduplicate `ai_similarity()` inputs,
- generated SQL cache entries for successful `ai_query_data()` binds,
- `duckdb_ai_max_concurrent_requests`,
- `duckdb_ai_min_request_interval_ms`,
- `duckdb_ai_token_limit_per_minute`, and
- the budgets and request counts of each tenant, and the recent failures of
  models that have a fallback.

Evaluation checkpoints and holdout results are stored in the user's
database. See [evaluation architecture](evaluation-architecture.md) for
what refreshes, what is persisted and how to manage access.

## Intra-chunk provider concurrency

Row-wise provider scalar functions prepare row inputs, options, and secrets on
the DuckDB execution thread, then submit provider work to a bounded executor
owned by the current DuckDB database instance. Worker threads persist across
vector chunks instead of being created once per vector. The DuckDB result
vectors are filled after worker completion on the execution thread.

This applies to:

- `ai_complete()`, `ai_try_complete()`, `ai_complete_json()`, and
  `ai_completion_request_json()`,
- task wrappers such as `ai_summarize()`, `ai_classify()`, `ai_redact()`,
  `ai_translate()`, and `ai_filter()`,
- `ai_embed()`, `ai_embedding_request_json()`, and `ai_similarity()`, and
- `ai_sql()`.

The worker count is bounded by `duckdb_ai_max_concurrent_requests` or
`max_concurrent_requests := ...` when configured. Without an explicit cap, a
query uses eight workers, and one more for each further DuckDB thread that runs
the call, whatever the number of CPU cores. The provider rate limiter still
controls outbound request pacing.
Configured worker caps must be between 0 and 64; larger values are rejected
instead of being silently clamped.

### Queries that run at the same time

Every query gets workers of its own, up to 64 for the whole database instance.
When there are more queries than workers, or when
`duckdb_ai_max_concurrent_requests`, `duckdb_ai_min_request_interval_ms` or
`duckdb_ai_token_limit_per_minute` holds requests back, the queries take turns: a
worker or a free request slot goes to the query that has waited longest since its
last request. A short query therefore does not wait until a bulk job is done, and
two equal jobs run at the same speed. One query counts once, however many DuckDB
threads or `ai_enrich()` connections it uses.

More queries mean more requests at the same time. To keep the total below the
limit of your provider, set the cap for the whole instance:

```sql
SET GLOBAL duckdb_ai_max_concurrent_requests = 16;
```

SQL-assistant table functions perform one provider call per invocation, plus up
to `fix_attempts` correction calls when the generated SQL does not bind.
Aggregate functions use one request for groups that fit `max_context_chars` and
a bounded parallel map/reduce request tree for larger groups. The groups of a
`GROUP BY` also run at the same time, within the same worker limit.

One case stays sequential: DuckDB finishes the groups one by one when the
aggregate has its own `ORDER BY`. For many groups, collect the text first:

```sql
SELECT customer, ai_complete('Summarize these notes:' || chr(10) || notes) AS summary
FROM (
    SELECT customer, string_agg(note, chr(10) ORDER BY created_at) AS notes
    FROM customer_notes GROUP BY customer
);
```

## Embedding request packing

`ai_embed()`, `ai_similarity()`, classifier training, and optimized
classification pack embedding inputs by provider/model option group. A request
is closed when the configured input count, estimated token count, or request
byte limit would be exceeded. External model `options` can override these
limits; conservative built-in defaults apply otherwise.

`ai_similarity()` deduplicates both sides of every row, keeps a bounded
query-local embedding cache across DuckDB vector chunks, embeds each distinct
value once, and computes cosine similarity locally. Its request count therefore
scales with packed distinct values rather than two HTTP requests per row. The
query cache is capped at 8 MiB and the database keeps at most eight recent query
caches; `ai_clear_cache()` clears it explicitly. Query-cache hits appear in
`ai_usage_summary()` without increasing `batch_count`.

Embedding requests hold at most 10 texts for DashScope, 96 for Cohere, 100 for
Gemini and Cloudflare, 128 for Ollama and 512 for other providers. An external
model can set its own `max_batch_inputs`.

When a provider rejects a multi-input embedding request with HTTP 413 or a
recognized payload, batch or context-size error, the extension recursively
bisects that request. A text that is too long for the model then fails alone, and
the other texts keep their vectors. Recoverable splits do not count as terminal
failures in usage summaries. Input packing measures the encoded JSON payload, so quotes, control
characters, and other escaped content are included in the byte limit. A single
input that exceeds an external model's declared context or byte limit fails
explicitly.

Most providers reject a text that is longer than the model's limit. Ollama and
Gemini embed its beginning and report no error. Split long texts with
[`ai_generate_chunks()`](functions.md#ai_generate_chunksinput-) first.

### What happens when one input fails

By default, an error fails the statement. With `on_error := 'null'` or
`fail_on_error := false`, `ai_embed` and `ai_similarity` keep successful
results from other requests in the same DuckDB vector chunk.

| Failure | Effect in NULL mode |
| --- | --- |
| Empty or oversized input | The extension skips that input before sending the request. |
| Provider rejects a request with HTTP 400 or 422 | The extension looks for the inputs at fault in smaller requests, and only these return NULL. If the first 3 inputs also fail on their own, every input of the request returns NULL. |
| Provider fails with another error | Inputs in that failed request return NULL. Other requests and cache hits survive. |
| Malformed vector, wrong count or inconsistent indexes | The extension rejects the response as a unit because it cannot safely match vectors to rows. |
| Cached vector conflicts with the configured dimensions | The extension evicts that entry and records the error. A later call can fetch it again. |
| Query interrupt or execution deadline | The query stops, including in NULL mode. |

For example, if the model accepts two inputs per request and requests for
`[a, b]` and `[c, d]` run together, an HTTP 500 for the second leaves
`a` and `b` usable. A similarity score for `(a, c)` is NULL because it
needs both vectors. Inspect the failed rows in your results and use
`SELECT operation_id, model, http_status, error FROM ai_usage() WHERE status = 'error'`
to diagnose the requests. Keep source IDs in the result table so retries can
select just the missing vectors.

## Context-safe aggregate reduction

`ai_agg()` and `ai_summarize_agg()` never truncate grouped input. Groups within
`max_context_chars` use one final request. Larger groups are split between rows,
mapped concurrently into compact evidence, packed, and recursively reduced until
one final request fits. Only a row that is longer than `max_context_chars` is
split itself, between two words where possible. `response_format` and
`response_schema` apply to the final request. Every child uses the parent query's
operation tree for usage attribution. Set `overflow_policy := 'error'` to reject
an oversized group before any provider call. Hierarchical reduction also stops
immediately with an explicit error when a provider's intermediate responses do
not reduce either the chunk count or total byte size.

## Limit requests per query

Use these optional settings to bound a production statement even when DuckDB
runs many chunks and provider workers in parallel. Both settings are global
to the database. Each query has its own counters and reads the settings at
its first model request, including when executing a prepared statement.

```sql
SET duckdb_ai_max_requests_per_query = 100;
SET duckdb_ai_stop_after_failures = 3;
```

- The first setting counts **HTTP attempts**. A batch costs one attempt.
  Retries and both halves of a split each need another. A cache hit or
  joining an in-flight call uses none. The default `-1` is unlimited.
  With `0`, only reuse is possible. A cache miss triggers the normal error
  policy. A request cap does not bound dollars, tokens or rows.
- The second stops new attempts after consecutive terminal transport
  failures, HTTP 401, 403, 429 or 5xx responses. Retries count only when
  exhausted. Other terminal HTTP statuses reset the streak. A local
  validation error does not count. The default `0` disables this feature.
- Each limit covers all providers and model functions in one query.
  In-flight calls can finish. In parallel queries the order of completed
  requests may differ from input order. The counters reset at query end.
  Logging and control-plane operations are outside these limits.
- With `return_result := true`, save the result and retry rows whose
  `r.error` names the limit. The default error policy stops the query.

```sql
RESET duckdb_ai_max_requests_per_query;
RESET duckdb_ai_stop_after_failures;
```

## Estimated token pacing

Completion reservations include the user prompt, system prompt, response schema,
and requested output limit (512 tokens when no output limit is supplied). Schema
text can appear in both the system instructions and the provider's structured
output field; both transmitted copies count. External model input limits use the
same input estimate. `max_input_tokens` limits only input; `context_size` limits
estimated input plus the requested output maximum (512 estimated tokens when unspecified). Both
limits apply when a profile supplies both. Native output limits are read from the
request JSON body. Typed decisions reserve only the input, including
questions and criteria. For embedding models, both context limits constrain input.
Profiles may set `token_estimate_multiplier` to a finite value from 1 through 16
to scale input estimates conservatively for that provider/model; completion
pacing, context checks, and embedding batching share the multiplier. Choose it
from measured usage on representative prompts. It does not provide exact
provider tokenization, and `ai_count_tokens()` retains its unscaled local estimate. Estimates still use roughly one token per four UTF-8 bytes,
so they do not guarantee exact enforcement of a provider's token quota.

Generated SQL caching for `ai_query_data()` also uses the resolved provider,
credential fingerprint, and profile options. Rotating credentials or replacing a
profile therefore creates a new cache key. Recency updates take constant time;
retained key and SQL text is limited to 64 MiB and 1,024 entries per database.
Container overhead is additional. Oversized entries are not retained.

## Cancellation and retries

Provider HTTP calls use libcurl with interrupt-aware progress callbacks. When a
DuckDB query is interrupted, in-flight provider calls abort and retry sleeps are
also interruptible. The DuckDB shell interrupts its query when you press Ctrl+C.
[Python does not](#stop-a-query-in-python-or-a-notebook).

By default, a call is retried up to two times after a failure that usually
passes quickly:

| Failure | Default | With `retry_count := n` |
| --- | --- | --- |
| HTTP 408, 429 or 5xx, or 498 from Groq's flex tier | 2 retries | `n` retries |
| Connection dropped during the request | 2 retries | `n` retries |
| HTTP 429 for an empty account, a spend limit or the limit of a day | No retry | `n` retries |
| The provider asks to wait for more than 2 minutes or sends `x-should-retry: false` | No retry | `n` retries |
| Server refused the connection or was not found | No retry | `n` retries |
| Timeout | No retry | `n` retries |
| HTTP 501 or another 4xx | No retry | No retry |

Some providers send an error with HTTP status 200. OpenRouter does so when a
model fails after it started, and Claude when a stream fails. Such a reply
counts as the HTTP status that its error names, as a number or with a name such
as `rate_limit_error`. In `ai_chat_stream` this applies until the first piece of
text.

`ai_provider_call`, endpoint provisioning and usage logs are never retried by
default, because repeating them can repeat a side effect. Set `retry_count`,
`duckdb_ai_retry_count` or `DUCKDB_AI_RETRY_COUNT` to choose a number, or `0`
to turn retries off. A provider may bill a request that failed on its side, so
a retry can cost more than one call. `ai_usage()` reports `retries` per call.

Retries use exponential backoff that starts at about one second, with
jitter. HTTP `Retry-After` and `retry-after-ms` headers on provider responses
take precedence over the configured backoff, unless they ask for no wait at all.
Gemini and OpenRouter write the wait into the error instead, which counts the
same. Every retry wait, including one that the provider asks for, is capped at
60 seconds.

Usage events keep one `operation_id` for all input events produced by a packed
request. Hierarchical aggregate children additionally carry a
`parent_operation_id`; retries retain the same operation ID and increment the
event's retry count. `ai_usage_summary()` exposes both row-event calls and
distinct request batches, plus bounded-buffer drop counters.

### Stop a query in Python or a notebook

DuckDB's Python client looks for Ctrl+C, or for the stop button of a notebook,
only when a piece of the query is done. With model calls that is often the whole
query: every request is still sent and billed, and then the query fails with
`Query interrupted`.

Run a long query in a thread, so that Python can interrupt it at once:

```python
from concurrent.futures import ThreadPoolExecutor, wait


def run(con, work):
    with ThreadPoolExecutor(1) as pool:
        job = pool.submit(work)
        try:
            while not wait([job], timeout=0.2).done:
                pass
        except KeyboardInterrupt:
            con.interrupt()
            raise
        return job.result()


answers = run(con, lambda: con.sql("SELECT ai_complete(body) AS answer FROM tickets").df())
```

For many rows, start [`ai_enrich`](functions.md#ai_enrichsource-) with
`background := true`. It returns at once, and
[`ai_enrich_cancel`](functions.md#ai_enrich_canceljob_id) stops it and keeps the
answers so far.

## Deadlines

`timeout_seconds` limits one HTTP request. A call can take longer, because it can
wait for a free request slot and retry. `deadline_ms` limits the whole call
(available from 0.13.0):

```sql
SELECT ai_complete('Where is my order?', deadline_ms := 8000, on_error := 'null');
```

- The time covers waiting, retries and fallback models. A retry that cannot
  start in time is not made.
- It applies to one model call. A query over 100 rows makes 100 calls, and each
  has its own deadline from the moment it starts. For the whole query, use
  DuckDB's `max_execution_time`.
- Reaching it is an error of the call, so `on_error` and `return_result` work.
  `max_execution_time` instead stops the query, and nothing is returned.

Set it for a connection or for all with `duckdb_ai_deadline_ms`, or with the
`DUCKDB_AI_DEADLINE_MS` environment variable.

## Fallback models

`fallback` names the models to try when the first one fails (available from
0.13.0). Each name is an
[external model](functions.md#create-external-model-and-ai_models) or a secret:

```sql
CREATE EXTERNAL MODEL backup WITH (
    provider = 'anthropic', model = 'claude-haiku-5-5', model_type = 'completion'
);
SELECT ai_complete('Where is my order?', provider := 'openai', fallback := 'backup');
```

| What happens | Next model? |
| --- | --- |
| HTTP error, timeout, refused or dropped connection, rejected key | Yes |
| The model declines to answer | Yes |
| The answer is cut off at `max_tokens`, or does not match a schema or label | No |
| The first model has no key or an unknown provider name | No, so that a wrong setup is noticed |
| A budget, `duckdb_ai_max_requests_per_query` or another local limit | No |
| `ai_chat_stream` has already returned text | No |

- A model that has a next one is not retried automatically, because the next
  model answers sooner. An explicit `retry_count` is respected.
- With `deadline_ms`, each model gets an equal share of the time that is left. Of
  8 seconds, the first of two models gets 4.
- After three failures in a row (connection, timeout, HTTP 429 or 5xx), a model
  moves to the end of the list. Every 30 seconds one call tries it again. An
  outage therefore slows down a few calls and not every call. Any other answer
  of the provider starts the count again, but a cached answer does not.
- Prompt, output limits and response format stay the same. `request_options` is
  not sent to the fallback, because its fields belong to one provider.
- `return_result := true` returns the provider and model that answered. Each
  failed attempt has its own row in `ai_usage()`.
- Every model in the list receives the prompt. Use only providers that may see
  this data. `allowed_hosts` applies to all of them.

`fallback` does not apply to `ai_provider_call`, decision functions or
embeddings, since vectors of different models cannot be compared. Set it for
all other functions with `duckdb_ai_fallback` or `DUCKDB_AI_FALLBACK`.

## HTTP connection behavior

The extension initializes libcurl once per process. Each worker thread keeps a
libcurl handle and reuses its connections for later requests. The handles share
DNS results and TLS sessions.

Provider calls use the configured `timeout_seconds` for the total request
(default 120 seconds, or `DUCKDB_AI_TIMEOUT_SECONDS`). The
connect timeout defaults to the smaller of 10 seconds and the total timeout. Set
`connect_timeout_seconds := ...`, `duckdb_ai_connect_timeout_seconds`, or
`DUCKDB_AI_CONNECT_TIMEOUT_SECONDS` to override it for provider requests.

Provider redirects are not followed. This avoids forwarding authorization or
API-key headers to an unexpected redirect target.

Provider and usage-log destinations must use `http` or `https`. URLs containing
embedded credentials or raw control characters are rejected before libcurl is
called. The same control-character check applies to generated HTTP headers.

Provider and usage-log response bodies are limited to 64 MiB by default to
prevent an untrusted endpoint from growing an unbounded in-memory buffer. Set
`DUCKDB_AI_MAX_RESPONSE_BYTES` to a positive byte count, up to 1 GiB, when a
large batched embedding response requires a different bound.

`CURLOPT_NOSIGNAL` is enabled so DuckDB host processes are not exposed to
libcurl signal behavior during DNS or timeout handling.

## Decision batching

Use [the batch planning cookbook](cookbooks/batch-planning.md) to compare
one-row requests against bounded groups. `pack_rows := true` puts multiple
inputs into one context on non-Jev providers. It repeats question instructions
for each input. A lower request count may still use more tokens. Validate on
representative labels and keep different tenants in separate queries.

## Response caching

Response caching is opt-in:

```sql
SET duckdb_ai_cache = true;

SELECT ai_complete('Summarize this repeated prompt.');
SELECT ai_complete('Summarize this repeated prompt.');

SELECT * FROM ai_clear_cache();
```

The response cache is in-memory and scoped to the current DuckDB database
instance. It is keyed by provider, model, endpoint, request payload, and
response-relevant options, including the optional `cache_namespace`. Change it
when a model alias, a policy or a prompt revision changes. Calls with a
different `tenant` never share a cached answer. A namespace is a
cache partition, not an access boundary. API keys are not stored directly in
cache keys.

With caching enabled, identical embedding inputs within an option group
are looked up once per chunk. Only misses reach the batch packer. Overlapping
batches from different connections share in-flight inputs, including with a
scalar call, when they have the same dimension constraint. An input owner completes its own work before waiting on other
owners. When the owner is cancelled or reaches a limit of its own, such as
`deadline_ms` or a budget, one of the waiters sends the request instead. A
provider failure is shared. Clearing the response cache detaches pending entries.
Existing waiters can still finish, but a late reply cannot overwrite a newer entry.

Repeated decision inputs share one result within a chunk. Answer keys use
positions within the request, so skipped NULLs and earlier batches do not
change the key. An entire decision batch must match for cross-query reuse.
Failures shared by repeated inputs are eligible for a fresh call next time.
Inspect `ai_cache_stats()` for lookup and deduplication counts. For reuse
after reopening the database, see [resumable enrichment](cookbooks/resumable-enrichment.md).

Cached responses still record usage events, but their elapsed time is reported
as `0` because no provider HTTP request was made.

The cache holds up to 64 MiB of response bodies and keys per database, plus
container overhead, and at most 100,000 entries. Set `cache_max_entries := ...`,
`duckdb_ai_cache_max_entries`, or `DUCKDB_AI_CACHE_MAX_ENTRIES` to change the
number of entries. Use `0` to disable response-cache storage.

The oldest entries leave first, so a rerun over more rows than fit finds none of
them. That is about 100,000 short answers, but only a few thousand embeddings.
`evictions` in `ai_cache_stats()` shows when this happens. For larger tables,
save the results with [`ai_enrich()`](functions.md#ai_enrichsource-).

`ai_query_data()` also keeps a small in-memory generated-SQL cache for successful
binds. `ai_clear_cache()` clears the response, generated-SQL, and similarity
query caches.

Typed completion functions validate their output before recording a successful
usage event. Invalid JSON, schema violations, unknown classification labels,
invalid booleans or scores, and record projection failures produce error events
and evict the rejected response from the cache. A later call can request a fresh
response. Validation failures do not automatically retry the model call.

## Deterministic performance benchmark

The local benchmark uses a threaded mock embedding endpoint and reports request
count, wall time, peak DuckDB thread count, peak resident memory, and dropped
usage events for 1,000 and 10,000 rows. It also derives a provider cost estimate
from mock token usage at a fixed price:

```sh
python3 test/benchmarks/ai_runtime_benchmark.py
```

It covers unique `ai_embed()` inputs and repeated `ai_similarity()` inputs. The
latter uses 20 distinct values at both row counts, making a regression from
query-level distinct-value scaling directly visible in `http_requests`.

## Egress allowlisting

Use `duckdb_ai_allowed_hosts` or per-call `allowed_hosts := ...` to restrict
provider and usage-log destinations:

```sql
SET duckdb_ai_allowed_hosts = 'ai-gateway.internal,api.openai.com';

SELECT ai_complete(
    'Summarize this.',
    allowed_hosts := 'api.openai.com'
);
```

Entries can be hostnames, `host:port`, full URLs, wildcard subdomains such as
`*.example.com`, or `*`. An entry with a port allows only that port.

The allowlist check runs before the HTTP request, so disallowed hosts fail
without sending a provider request. When the `DUCKDB_AI_ALLOWED_HOSTS`
environment variable is set, a request must match it as well, so session and
per-call allowlists can only narrow it. Stored API keys are only sent to the
origin they are configured for; see [security and data flow](security-data-flow.md).

## JSON parsing

Provider responses and JSON Schema inputs are parsed with DuckDB's vendored
`yyjson` parser. This covers completion text extraction, token usage fields,
embedding arrays, `ai_complete_json()` validation, and
`ai_complete_record()` projection.

`ai_complete_json()` and `ai_complete_record()` intentionally implement a
documented JSON Schema subset rather than full JSON Schema draft parity.
Schema `pattern` checks use RE2-compatible regular expressions so validation
has bounded-time matching behavior; constructs unsupported by RE2 are rejected.
A pattern or `$ref` that cannot be checked is an error, also inside `anyOf` or
`not`.

`if`, `then`, `else`, `dependentSchemas`, `dependentRequired` and the older
`dependencies` are checked like `allOf`, `anyOf`, `oneOf` and `not`. `format`,
`unevaluatedProperties` and `unevaluatedItems` are not checked.

Type unions accept only their listed types. Nested boolean schemas are supported:
`true` allows any value and `false` rejects every value. String `minLength` and
`maxLength` count Unicode code points, so an emoji counts as one and a combining
mark counts separately from its base character. Numeric equality and bounds
compare the original decimal values, including equivalent exponent spellings.
`multipleOf` checks also use decimal arithmetic, so `123456.78` is a multiple of
`0.01`. `prefixItems` checks the elements of a tuple by position, and `items`
applies to the elements after them.
Numbers whose double conversion is non-finite are rejected. Typed integer
projection preserves exact values within the signed `BIGINT` range; projected
`number` fields use DuckDB `DOUBLE` precision.

## Lifetime and persisted diagnostics

`ai_query_cache_stats()` exposes generated SQL cache retention, bounds and
lookup/eviction counters. `ai_usage_totals()` keeps provider row events, transport
attempts, failures, cache hits and partial known-token totals independently of
usage-event eviction. Counters are per database, protected by the existing state
mutexes, and reset by their corresponding clear function. They are in memory;
[`examples/resumable_enrichment.py`](https://github.com/leonardovida/duckdb-ai/blob/main/examples/resumable_enrichment.py)
(see the [resumable enrichment cookbook](cookbooks/resumable-enrichment.md)) persists each batch's usage snapshot in the same
transaction as its results, so totals survive process reopening and uncommitted
snapshots roll back with a crashed batch.
