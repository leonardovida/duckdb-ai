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

An unpinned auto statement checks the current input and policy once per use case.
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

### Controlled deployments

Pass the approved `run_id` to [`ai_auto`](functions.md#evaluations-and-auto-routing)
to separate qualification from deployment. Pinned requests use committed
run history and skip both the suite refresh lock and the source scan.
A failed experiment on the same suite leaves a pinned deployment unchanged.
Keep a record of the approved ID per environment, reviewer, effective time
and reason. Explicitly withdraw a pin if a correction invalidates the
decision. Protect the run history as deployment configuration.

Dry runs count matching request keys without reading prediction bodies.
A refresh streams stored predictions for one candidate and split at a
time from a dedicated reader. The writer checkpoints successful calls
between blocks. DuckDB can spill the ordered read to disk. Keep space
for temporary files, protect their contents and schedule history cleanup
outside active evaluations.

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

## From spans to reviewed cases

The [trace cookbook](cookbooks/trace-evaluations.md) uses three storage
boundaries. This keeps local use simple and lets a team scale each step
independently.

1. An existing collector writes closed exports. A standalone Python adapter
   converts allowlisted fields to JSONL. The operator controls the tenant
   and content opt-in. The extension imports the normalized rows into
   local DuckDB, DuckLake or an attached writable Iceberg catalog.
2. SQL samples common or failed questions and deterministic slices of
   distinct inputs. An explicit reference-model query prepares missing
   drafts. The DuckDB review queue keeps the original prediction and
   the independent reviewer decision separate.
3. Approved cases become a committed local table. The evaluator reuses
   its existing trial store and quality gates. Whole-agent outcomes still
   come from an external harness and can use the same SQL reporting layer.

Run the SQL with your own scheduler. A managed service can enforce identity,
job leases, retention, review permissions and deployment approvals over
these same tables. Keep network listeners and background workers outside
the database. The extension requires no hosted account. A separate
collector package can evolve independently of SQL grading and routing.
