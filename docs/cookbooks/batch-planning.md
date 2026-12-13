---
title: "Plan, run and evaluate decision batches"
sidebar_label: "Plan decision batches"
description: "Compare decision batch sizes in DuckDB, estimate spend offline, measure accuracy and calibration, and check cache reuse."
---

# Plan, run and evaluate decision batches

**Requires `ai` 0.11.0 or later.** [Check your installed version](../installation.md#check-the-installed-api)
before running these examples.

Start with the **offline** section. It requires the `ai` extension but no
credentials or running model. The second section sends the sample to
OpenAI Decisions and requires `OPENAI_API_KEY` in the DuckDB process.

If you also want DuckDB to block network access, run the offline section
in a fresh connection after `SET allow_persistent_secrets = false` followed
by `SET enable_external_access = false`. Use a separate database instance
for inference. See [egress controls](../security-data-flow.md#egress-controls).

When network latency dominates, combining questions can save round trips.
It also repeats instructions. A model can be influenced by neighboring
records. Only combine rows allowed to share context. Keep independent
requests for unrelated tenants, untrusted text or sensitive decisions.

## Estimate both runs offline

Use a versioned SQL macro so the same question goes to planning and
inference. For real comparisons, replace the toy labels with independent
human judgments, include difficult negatives and reserve a held-out set.

```sql
CREATE TEMP TABLE sample AS
SELECT * FROM (VALUES
    (1, 'Please refund the duplicate charge.', true),
    (2, 'Please change my billing address.', false),
    (3, 'I need my money back.', true),
    (4, 'Is a refund possible?', false)
) AS t(id, body, actual);

CREATE TEMP MACRO refund_v1() AS {
    refund: 'Does the customer explicitly request money back, beyond asking about policy?'
};

CREATE TEMP TABLE plans AS
SELECT 'independent' AS variant, id,
       ai_decision_plan(body, refund_v1(), provider := 'openai',
                        batch_size := 1, cache := false) AS p
FROM sample
UNION ALL
SELECT 'packed', id,
       ai_decision_plan(body, refund_v1(), provider := 'openai',
                        pack_rows := true, batch_size := 8, cache := false)
FROM sample;

SELECT variant, countif(p.starts_request) AS requests,
       sum(p.request_bytes) AS bytes, sum(p.estimated_input_tokens) AS tokens,
       count(p.error) AS rejected,
       countif(p.starts_request AND p.estimated_cost_usd IS NULL) AS unpriced,
       sum(p.estimated_cost_usd) AS known_usd
FROM plans GROUP BY variant ORDER BY variant;
```

For these four rows, expect four independent requests and one packed
request. Only the first row of each request carries its totals.
Check `rejected` and `unpriced` before using the sum. A NULL price means
unknown. Planning assumes a cold cache, ignores retries and approximates
tokens from bytes. Actual packing depends on scan order and vector boundaries.

Use the estimate to stop a script before an unexpectedly expensive run.
This example rejects either unpriced requests or an estimated total above
one cent. Run scripts with the CLI's `-bail` flag. This is a preflight
check. To bound HTTP attempts as well, the next example sets a
[query limit](../runtime-behavior.md#limit-requests-per-query) of five,
matching the two variants combined. Neither limit guarantees a dollar cost.

```sql
SELECT CASE
    WHEN count(p.error) > 0 THEN error('Inspect the rejected rows')
    WHEN countif(p.starts_request AND p.estimated_cost_usd IS NULL) > 0
        THEN error('Missing price')
    WHEN sum(p.estimated_cost_usd) > 0.01 THEN error('Review the planned cost')
    ELSE 'Ready for review'
END AS preflight
FROM plans;
```

## Compare quality on saved results

**The next block calls the provider.** It runs both variants once and
disables caching for the comparison. The source labels stay in DuckDB.

```sql
SET duckdb_ai_max_requests_per_query = 5;
CREATE TEMP TABLE predictions AS
SELECT 'independent' AS variant, id, actual,
       ai_decide(body, refund_v1(), provider := 'openai',
                 batch_size := 1, cache := false, return_result := true) AS r
FROM sample
UNION ALL
SELECT 'packed', id, actual,
       ai_decide(body, refund_v1(), provider := 'openai',
                 pack_rows := true, batch_size := 8, cache := false,
                 return_result := true)
FROM sample;
RESET duckdb_ai_max_requests_per_query;
```

All remaining queries read saved data. You can compare thresholds without
running inference again.

```sql
SELECT variant, count(r.error) AS failed,
       ai_evaluate_binary(actual, r.value.refund, 0.8) AS metrics
FROM predictions GROUP BY variant ORDER BY variant;

SELECT a.id, a.actual, a.r.value.refund AS independent,
       b.r.value.refund AS packed, a.r.error, b.r.error
FROM predictions a JOIN predictions b USING (id)
WHERE a.variant = 'independent' AND b.variant = 'packed'
  AND (a.r.error IS NOT NULL OR b.r.error IS NOT NULL
       OR (a.r.value.refund >= 0.8) IS DISTINCT FROM (b.r.value.refund >= 0.8));
```

A higher threshold can reduce false positives and miss more true positives.
Compare coverage alongside accuracy. A failed batch reduces coverage even
if all answered rows are correct. Brier score and calibration error measure
probability quality and do not depend on the threshold. Four rows illustrate
the workflow and cannot establish a production threshold.

## Reuse work in production

Set `cache := true` only when equal inputs should receive the same answer.
Set `cache_namespace := 'refund-v1'` on calls and change it when your
model alias or policy changes. For decision workloads that are frequently
reordered, prefer independent requests to maximize reuse. For stable
batches, keep ordering and question definitions consistent.

```sql
SELECT * FROM ai_cache_stats();
SELECT * FROM ai_usage_totals();
```

These tables are database-wide. Compare snapshots in a quiet database.
For larger-than-memory jobs, [save exact prompt results](resumable-enrichment.md)
or materialize your own result table. Keep a source ID and a revision,
and select failed identities when rerunning the job.
