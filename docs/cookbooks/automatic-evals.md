---
title: "Choose a model with your own evals"
sidebar_label: "Evals and auto routing"
description: "Build a labeled evaluation table, compare models on cost and reliability, refresh changed inputs and grade recorded agent outcomes in DuckDB."
---

# Choose a model with your own evals

**Requires `ai` 0.11.0 or later.** [Check your installed version](../installation.md#check-the-installed-api)
before running these examples.

Start with two columns, **input** and **expected**. Keep the table in a
file-backed DuckDB database to reuse answers after restarting. One call to
`ai_eval` compares the models and saves a decision. Use `ai_auto` on new
rows. No hosted evaluation service is required.

For example, suppose a sales team only wants to update a meeting status
when the recipient has actually agreed to attend. An answer like “send me
the agenda” is a useful negative case. A missed invitation and a false
acceptance may have quite different consequences.

## 1. Create a test set locally

If you have reviewed examples, use `CREATE TABLE rsvp AS SELECT message AS
input, reviewed_label AS expected FROM reviewed_replies`. Without a
`split` column, DuckDB AI assigns a stable development or holdout split by
hash. Add `group_id` for related examples such as messages from the same
conversation. Use a time-based split yourself when predicting future events.

Here is a runnable sample with explicit splits. These short examples
illustrate the mechanics. Use representative examples and real failures
to assess your own workload.

```sql
CREATE TABLE rsvp AS SELECT * FROM (VALUES
  ('I accept the invite.',              'yes', 'dev'),
  ('I cannot make that time.',          'no',  'dev'),
  ('Tuesday works. I accept.',          'yes', 'dev'),
  ('Can we find another date?',         'no',  'dev'),
  ('We accept the proposed slot.',      'yes', 'dev'),
  ('Send me the agenda first.',         'no',  'dev'),
  ('Happy to accept. See you there.',   'yes', 'dev'),
  ('Let me check with my team.',        'no',  'dev'),
  ('I accept for tomorrow.',            'yes', 'dev'),
  ('Please remove me from this invite.','no',  'dev'),
  ('I accept. Please add my colleague.','yes', 'holdout'),
  ('What is this meeting about?',       'no',  'holdout'),
  ('I will attend and accept the slot.','yes', 'holdout'),
  ('Out of office this week.',          'no',  'holdout'),
  ('I accept the revised invitation.',  'yes', 'holdout'),
  ('Not sure yet.',                     'no',  'holdout'),
  ('We both accept.',                   'yes', 'holdout'),
  ('Who else will be there?',           'no',  'holdout'),
  ('I accept the 3 pm time.',           'yes', 'holdout'),
  ('Could we do 4 pm instead?',         'no',  'holdout')
) AS t(input, expected, split);

SET VARIABLE instruction =
  'Reply yes if the sender agreed to attend. Otherwise reply no. Message: {{input}}';

SELECT provider, model, dev_pending, holdout_pending, max_new_calls, reason
FROM ai_eval('rsvp', provider := 'openai', prompt := getvariable('instruction'),
             grader := 'normalized', dry_run := true);
```

The preview makes no provider calls and saves no settings. Each candidate
has ten development examples. Only one candidate can advance to the ten
holdout examples. The cold run therefore needs at most 30 predictions.
`max_new_calls` is the same total on each row. Never sum that column.

## 2. Compare models and qualify one

**The next query sends the examples to OpenAI and can incur charges.**
Configure the provider key in the process environment or a matching
DuckDB secret. Use [the request and spending controls](../functions.md#ai_budget)
when running an unfamiliar workload.

```sql
SELECT model, pass_all_k, cost_per_1000, holdout_accuracy,
       holdout_lower_bound, selected, reason
FROM ai_eval('rsvp', provider := 'openai', prompt := getvariable('instruction'),
             grader := 'normalized')
ORDER BY selected DESC, cost_per_1000;
```

The runner sends only the rendered input to each candidate. It grades
answers locally. A model must answer every trial, pass every critical case,
meet the accuracy target and have a known price. The cheapest eligible
development model is checked on the holdout. **If that check fails, no model
is selected.** Trying more candidates on the same holdout would turn it into
another development set.

The default development and holdout targets are 90% of cases passing every
trial. The lower end of the holdout's 95% Wilson interval must also reach
70%. Even 10 successes out of 10 yield a lower bound of only 72.2%. For
a 90% lower bound, set `min_lower_bound := 0.90` and collect enough examples.
You need at least 35 independent holdout successes even with no failures.
A confidence interval describes sampling uncertainty. It cannot correct biased
labels or guarantee future accuracy.

To select candidates yourself, replace `provider` with
`models := ['openai/gpt-6-luna', 'gemini/gemini-3.8-flash']`. Each named
provider receives the development inputs. For self-hosting, use model IDs
available on your own server and supply your own cost estimates, for example
`models := ['ollama/small', 'ollama/large']` and
`cost_per_1000 := MAP {'ollama/small': 0.15, 'ollama/large': 0.55}`.
These illustrative costs are USD per thousand calls. Replace them with
your measurements.

## 3. Use the winner

**Run only after checking that one row was selected.** This calls the
qualified provider. Supply the original input. The stored prompt is applied
automatically. Save the result once before expanding its fields.

```sql
CREATE TEMP TABLE scored_replies AS
SELECT id, ai_auto('rsvp', body) AS r
FROM (VALUES (1, 'I accept the invitation.'), (2, 'I need more time.')) t(id, body);

SELECT id, r.value, r.error, r.provider, r.model FROM scored_replies ORDER BY id;
```

For a text-only return value, use
`ai_complete(body, model := 'auto', eval := 'rsvp')`. A missing winner
stops serving before any new production input is sent. The evaluation
itself can make calls to refresh changed cases. Set `auto_refresh := false`
on the evaluation for deployments where refreshes must run separately.

For production rollouts, keep a selected run ID in deployment configuration
and call `ai_auto('rsvp', body, run_id := getvariable('approved_run'))`.
A pin skips refresh and keeps serving that run if a later evaluation
fails. Set a different approved ID to promote or roll back. See
[controlled deployments](../evaluation-architecture.md#controlled-deployments).

## 4. Update incrementally

Use normal SQL to edit the source. Preview the changes first.

```sql
INSERT INTO rsvp VALUES ('I accept for the whole team.', 'yes', 'dev');
SELECT model, dev_pending, holdout_pending, max_new_calls
FROM ai_eval('rsvp', dry_run := true);
```

The next call to `ai_auto` checks the changed set before serving. To run
the update explicitly, use `SELECT * FROM ai_eval('rsvp')`. Both reuse
successful predictions. Changing a label or grader regrades saved answers.
A different finalist can need new holdout predictions. A model revision
behind an alias requires a new `revision` to force fresh trials.

Use `trials := 3` to check repeatability. `pass_at_k` measures the fraction
of cases with at least one successful attempt. `pass_all_k` measures the
fraction that succeeded every time. Three identical failures count as
one failed case when estimating confidence. Each trial is a separate
provider call, even with the response cache enabled.

## 5. Inspect failures and regressions offline

```sql
SELECT run_id, completed_at, model, selected, reason, new_calls, reused
FROM ai_eval_history('rsvp') ORDER BY completed_at DESC, model;

SELECT run_id, case_id, model, trial, expected, actual, error
FROM ai_eval_details('rsvp') WHERE NOT passed;

SELECT run_id, model, split, slice, cases, coverage, pass_all_k
FROM ai_eval_slices('rsvp');
```

Add a `slice` column to review individual languages or intents. Set
`min_slice_accuracy` for a minimum in each observed slice. Mark cases such
as unauthorized changes with `critical = true`. One miss disqualifies a
candidate. Review unexpected successes as well as failures. Keep a fresh
holdout for major revisions, especially after inspecting answers or tuning
a prompt against previous results.

## Score a complete agent workflow

**This example is offline.** The outcome of a scheduling agent is whether
the correct booking exists. An agent saying “Booked” is insufficient.
Use SQL to grade the final database state and convert agent outcomes into
the same four columns. A view over local tables, DuckLake or Iceberg
can supply them.

```sql
CREATE TEMP TABLE outcomes AS
SELECT candidate, case_id, trial,
       CASE WHEN finished THEN actual_booking = expected_booking END AS passed
FROM (VALUES
    ('agent-a', 'meeting-1', 1, true,  '10:00', '10:00'),
    ('agent-a', 'meeting-1', 2, true,  '11:00', '10:00'),
    ('agent-b', 'meeting-1', 1, true,  '10:00', '10:00'),
    ('agent-b', 'meeting-1', 2, false, NULL,    '10:00')
) t(candidate, case_id, trial, finished, actual_booking, expected_booking);

SELECT * FROM ai_eval_report('outcomes');
```

Both agents pass once in two attempts. Agent B has 50% coverage. In a
real evaluation, join attempts to an independent inventory of expected
cases first so an entirely missing case remains visible. Combine mandatory
checks such as the correct time, owner and exactly one booking. Keep the
separate assertions for diagnosis. Run only in isolated test environments
if replay could change external systems.

## Review model-generated labels and judgments

Generated reference answers are drafts. Store them with
`label_source = 'model'` or `'pending'` until a reviewer checks them.
The runner excludes both from inference and selection. Change reviewed
examples to `'verified'` and add difficult negative cases. Keep the source
model, prompt revision, reviewer and timestamp in your own provenance columns.

For open-ended responses, [`ai_eval_judge`](../functions.md#evaluations-and-auto-routing)
takes an explicit model, reference and rubric. It sends all three texts
to the judge. Materialize its verdicts, inspect abstentions and compare
them with independent human judgments on a calibration sample. Evaluate
false approvals and rejections separately for each slice. Judge verdicts
never authorize an automatic route on their own.

## Design references

- [OpenAI evaluation best practices](https://developers.openai.com/api/docs/guides/evaluation-best-practices)
  informed task-specific checks, production examples and calibration against human judgments.
- [Anthropic's agent evaluation guide](https://www.anthropic.com/research/demystifying-evals-for-ai-agents)
  informed outcome checks, multiple trials and the distinction between occasional and reliable success.
- [LangSmith dataset management](https://docs.langchain.com/langsmith/manage-datasets)
  and [Braintrust experiments](https://www.braintrust.dev/docs/evaluate/run-evaluations)
  informed stable splits and inspectable run history.
- [NIST's interval guidance](https://www.itl.nist.gov/div898/handbook/prc/section2/prc241.htm)
  describes binomial confidence intervals.
