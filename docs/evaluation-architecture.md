---
title: "Self-managed evaluations and agent outcomes"
sidebar_label: "Evaluation architecture"
description: "How the ai extension stores reproducible trials and qualifies model routes, with a portable contract for evaluating agent workflows."
---

# Self-managed evaluations and agent outcomes

The [eval cookbook](cookbooks/automatic-evals.md) covers the SQL workflow.
This page explains what runs where, what is persisted and where an external
trace pipeline can connect.

## One extension, two ways to evaluate

Keep grading and model selection in `ai`. They share DuckDB's execution,
secrets, provider adapters, rate limits and cost accounting. Users who only
need local scoring can load the same extension and call `ai_eval_score` and
`ai_eval_report` without any model credentials. Loading the extension creates
no tables, starts no jobs and uploads no data.

| Workload | Boundary | Who owns execution |
| --- | --- | --- |
| Pick a cheaper model for a prompt or yes/no decision | Labeled DuckDB table with `input` and `expected` | `ai_eval` runs the candidates. `ai_auto` applies the winner. |
| Evaluate a tool-using agent, retrieval system or business process | A table or view containing `candidate`, `case_id`, `trial` and nullable BOOLEAN `passed` | The application or test harness runs the workflow. DuckDB grades the recorded outcomes. |
| Check a subjective criterion | Saved input, answer, reference and one rubric | A user explicitly invokes `ai_eval_judge`. Reviewers calibrate or override verdicts. |

A higher text score alone cannot qualify an agent to make a booking or
issue a refund. Evaluate the resulting state, permitted actions and side
effects in the application's own environment. The extension never replays
tools or treats a language model's description as proof of the outcome.

## What changes trigger work

Each evaluation name refers to one committed table in the current
database's `main` schema. Explicit runs and refreshes use a separate
connection in autocommit mode. Changes become visible on the next statement.
A completed block of successful predictions is checkpointed independently.
The trial history, leaderboard and winning route are published together in
a transaction. Interrupting a block can repeat calls that have yet to
commit. External charges cannot be rolled back.

| Change | Effect |
| --- | --- |
| Reorder rows or reopen a file | The same labeled set and policy can reuse the saved winner. |
| Add or edit an input | Only missing predictions are requested. Development cases run on all candidates, holdout cases on the finalist. |
| Correct a label, change a threshold, edit a slice or mark a case critical | Regrade stored outputs. A different finalist can require fresh holdout predictions. |
| Increase `trials` | Keep earlier trials and collect only the extra attempts. |
| Change prompt, task or `revision` | Collect fresh evidence. Increment `revision` when a provider alias, model weights, retrieval logic or policy changes behind an unchanged name. |
| Change the candidate list | Reuse unchanged candidates. New candidates need development trials. |
| Change credential or endpoint | Automatic serving stops until an explicit evaluation checks the new configuration. |
| A model call fails | The failed trial remains inspectable. A later explicit run retries missing predictions. |

An auto statement checks the current input and policy once per use case.
Unchanged cases avoid model calls for evaluation, but the runner still
reads and fingerprints the labeled sample. Keep the sample small. The
runner serializes refreshes of the same suite within a database instance.
It uses bounded provider concurrency. An explicit rerun saves a new
history entry even if all predictions came from checkpoints. Auto serving
does not write another entry for unchanged data.

Successful responses, including incorrect predictions, are reusable. Only
failed requests are retried. Repeated trials have distinct identities and
bypass the response cache. Price estimates use the original token reports,
so a reused answer does not make an expensive model look free.
The ranking is a comparison on the chosen examples, not a quotation for
a different production traffic mix.

## What stays in DuckDB

Use a dedicated database for each trust boundary. Back it up and manage
retention as you would for the source data. The four internal tables are
ordinary DuckDB tables in `main`. Restrict writes to trusted users and
access them through the public functions where possible.

| Table | Contents |
| --- | --- |
| `ai_eval_runs` | Run ID, completion time, policy, selected candidate and dataset and configuration hashes. |
| `ai_eval_leaderboard` | Per-candidate scores and reasons. |
| `ai_eval_trials` | Case and group identifiers, label provenance, references, trial grades, errors and links to predictions. |
| `ai_eval_outputs` | Successful responses, probabilities, token reports and latency, keyed by request identity and trial. |

Deleting a source row removes it from future scoring. Historical labels,
answers and errors remain until explicitly removed. To retire a suite and
its derived data, take a backup, stop writers and delete that suite's rows
from all four tables together. Drop or redact the source separately. Avoid
putting private text in identifiers. `ai_clear_cache()` does not erase
durable evaluation data.

## Boundary for a future trace pipeline

Trace collection, sampling and a managed service are separate from this
implementation. An external collector could write to DuckLake, Iceberg or
another store. Keep that choice out of model routing.

1. Store a stable trace and span identity, timestamps, workflow revision,
   tenant, model, cost, outcome and redacted input reference. Enforce
   retention, authorization and redaction before any model can receive text.
2. Deduplicate retries by logical request identity. Sample common requests
   by frequency and retain rare failures, hard negatives and risky actions
   in separate slices. Keep an unbiased sample to estimate production rates.
3. Produce draft references with a pinned, stronger model where useful.
   Keep the reference model revision, rubric and reviewer identity. Use
   `label_source = 'model'` until a reviewer or independent system verifies
   the answer. Never promote the reference model solely by agreement with itself.
4. Materialize approved cases into the local evaluation database. Carry
   `case_id` and a conversation-level `group_id` forward. Freeze a holdout
   before comparing versions. Run the application separately for each
   candidate, including its tools and retrieval settings, in isolated state.
5. Present a view of outcomes to `ai_eval_report`. Keep the original trace
   ID and per-criterion failures for review. A scheduler can run the same SQL
   a user runs locally. A managed service can add identity, scheduling,
   notifications and approval workflows without owning the scoring format.

A separate extension becomes worthwhile if trace capture needs its own
network listener, background workers, dependencies or release cadence.
The interface between that component and the evaluator can remain SQL.
