---
sidebar_position: 6
title: "Resume a local enrichment job"
sidebar_label: "Resumable enrichment"
description: "Checkpoint DuckDB LLM enrichment jobs in bounded batches and retry failed rows without repeating saved successes."
keywords: ["resumable LLM batch", "DuckDB checkpoint", "retry failed rows", "ai_try_complete"]
---

# Resume a local enrichment job

**Start with [`ai_enrich`](../functions.md#ai_enrichsource-).** One statement
saves results in a table, skips rows that are done and resumes after a crash. Add
`background := true` to go on with other queries while it runs, and follow it with
[`ai_enrich_jobs()`](../functions.md#ai_enrich_jobs) (in the release after 0.13.1).
Use the options below when you need something it does not do:

- [Plain SQL](#plain-sql), to control the table and the query yourself.
- [The Python example](#prepare-the-job), to checkpoint prompts from a file with
  usage totals per batch.

## Plain SQL

Save a hash of the input and a version for the prompt with each result. The
next run then finds the rows that are new, changed or failed.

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

## Use the Python example

Use the source-checkout example `examples/resumable_enrichment.py` when a local
batch job must resume after closing DuckDB without calling the provider again
for saved successful rows. This is a single-writer example using the existing
`ai_try_complete` API and a persistent DuckDB database.

## Prepare the job

Use stable, non-blank source identifiers and non-null prompts. Keep the checkpoint database
on durable local storage. Configure credentials through the provider's environment
variables before starting the process, following the [provider guide](../provider-guides.md).
Never put credentials in prompts or configuration versions.

The checkpoint identity includes the source identifier, prompt hash and explicit
configuration version. Change the configuration version when changing anything
that affects results, including provider, model, model revision, endpoint, prompt
policy or generation settings. A moving model alias cannot automatically invalidate
stored results.

By default, a saved result is reusable only for the same source ID, prompt and
configuration fingerprint. To deliberately reuse a successful exact prompt for
different source IDs, opt in to the durable prompt cache and choose an explicit
namespace:

```sh
python3 examples/resumable_enrichment.py \
  --duckdb ./build/release/duckdb \
  --database ./enrichment.duckdb \
  --input ./input.csv \
  --provider ollama \
  --model qwen3.8:27b \
  --config-version triage-v1 \
  --reuse-exact-prompts \
  --cache-namespace triage-production-v1 \
  --batch-size 100
```

The cache key uses the exact prompt, the configuration fingerprint and the
explicit namespace. A cache entry is written only after a successful result
commits, so errors are never reused. Changing either the configuration version
or namespace produces a new fingerprint and calls the provider again. Keep the
default mode when source-specific results or tenant-specific isolation are
required.

Changing a prompt creates a new identity and leaves the previous result in the
checkpoint as history. Removing a row from the CSV does not delete its saved
results, and adding it back with the same prompt can reuse that saved identity.

From the repository root, create `input.csv`:

```csv
source_id,prompt
1,Summarize in one sentence: I was charged twice.
2,Summarize in one sentence: My query became slow.
```

Use Python 3 and a DuckDB shell with `ai` installed, or the source build at
`build/release/duckdb`. The command below uses the local Ollama model
`qwen3.8:27b`. Pull it first, which is a large download, or pass a model you
already have with `--model`:

```sh
ollama pull qwen3.8:27b
```

Then run one batch:

```sh
python3 examples/resumable_enrichment.py \
  --duckdb ./build/release/duckdb \
  --database ./enrichment.duckdb \
  --input ./input.csv \
  --provider ollama \
  --model qwen3.8:27b \
  --config-version triage-v1 \
  --batch-size 100
```

This command calls your configured model. The provider must be running or
accessible. Hosted providers may charge for these calls. The optional
`--base-url` overrides the endpoint, and credentials remain in environment
variables. Provider, model and explicit endpoint are included automatically in
the configuration fingerprint. Keep `--config-version` for changes the example
cannot detect, such as a model revision behind an alias.

## Resume and inspect results

Each invocation selects a bounded batch of pending work before evaluating the
model function. Results are materialized once, then saved. Run the same command
again to process remaining rows and retry failures. Reopening the same checkpoint
database retains successful rows and avoids repeating their calls.

With `--reuse-exact-prompts`, a successful prompt-cache hit is included in the
bounded plan but does not call the provider. The invocation still records the
source-specific result and includes durable cache hits in its usage snapshot.
The row limit and retry ordering are unchanged.

A provider error remains eligible for a later attempt. A successful provider
response means the API returned text, not that the content is correct. Add the
validation required by your application before using model output for decisions.
Older prompt/configuration versions remain in the checkpoint database for inspection.
Untouched rows are selected before failed rows, followed by the least-attempted
failures, so permanent failures do not block new work. Each invocation prints
`attempted`, `succeeded` and `failed` counts. Zero attempted rows means every
current input identity already has a saved success.

Inspect the checkpoint with the same DuckDB shell:

```sh
./build/release/duckdb enrichment.duckdb -c \
  'SELECT source_id, config_version, response, error, attempts FROM enrichment_results ORDER BY source_id;'
```

This table includes historical versions. Filter by `config_hash` and
`prompt_hash` when adapting the example into a downstream join. The example
replaces a failed identity with its latest attempt, rather than keeping an
attempt-by-attempt audit log. Duplicate identifiers or missing prompts fail
before provider calls.

Preview the current bounded plan without provider calls or committed database
changes:

```sh
python3 examples/resumable_enrichment.py \
  --duckdb ./build/release/duckdb \
  --database ./enrichment.duckdb \
  --input ./input.csv \
  --provider ollama \
  --model qwen3.8:27b \
  --config-version triage-v1 \
  --reuse-exact-prompts \
  --cache-namespace triage-production-v1 \
  --dry-run
```

The preview marks each row as `provider-call`, `shared-in-batch` or
`durable-cache-hit` and prints the totals. Equal cold prompts share one
provider call. The preview shows source IDs and hashes without printing
prompt text. It reads the checkpoint and rolls back any changes. For a new
job it uses an in-memory database.

Run the local HTTP mock experiment without credentials or live model calls:

```sh
python3 test/smoke/resumable_enrichment_smoke.py --duckdb ./build/release/duckdb
```

On POSIX systems, it checks bounded batches, failure retries, persistence across
new processes, prompt/configuration invalidation, input rejection and rollback
after killing a process midway through a batch. The crash check also confirms
that the first provider call is repeated on restart when its result was not committed.

## Persist batch usage

The example also commits `enrichment_batch_usage` with each non-empty batch's results. It
records the configuration hash, completion time, provider row events, transport
attempts (including retries), failures, cache hits, known reported tokens, and
unknown-token event counts from `ai_usage_totals()`. These snapshots survive
reopening and roll back with an uncommitted batch. A no-op rerun does not add a
zero-usage snapshot. Treat known tokens as partial
when unknown events are present; database rollback cannot undo provider charges.

```sql
SELECT config_hash, sum(request_attempts) AS attempts,
       sum(known_total_tokens) AS known_tokens,
       sum(unknown_token_events) AS unknown_events
FROM enrichment_batch_usage GROUP BY config_hash;
```

## Understand the limits

- Run one writer at a time. This example does not coordinate workers or schedule jobs.
- A crash after the provider responds but before the batch commits can repeat
  requests on restart. Database transactions cannot roll back an external model
  call or its cost. Smaller batches reduce the amount of uncommitted work.
- The database stores prompts, responses and error text. Apply the same access
  and retention controls as the source data. A prompt hash is an identity aid,
  not a privacy boundary.
- Exact-prompt reuse is safe only when the same prompt text is authorized to
  receive the same result for every source ID in the namespace. Do not enable it
  for prompts containing tenant-specific context, secrets, personal data or
  time-sensitive instructions unless that sharing is intentional. A namespace
  is an isolation label, not an access-control boundary.
- Durable reuse can reduce provider calls and cost, but it does not undo calls
  or charges already made, and it does not make model responses deterministic.
  Configuration fingerprints and explicit namespaces are the invalidation and
  isolation controls.
- Failed rows can be retried indefinitely across invocations. Inspect persistent
  errors before repeatedly running the job, and use a separate remediation queue
  for permanent failures when adapting this example.

For a SQL-only version of the same idea, where each step table skips rows that
already succeeded, see [chain several AI steps](chain-ai-steps.md). For
object-storage exports and usage capture, see
[production batch enrichment](production-batch-enrichment.md),
[Postgres and MySQL enrichment](source-database-enrichment.md) and
[usage monitoring](usage-cost-observability.md).
