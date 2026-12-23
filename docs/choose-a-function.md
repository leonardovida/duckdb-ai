---
title: "Choose the right SQL function"
sidebar_label: "Choose a function"
description: "Compare chat functions, decision models, embeddings and evaluation tools. Pick a result type and know which calls send data."
---

# Choose the right SQL function

Start with the value you want in the next SQL step. A team name, a
probability of a refund and a summary are three different outputs, even
when they come from the same message.

## What should each row return?

| I need | Function | SQL result |
| --- | --- | --- |
| One label from a fixed list | [`ai_classify`](functions.md#ai_classifytext-labels-model-provider) | `VARCHAR` |
| All matching labels | [`ai_classify_labels`](functions.md#ai_classify_labelstext-labels-model-provider) | `VARCHAR[]` |
| A yes or no filter | [`ai_filter`](functions.md#ai_filtertext-predicate-model-provider) | `BOOLEAN` |
| Choices, confidence or a probability | [`ai_decide`](functions.md#ai_decidestate-questions-) | `STRUCT` with named fields |
| Fields defined by a JSON Schema | [`ai_extract_record`](functions.md#ai_extract_recordtext-response_schema-model-provider) | Typed `STRUCT` |
| Generated text | [`ai_complete`](functions.md#ai_completeprompt-model-provider) or [`ai_summarize`](functions.md#ai_summarizetext-model-provider) | `VARCHAR` |
| The next answer in a conversation | [`ai_chat`](functions.md#ai_chatmessages-model-provider), after 0.12.0 | `VARCHAR` |
| A vector for repeated searches | [`ai_embed`](functions.md#ai_embedtext-model-provider) | `DOUBLE[]` |
| A query to inspect before running | [`ai_sql`](functions.md#sql-assistant-functions) | SQL text |

These functions call the chosen provider. For a hosted model, that can send
text outside your environment and incur charges. Use an explicit provider
and an available model from the [provider guides](provider-guides.md).
A local endpoint still needs a running server.

## When should I use a decision model?

Use `ai_classify` to choose a single team with an ordinary chat model. Use
`ai_decide` when you also need a confidence score or have several fixed
questions about each row. The following **local preview** requires 0.10.0
or later. It builds the request without contacting OpenAI.

```sql
SELECT ai_decision_request_json('Please refund my invoice.', {
    team: MAP {'billing': 'Payments and invoices', 'support': 'Other issues'},
    refund: 'Is the customer asking for money back?'
}, provider := 'openai');
```

With a compatible [decision provider](provider-guides.md#decision-models),
replace `ai_decision_request_json` with `ai_decide` to send the request.
The result includes a `team` label, `team_confidence` and a numeric
`refund` probability. A probability of 0.8 is a model estimate. Check it
against labeled examples before deciding which rows need human review.
See [route by confidence](cookbooks/decision-routing.md).

## Which evaluation tool do I need?

These workflows require 0.11.0 or later. All of them work in a self-managed
DuckDB database.

| What you already have | Next step | Model calls |
| --- | --- | --- |
| An answer and an expected value | [`ai_eval_score`](functions.md#ai_eval_scoreactual-expected-grader-tolerance) checks a deterministic rule | None |
| A test set of reviewed inputs and answers | [`ai_eval`](cookbooks/automatic-evals.md) runs candidates and qualifies a winner | None during a dry run. Otherwise only missing predictions |
| Saved probabilities, labels and costs | [`ai_select_model`](functions.md#ai_select_modelprediction_table-) compares model and threshold combinations | None |
| A qualified route | [`ai_auto`](functions.md#ai_autoeval_name-input-run_id) applies the saved prompt to new input | Inference and potentially an incremental refresh |
| Measured results of agent actions | [`ai_eval_report`](functions.md#ai_eval_reportobservation_table) compares actual outcomes and coverage | None |
| Subjective answers with a rubric | [`ai_eval_judge`](functions.md#ai_eval_judgeinput-actual-expected-rubric-provider-model) asks a separate judge for a verdict | Sends the input, answer, reference and rubric |
| Trace exports with no labels yet | [Sample questions and review drafts](cookbooks/trace-evaluations.md) | Only the optional reference step calls a model |

### Compare saved outcomes locally

Suppose a booking agent should create the correct calendar event. Give
each attempt a measured result. Use NULL for an unknown outcome. This
example works without credentials after loading `ai`.

```sql
CREATE TEMP TABLE booking_checks AS
SELECT * FROM (VALUES
    ('agent-a', 'reschedule', 1, true),
    ('agent-a', 'cancel',     1, false),
    ('agent-b', 'reschedule', 1, true),
    ('agent-b', 'cancel',     1, NULL)
) t(candidate, case_id, trial, passed);

SELECT candidate, coverage, accuracy
FROM ai_eval_report('booking_checks') ORDER BY candidate;
```

| candidate | coverage | accuracy |
| --- | ---: | ---: |
| agent-a | 1.0 | 0.5 |
| agent-b | 0.5 | 0.5 |

Both agents succeeded once. The second agent also has a missing outcome.
Keep that gap visible. For a complete benchmark, start from the full
inventory of expected cases and attempts and left join the observed results.

## How do I avoid paying twice?

To process a table, use [`ai_enrich`](functions.md#ai_enrichsource-). It saves
the results and calls the model only for new, changed or failed rows.

In your own query, filter and limit the source **before** calling a model. Then save the result
with `CREATE TABLE … AS SELECT` before reading multiple fields. A normal view
can repeat calls every time you query it. For per-row errors, use
[typed results](functions.md#pipeline-results) from 0.10.0 onward.
For large jobs at a lower price, use
[OpenAI Batch](functions.md#asynchronous-openai-batches).
