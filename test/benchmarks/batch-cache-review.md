# Batching and caching in DuckDB AI

The first choice for a new workload is **what can safely be reused**.
For repeated text, reuse exact inputs under a pinned model and a versioned
policy. For many different records, first combine several questions about
one record. Combine different records only after measuring the effect on
accuracy, privacy and input size.

## What other extensions do

These links pin the source or documentation reviewed. The performance
comparison below uses two versions of this repository only.

| Project | Useful behavior | How it applies here |
| --- | --- | --- |
| [duckdb-decide](https://github.com/gzheng92/duckdb-decide/blob/04468393560949bb50fe5606b7946663eb3e05f6/README.md#L394-L438) | Groups questions and identical rows per chunk and packs up to 20 records by default. It describes the risk of shared context. | Added opt-in `pack_rows` with stable answer keys, exact byte limits and an offline plan. Existing independent defaults stay in place outside Jev. |
| [typed_ai](https://github.com/hfmsio/duckdb-typed-ai/blob/eac9b0f12ba1adf26b7ab38322b4eb5b837b02a0/README.md#L170-L236) | Previews cost, reserves spend, retains answers and stops jobs during outages. It also [supports Gemini](https://github.com/hfmsio/duckdb-typed-ai/blob/eac9b0f12ba1adf26b7ab38322b4eb5b837b02a0/README.md#L6-L11). | Added a cold plan, per-query HTTP attempt limits, a failure cutoff and typed Gemini decisions. Dollar budgets remain a separate problem. |
| [duckdb-llm](https://github.com/midwork-finds-jobs/duckdb-llm/blob/09670d7c309a6d64f91aca4ef227214f49030308/src/llm_batch_cache.cpp#L225-L330) | Stages pending work in a [DuckDB table](https://github.com/midwork-finds-jobs/duckdb-llm/blob/09670d7c309a6d64f91aca4ef227214f49030308/src/llm_batch_cache.cpp#L53-L80), submits provider jobs and saves batch IDs. | The resumable example now checkpoints successful exact prompts across processes. Native asynchronous jobs need a separate lifecycle. |
| [Anofox Decide](https://github.com/DataZooDE/anofox-decide/blob/2f29458d74ac790470a7c3a7e5cb79d561f38161/README.md#L36-L47) | Offers local inference and SQL metrics, calibration curves and fitted Platt scaling. | Added a mergeable binary aggregate with coverage, classification metrics, Brier score and calibration error. A failed prediction counts against coverage. |
| [llm_prices](https://github.com/Mattbusel/duckdb-llm-prices/blob/a0e529e90af4a5b1c784782e16e68425be39c0c8/README.md#L1-L32) | Prices token counts offline using a dated catalog. | Added `ai_estimate_cost` for one model and task per request. Unknown rates return NULL. |
| [Flock prompts](https://github.com/dais-labo/flock/blob/832f351fd7776b69cb4498ff0f4870a47e89810b/docs/resource-management/prompts.mdx) and [metrics](https://github.com/dais-labo/flock/blob/832f351fd7776b69cb4498ff0f4870a47e89810b/docs/llm-metrics.mdx) | Keeps versioned SQL prompts and exposes usage and latency. | Added cache counters and namespace isolation. The cookbook uses one versioned SQL macro for planning and execution. |
| [duckthink](https://github.com/pedro-filardi/duckthink/blob/a5b93d09875d3c48124d3bb7640730708cc8f36e/README.md#L78-L154) | Uses dbt metrics, join keys and tags and retrieves a smaller set of tables for generated SQL. | A useful next step for the SQL assistant, especially when serializing a large schema dominates the prompt. |

## Recommended workflow

1. Filter and bound the input **before** calling a model. Give every row a
   stable source ID. Partition sensitive data before running the query.
2. Run [the decision cookbook](../../docs/cookbooks/batch-planning.md).
   Compare independent and packed plans with identical questions. Inspect
   rejected rows, unpriced requests, bytes and estimated cost separately.
3. Set [request limits](../../docs/runtime-behavior.md#limit-requests-per-query).
   A retry consumes another attempt. Zero attempts permits local reuse and
   joining work already in progress. This is separate from network access controls.
4. Save `return_result := true` once. Route errors to retries and ambiguous
   answers to review. Compare precision, recall and coverage on held-out
   labels. Varying a threshold over saved probabilities requires no new calls.
5. Check `ai_cache_stats()` alongside `ai_usage_totals()`. A single embedding
   HTTP attempt can satisfy many misses. For stable repeated prompts across
   restarts, use [durable reuse](../../docs/cookbooks/resumable-enrichment.md).
   The example stores prompts and replies on disk. A crash before commit
   can repeat a paid call.

## Local measurements

Compared the [v0.10.0 source](https://github.com/leonardovida/duckdb-ai/commit/550e5268d25d7547d235defb436edd1b8441cb08)
with this change. Nine alternating rounds per workload on macOS ARM64,
DuckDB 2.0.0 release shells, one DuckDB thread and up to four provider
requests in flight. A loopback HTTP mock waits 2 ms per request and returns
two-dimensional embeddings or deterministic answers in reverse key order.
The timer excludes shell startup and the warm-up request. Each timed query
checks the non-NULL row count and a checksum of row IDs and results. Checksums
matched in all rounds. Byte counts are the sum of JSON request body lengths.

| Workload | HTTP requests before / after | Inputs before / after | Bytes before / after | Median ms before / after |
| --- | ---: | ---: | ---: | ---: |
| 2,048 embeddings, 16 distinct texts, cold | 4 / 1 | 2,048 / 16 | 9,136 / 114 | 14.143 / 7.706 |
| Same texts, warmed cache | 0 / 0 | 0 / 0 | 0 / 0 | 6.615 / 3.086 |
| 2,048 distinct embeddings, cold | 4 / 4 | 2,048 / 2,048 | 13,402 / 13,402 | 14.897 / 13.434 |
| 128 distinct decisions, independent / packed by 16 | 128 / 8 | 128 / 128 | 14,098 / 23,202 | 106.309 / 11.445 |

Both embedding runs use `cache := true`. The unique workload sent exactly
the same work. Its timing ranges overlap, so the small median difference
is inconclusive. The repeated workload avoids 2,032 provider inputs on
a cold cache. The warm run measures local overhead only.

The decision comparison explicitly enables `pack_rows := true` on the new
build. This saved 120 round trips but increased body size by **65%** for
these very short inputs. The record-specific instructions cost space and
the provider sees the whole batch. Never pack unrelated tenants. Order
and vector boundaries affect packing and cache reuse. The mock cannot
establish real token counts, provider latency, answer quality or billing.
For example, [Google's Decisions API](https://aistudio.google.com/docs/decisions-api)
shares input but adds question tokens and [does not support the asynchronous
Batch API](https://aistudio.google.com/docs/models/gemini-decision-1#pricing).

Run [the benchmark](batch_cache_benchmark.py) against two saved release
shells. [Recorded rounds](batch-cache-results.json) include the binary
hashes, counts, checksums and timings.

```sh
python3 test/benchmarks/batch_cache_benchmark.py \
  --before /path/to/duckdb-0.10.0 --after build/release/duckdb --repetitions 9
```

## Product ideas in priority order

| Priority | Proposal | What would prove it works |
| --- | --- | --- |
| 1 | Native resumable jobs. Expose explicit submit, inspect, import and resume actions. Persist a stable input ID, configuration hash, provider job ID, status and error. | Kill a client after submission. Reconnect, reconcile the remote ID and import twice. No duplicate results or blind resubmission. Retry only failed IDs. |
| 2 | Shared spend budgets. Reserve estimated cost under a lock before dispatch, refuse unpriced work under a budget, then reconcile reported usage. | Two connections cannot reserve the same remaining budget. Report unpriced usage and any in-flight cost overrun explicitly. Cache hits spend nothing. |
| 3 | Choose a model and batch size from labeled results. Sweep thresholds and compare cost per correct answer with minimum coverage and per-class recall. | A cheaper configuration that misses a minority class fails the gate. Save the selected model, policy version, evaluation set and decision threshold. |
| 4 | Versioned prompt and context registry. Include schema and dbt manifest revisions in the identity and preview which tables and metrics leave DuckDB. | Changing a metric invalidates affected SQL and prompt entries. A table outside the authorized scope never appears in the provider request. |
