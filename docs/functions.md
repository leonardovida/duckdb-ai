---
sidebar_position: 2
title: "SQL function reference"
sidebar_label: "SQL function reference"
description: "DuckDB AI SQL function reference: ai_complete, ai_classify, ai_extract_record, ai_embed, ai_query_data and every other function, with named options, settings, examples and result types."
keywords: ["DuckDB AI functions", "ai_complete", "ai_embed", "ai_classify", "LLM SQL functions", "DuckDB settings"]
---

# SQL function reference

Use [Choose a function](choose-a-function.md) to start from a task,
or jump straight to the [function index](#function-overview),
[pipeline results](#pipeline-results), [named options](#named-options) or
[settings and secrets](#session-and-database-settings). On the website,
press **Ctrl K** or **⌘ K** to search by name.

This page tracks `main`. [Check your installed API](installation.md#check-the-installed-api)
before using newer features. In particular, `return_result` needs 0.10.0
and [automatic evaluation](#evaluations-and-auto-routing), [trace review](#trace-import-and-review)
and [OpenAI Batch](#asynchronous-openai-batches) need 0.11.0.

Scalar functions go in the select list. Use table functions in `FROM`.

```sql
SELECT ai_is_read_only_sql('SELECT 42') AS read_only;
SELECT * FROM ai_usage();
```

## Inputs and types

- Text inputs accept any DuckDB type. Numbers, dates, UUIDs, BLOBs, lists,
  structs and whole rows are sent as their text form, so
  `ai_complete(t) FROM tickets t` sends the row as `{'id': 1, 'body': ...}`.
  `ai_provider_call` is the exception: its body must be JSON text. `ai_embed`
  and `ai_similarity` reject a list of numbers, because it is an embedding
  already.
- Positional model and provider arguments can be columns or macro parameters,
  so each row can use a different model: `ai_complete(prompt, model_column)`.
  A number, boolean, list or struct in their place is an error. Other options
  need a name, as in `ai_summarize(body, max_tokens := 100)`.
- Named options use `name := value` and follow every positional argument.
  An unknown or misspelled option name is an error, and an argument passed by
  position is always positional, even when its column is called `model` or
  `temperature`.
- Named options must be constant, but they can come from `getvariable(...)`,
  macro parameters and prepared-statement parameters (`model := $1`). A NULL
  option, for example an unset variable, leaves the session or provider
  default in place.
- JSON-valued options (`response_schema`, `request_options`, `metadata`,
  `label_descriptions`, `examples`) accept JSON text or a `STRUCT`, `MAP` or
  list, which is converted to JSON:
  `ai_extract_record(body, {type: 'object', properties: {urgency: {type: 'integer'}}})`.
- `include_tables` and `exclude_tables` accept a list, a single table name or a
  comma-separated string.

## Function overview

| Function | Type | Description |
| --- | --- | --- |
| [`ai_enrich(source, ...)`](#ai_enrichsource-) | Table | Runs one of the row functions below over a table and saves the results, calling the model only for new, changed or failed rows. |
| [`ai_enrich_jobs()`](#ai_enrich_jobs) | Table | Lists the `ai_enrich` runs in the background with their progress. |
| [`ai_enrich_cancel(job_id)`](#ai_enrich_canceljob_id) | Table | Stops a run in the background and keeps its answers. |
| [`ai_complete(prompt[, model[, provider]])`](#ai_completeprompt-model-provider) | Scalar | Calls a completion model and returns text. |
| [`ai_chat(messages[, model[, provider]])`](#ai_chatmessages-model-provider) | Scalar | Answers a conversation with user and assistant turns. |
| [`ai_chat_stream(messages, ...)`](#ai_chat_streammessages-) | Table | Answers one conversation in pieces while the model writes it. |
| [`ai_chat_start(messages, ...)`](#ai_chat_startmessages-) | Table | Starts an answer and returns its ID at once. |
| [`ai_chat_read(chat_id, ...)`](#ai_chat_readchat_id-) | Table | Waits for the next text of an answer that was started. |
| [`ai_chat_cancel(chat_id)`](#ai_chat_cancelchat_id) | Table | Stops an answer that was started, and returns its text so far. |
| [`ai_decide(state, questions[, ...])`](#ai_decidestate-questions-) | Scalar | Answers typed questions with a decision model (OpenAI, Gemini, Jev, Clef, Perplexity, Ollama, any `/v1/systemone` endpoint) and returns a typed STRUCT. |
| [`ai_jev(text, questions[, ...])`](#ai_jevtext-questions-) | Scalar | `ai_decide` with the provider fixed to TypeSafe Jev. |
| [`ai_provider_call(request_json, provider := ...)`](#native-provider-json) | Scalar | Sends a native JSON body and returns full JSON or buffered SSE events. |
| [`ai_try_complete(prompt[, model[, provider]])`](#ai_try_completeprompt-model-provider) | Scalar | Calls a completion model and returns `STRUCT(response, error)` for row-level failure capture. |
| [`ai_complete_json(prompt[, model[, provider]])`](#ai_complete_jsonprompt-model-provider) | Scalar | Calls a completion model and validates the response as a JSON object or array. |
| [`ai_complete_record(prompt, response_schema[, model[, provider]])`](#ai_complete_recordprompt-response_schema-model-provider) | Table | Calls a completion model and projects a JSON object into typed columns from a JSON Schema. |
| [`ai_extract_record(text, response_schema[, model[, provider]])`](#ai_extract_recordtext-response_schema-model-provider) | Scalar | Extracts one typed `STRUCT` per row from text using a JSON Schema. |
| [`ai_completion_request_json(prompt[, model[, provider]])`](#ai_completion_request_jsonprompt-model-provider) | Scalar | Returns the completion request JSON without making a network call. |
| [`ai_embed(text[, model[, provider]])`](#ai_embedtext-model-provider) | Scalar | Calls an embedding model and returns `DOUBLE[]`. |
| [`ai_embedding_request_json(text[, model[, provider]])`](#ai_embedding_request_jsontext-model-provider) | Scalar | Returns the embedding request JSON without making a network call. |
| [`ai_similarity(left_text, right_text[, model[, provider]])`](#ai_similarityleft_text-right_text-model-provider) | Scalar | Embeds two strings and returns cosine similarity. |
| [`ai_rerank(query, candidate[, model[, provider]])`](#ai_rerankquery-candidate-model-provider) | Scalar | Uses a completion model to score candidate relevance from `0` to `1`. |
| [`ai_score(input, criteria[, model[, provider]])`](#ai_scoreinput-criteria-model-provider) | Scalar | Scores how well input satisfies criteria from `0` to `1`. |
| [`ai_summarize(text[, model[, provider]])`](#ai_summarizetext-model-provider) | Scalar | Summarizes text with a completion model. |
| [`ai_sentiment(text[, model[, provider]])`](#ai_sentimenttext-model-provider) | Scalar | Classifies text as positive, neutral, or negative. |
| [`ai_fix_grammar(text[, model[, provider]])`](#ai_fix_grammartext-model-provider) | Scalar | Rewrites text with corrected grammar, spelling, and punctuation. |
| [`ai_redact(text[, model[, provider]])`](#ai_redacttext-model-provider) | Scalar | Masks direct personal data, credentials, secrets, and payment identifiers. |
| [`ai_translate(text, target_language[, model[, provider]])`](#ai_translatetext-target_language-model-provider) | Scalar | Translates text to the target language. |
| [`ai_classify(text, labels[, model[, provider]])`](#ai_classifytext-labels-model-provider) | Scalar | Chooses one label from a comma-separated `VARCHAR` or `VARCHAR[]` label list. |
| [`ai_classify_labels(text, labels[, model[, provider]])`](#ai_classify_labelstext-labels-model-provider) | Scalar | Chooses zero or more labels from a comma-separated `VARCHAR` or `VARCHAR[]` label list. |
| [`ai_classify_result(text, labels[, ...])`](#ai_classify_resulttext-labels-model-provider) | Scalar | Returns multi-label classification as `STRUCT(value, error, metadata)`. |
| [`ai_classify_optimized(text, artifact[, ...])`](#ai_classify_optimizedtext-artifact-) | Scalar | Uses a local centroid classifier and falls back to an LLM below the configured confidence margin. |
| [`ai_extract(text, instruction[, model[, provider]])`](#ai_extracttext-instruction-model-provider) | Scalar | Extracts requested information from text. |
| [`ai_filter(text, predicate[, model[, provider]])`](#ai_filtertext-predicate-model-provider) | Scalar | Evaluates a natural-language predicate and returns `BOOLEAN`. |
| [`ai_agg(text, instruction[, model[, provider]])`](#ai_aggtext-instruction-model-provider) | Aggregate | Runs one completion over grouped text values and an instruction. |
| [`ai_summarize_agg(text[, model[, provider]])`](#ai_summarize_aggtext-model-provider) | Aggregate | Summarizes grouped text values. |
| [`ai_build_classifier(text, labels[, ...])`](#ai_build_classifiertext-labels-) | Aggregate | Builds an experimental persisted classifier artifact for cost-optimized single-label classification. |
| [`ai_generate_chunks(text[, ...])`](#ai_generate_chunksinput-) | Table | Splits text into deterministic Unicode-aware fixed or recursive chunks. |
| [`ai_prep_search(text[, ...])`](#ai_prep_searchinput-) | Table | Produces retrieval and context-enriched embedding chunks for RAG. |
| [`ai_parse_document(content, mime_type, parser_profile[, ...])`](#ai_parse_documentcontent-mime_type-parser_profile-) | Table | Calls a normalized remote document parser without bundling PDF/OCR dependencies. |
| [`ai_sql(question[, schema_context[, model[, provider]]])`](#ai_sqlquestion-schema_context-model-provider) | Scalar | Generates one read-only DuckDB `SELECT` statement. |
| [`ai_query_data(question[, schema_context[, model[, provider]]])`](#ai_query_dataquestion-schema_context-model-provider) | Table | Generates one read-only `SELECT` at bind time and executes it as a subquery. |
| [`ai_schema_prompt([include_tables])`](#ai_schema_promptinclude_tables) | Table | Returns deterministic local catalog context for prompting SQL models. |
| [`ai_explain_sql(sql[, ...])`](#ai_explain_sqlsql-) | Table | Explains one read-only DuckDB `SELECT` statement. |
| [`ai_fix_sql(sql[, ...])`](#ai_fix_sqlsql-) | Table | Rewrites a broken query as one corrected read-only DuckDB `SELECT`, or rewrites one line with `mode := 'line'`. |
| [`ai_is_read_only_sql(sql[, check_binding])`](#ai_is_read_only_sqlsql-check_binding) | Scalar | Returns whether SQL is one parser-valid read-only `SELECT`; optionally also checks it binds against the catalog. |
| [`ai_validate_read_only_sql(sql[, check_binding])`](#ai_validate_read_only_sqlsql-check_binding) | Scalar | Returns normalized SQL or raises if it is not one read-only `SELECT`; optionally also checks it binds against the catalog. |
| [`ai_count_tokens(text[, model[, provider]])`](#ai_count_tokenstext-model-provider) | Scalar | Returns a local approximate token count. |
| [`ai_recommended_batch_size(input_tokens_per_row, max_output_tokens_per_row, token_limit_per_minute[, request_limit_per_minute[, safety_factor]])`](#ai_recommended_batch_sizeinput_tokens_per_row-max_output_tokens_per_row-token_limit_per_minute-request_limit_per_minute-safety_factor) | Scalar | Returns a conservative row batch size for rate-limited AI jobs. |
| [`ai_provider_base_url(provider)`](#ai_provider_base_urlprovider) | Scalar | Returns the default base URL for a supported provider. |
| [`ai_provider_protocol(provider)`](#ai_provider_protocolprovider) | Scalar | Returns the internal provider protocol. |
| [`ai_usage()`](#ai_usage) | Table | Returns recent per-database AI usage events. |
| [`ai_usage_summary()`](#ai_usage_summary) | Table | Returns query-level calls, batches, retries, cache hits, cost, and dropped-event counters. |
| [`ai_usage_totals()`](#ai_usage_totals) | Table | Returns lifetime provider counters independent of event-buffer eviction. |
| [`ai_budget()`](#ai_budget) | Table | Inspect the shared USD limit, outstanding reservations and estimated spend. |
| [`ai_tenants()`](#ai_tenants) | Table | Inspect requests, cost and rejections per customer. |
| [`PRAGMA ai_lock_tenant(tenant)`](#pragma-ai_lock_tenant) | Pragma | Give a connection a tenant that its SQL cannot change. |
| [`ai_set_tenant_token(tenant, token)`](#ai_set_tenant_tokentenant-token) | Table | Set or revoke the token a tenant uses to connect to a Quack server. |
| [`ai_quack_login(session_id, token, server_token)`](#ai_quack_loginsession_id-token-server_token) | Scalar | Quack authentication hook that knows the tenant of each token. |
| [`ai_quack_query(session_id, query)`](#ai_quack_querysession_id-query) | Scalar | Quack authorization hook that locks each connection to its tenant. |
| [`ai_cache_stats()`](#ai_cache_stats) | Table | Inspect response cache reuse, size and evictions. |
| [`ai_decision_plan(state, questions[, ...])`](#ai_decision_planstate-questions-) | Scalar | Preview decision batch sizes, estimated tokens, prices and rejected rows offline. |
| [`ai_estimate_cost(provider, model, task, input_tokens, output_tokens[, cache_reads[, cache_writes]])`](#ai_estimate_costprovider-model-task-input_tokens-output_tokens-cache_reads-cache_writes) | Scalar | Estimate the USD cost of a single request using catalog rates. |
| [`ai_trace_read(path, tenant[, include_content])`](#ai_trace_readpath-tenant-include_content) | Table macro | Read normalized trace exports. |
| [`PRAGMA ai_trace_ingest`](#pragma-ai_trace_ingest) | Pragma | Insert new spans and reject conflicting copies. |
| [`ai_trace_summary(table_name, tenant[, ...])`](#ai_trace_summarytable_name-tenant-since_ns-until_ns) | Table macro | Summarize span errors, outcomes, latency and usage. |
| [`ai_trace_questions(table_name, tenant, workflow[, ...])`](#ai_trace_questionstable_name-tenant-workflow-) | Table macro | Sample common, failed or uniformly hashed questions. |
| [`PRAGMA ai_init_trace_review`](#pragma-ai_init_trace_review) | Pragma | Create a review queue. |
| [`ai_trace_drafts(table_name, tenant, workflow, provider, model, instructions, revision[, ...])`](#ai_trace_draftstable_name-tenant-workflow-provider-model-instructions-revision-) | Table macro | Generate missing reference answers for review. |
| [`ai_trace_cases(tenant, workflow, revision)`](#ai_trace_casestenant-workflow-revision) | Table macro | Materialize approved examples. |
| [`ai_eval(table_name[, ...])`](#ai_evaltable_name-) | Table | Compare models, qualify a winner and reuse saved trials. |
| [`ai_auto(eval_name, input[, run_id])`](#ai_autoeval_name-input-run_id) | Macro | Apply the latest qualified route or pin a specific run. |
| [`ai_eval_score(actual, expected[, ...])`](#ai_eval_scoreactual-expected-grader-tolerance) | Scalar | Run one local deterministic check. |
| [`ai_eval_judge(input, actual, expected, rubric, provider, model)`](#ai_eval_judgeinput-actual-expected-rubric-provider-model) | Macro | Ask an explicit judge for a verdict and reason. |
| [`ai_eval_history(eval_name)`](#ai_eval_historyeval_name) | Table macro | Read past leaderboards and policies. |
| [`ai_eval_details(eval_name)`](#ai_eval_detailseval_name) | Table macro | Inspect saved predictions, errors and grades. |
| [`ai_eval_slices(eval_name)`](#ai_eval_sliceseval_name) | Table macro | Check results by segment and split. |
| [`ai_eval_report(observation_table)`](#ai_eval_reportobservation_table) | Table macro | Score observed outcomes from any workflow. |
| [`ai_select_model(prediction_table[, ...])`](#ai_select_modelprediction_table-) | Table macro | Select a model, batch size and threshold using saved predictions and cost. |
| [`ai_evaluate_binary(label, probability[, threshold])`](#ai_evaluate_binarylabel-probability-threshold) | Aggregate | Measure coverage, accuracy and calibration for a binary decision. |
| [`ai_query_cache_stats()`](#ai_query_cache_stats) | Table | Returns generated SQL cache size, bounds, hits, misses, and evictions. |
| [`ai_clear_usage()`](#ai_clear_usage) | Table | Clears the per-database usage event buffer and lifetime counters. |
| [`ai_clear_cache()`](#ai_clear_cache) | Table | Clears per-database in-memory response and generated-SQL caches. |
| [`PRAGMA ai_init_registry`](#pragma-ai_init_registry) | Pragma | Create prompt and evaluation tables in the current database. |
| [`ai_prompts()`](#ai_prompts) | Table macro | List saved prompt versions and their cache namespaces. |
| [`ai_prompt(name, revision, input)`](#ai_promptname-revision-input) | Macro | Render a pinned prompt with literal input text. |
| [`ai_prompt_eval(name, revision)`](#ai_prompt_evalname-revision) | Table macro | Prepare an evaluation dataset without inference. |
| [`ai_config([...])`](#ai_config) | Table | Shows the provider, model, URL and key source each kind of call would use, and what is missing. |
| [`ai_secrets()`](#ai_secrets) | Table | Lists configured `duckdb_ai` secrets with credentials redacted. |
| [`ai_models()`](#create-external-model-and-ai_models) | Table | Lists safe external-model metadata and validation status. |
| [`PRAGMA ai_batch_init`](#pragma-ai_batch_init) | Pragma | Create a persistent job table for OpenAI Batch. |
| [`ai_batch_submit(job_key[, ...])`](#ai_batch_submitjob_key-secret--) | Table | Upload and submit a staged job. |
| [`ai_batch_status()`](#ai_batch_status) | Table macro | Inspect checkpoints offline. |
| [`ai_batch_resume(job_key[, ...])`](#ai_batch_resumejob_key-secret---remote_id--) | Table | Poll once and import terminal results. |
| [`ai_batch_results(job_key)`](#ai_batch_resultsjob_key) | Table macro | Read typed saved results by source ID. |
| [`ai_batch_retry(job_key)`](#ai_batch_retryjob_key) | Table macro | Prepare failed inputs for a new job. |
| [`ai_provision_endpoint(profile[, ...])`](#endpoint-control-plane-functions) | Table | Dry-runs or explicitly submits guarded asynchronous endpoint provisioning. |
| [`ai_endpoint_status(operation_id)`](#endpoint-control-plane-functions) | Table | Returns the current normalized endpoint operation status. |
| [`ai_deprovision_endpoint(profile)`](#endpoint-control-plane-functions) | Table | Explicitly submits asynchronous endpoint deprovisioning. |
| [`ai_model_catalog()`](#ai_model_catalog) | Table | Lists built-in models by provider and task, including defaults and known prices. |
| [`ai_decision_request_json(state, questions[, ...])`](#ai_decision_request_jsonstate-questions-) | Scalar | Previews a single decision request locally. |
| [`ai_model_prices()`](#ai_model_prices) | Table | Returns the built-in provider/model pricing catalog. |

## Pipeline results

Pass `return_result := true` to keep the normal SQL value and capture a
diagnostic on each failed row. This is a constant option. It works with
`ai_decide`, `ai_jev`, `ai_chat`, `ai_complete`, `ai_complete_json`, `ai_provider_call`,
`ai_extract_record`, `ai_embed`, `ai_similarity`, `ai_score`, `ai_rerank`,
`ai_classify`, `ai_classify_labels`, `ai_filter`, `ai_summarize`, `ai_sentiment`,
`ai_translate`, `ai_fix_grammar`, `ai_redact`, `ai_extract` and `ai_sql`.

The result is `STRUCT(value T, error VARCHAR, provider VARCHAR, model VARCHAR)`.
`T` is the function's normal return type, including lists and nested records.
Read `r.value.team` for a decision, `r.value[1]` for an embedding or
`r.value` for a boolean. Provider and model identify the requested route,
including an alias if used. They may be unavailable on configuration errors.

| Condition | How to select it | Meaning |
| --- | --- | --- |
| Skipped | `r IS NULL` | A required input was NULL. No request was made for this row. |
| Failed | `r.error IS NOT NULL` | Configuration, request or output validation failed. The value is NULL. |
| Succeeded | `r IS NOT NULL AND r.error IS NULL` | Use the typed value. False, zero and empty lists are valid results. |

Materialize once before projecting multiple fields or retrying failed rows.
Each model function is volatile. Repeating the expression can repeat charges.

```sql
CREATE TEMP TABLE triage AS
SELECT ticket_id, ai_decide(body, {
    team: MAP {'billing': 'Charges and refunds', 'support': 'Other requests'},
    refund: 'Is the customer asking for a refund?'
}, provider := 'openai', return_result := true) AS r
FROM support_tickets;

SELECT ticket_id, r.value.team, r.value.refund, r.model
FROM triage WHERE r IS NOT NULL AND r.error IS NULL;

SELECT ticket_id, r.provider, r.error FROM triage WHERE r.error IS NOT NULL;
```

This option overrides the session error policy. Choose either `return_result`
or a per-call `on_error` or `fail_on_error` option. Invalid SQL arguments
still fail at bind time. Interrupts and execution deadlines stop the query.
A failed packed request can affect multiple rows. Error messages may contain
provider output, so apply the same access controls as for source data.
Existing calls, including `ai_try_complete` and `ai_classify_result`, retain
their original return types.

## Save results in a table

#### `ai_enrich(source, ...)`

Description: Runs one AI task over a table and saves the results in another
table. Each run calls the model only for rows that are **new, changed or
failed**, so you can schedule the same statement and pay for each text once.

Example:

```sql
FROM ai_enrich('tickets', key := 'id', input := 'message',
               task := 'classify', labels := ['billing', 'support'],
               target := 'ticket_labels');

SELECT t.id, t.message, l.value AS team, l.error
FROM tickets t LEFT JOIN ticket_labels l USING (id);
```

Add `dry_run := true` to see the number of calls first. A dry run sends
nothing and creates nothing.

`task` is the name of a row function without `ai_`. Its second argument
becomes an option:

| Task | Extra option |
| --- | --- |
| `classify`, `classify_labels` | `labels` |
| `filter` | `predicate` |
| `extract` | `instruction` |
| `extract_record` | `response_schema` |
| `decide`, `jev` | `questions` |
| `translate` | `target_language` |
| `score` | `criteria` |
| `rerank`, `similarity` | `query` |
| `complete`, `complete_json` | `prompt`, optional. `{{input}}` marks where the row's text goes |
| `summarize`, `sentiment`, `fix_grammar`, `redact`, `embed`, `sql`, `provider_call` | none |

| Option | Default | Meaning |
| --- | --- | --- |
| `key` | required | Column that identifies a row, or a list such as `['tenant_id', 'id']`. It must be unique and not NULL |
| `input` | required | Column or SQL expression with the text, for example `'subject \|\| chr(10) \|\| body'` |
| `task` | required | See the table above |
| `target` | required | Table for the results. It is created on the first run, also when the source is empty |
| `dry_run` | `false` | Report the work without doing it |
| `refresh` | `false` | Send rows again whose prompt, model, endpoint or options changed |
| `max_calls` | `10000` | Stop with an error before sending anything if the run needs more calls |
| `max_rows` | all | Handle at most this many rows in this run. New rows go before failed ones |
| `max_attempts` | `3` | Skip a row after it failed this often with the same text and options |
| `version` | none | Any text. Change it to mark all saved results as outdated |
| `background` | `false` | Return at once and [send the calls in the background](#ai_enrich_jobs) |

Every other [named option](#named-options) of the row function works too, such
as `model`, `secret`, `temperature` or `label_descriptions`. `on_error` does
not apply, because errors are saved per row.

The target table has the key columns and:

| Column | Type | Meaning |
| --- | --- | --- |
| `value` | The function's own type | The result. After a failed update it is still the previous result |
| `error` | `VARCHAR` | NULL when `value` is up to date |
| `provider`, `model` | `VARCHAR` | What produced the result |
| `input_hash`, `config_hash` | `VARCHAR` | Used to find changed rows |
| `failed_attempts` | `INTEGER` | Failures with the current text and options |
| `updated_at` | `TIMESTAMPTZ` | Last attempt |

The statement returns one row:

| Column | Meaning |
| --- | --- |
| `status` | `done`, `partial` when another run has work to do, or `dry run` |
| `source_rows`, `skipped` | Rows in the source, and rows whose text is NULL, empty or only white space |
| `up_to_date` | Rows that already had a current result |
| `outdated` | Rows saved with other options. Pass `refresh := true` to send them |
| `gave_up` | Rows that reached `max_attempts` |
| `pending`, `calls`, `reused` | Rows to handle, distinct texts to send, and rows that share an answer |
| `succeeded`, `failed`, `remaining` | What this run saved, and what it did not get to |
| `text_tokens_estimate`, `text_cost_usd_estimate` | Estimate for the text of the rows only. Prompts, schemas and output cost extra |
| `target`, `task`, `provider`, `model`, `first_error`, `elapsed_ms` | Details of the run |

Good to know:

- **Identical texts are sent once**, also when the answer was saved by an
  earlier run.
- **A changed prompt, model, endpoint or option is an error**, not a silent
  new bill.
  Pass `refresh := true` to accept it. Timeouts, retries, tags and other
  transport options do not count as a change.
- **Results are saved every few seconds** while the run continues. After a
  crash, an interrupt or an outage, run the statement again. It repeats only
  the calls whose answers were not saved yet.
- **A run stops when a whole batch fails**, for example because of a wrong
  key. A wrong key, a missing model, rate limits and outages never count
  towards `max_attempts`.
- **Two runs on one target wait for each other** within a DuckDB process.
  Between processes, for example with DuckLake, schedule one writer.
- It needs autocommit, and cannot read temporary tables. Session variables work
  in `input` and in views.
- Rows deleted from the source stay in the target. Remove them with
  `DELETE FROM ticket_labels WHERE id NOT IN (SELECT id FROM tickets);`.
- With `eval`, the evaluation picks the model. A new winner does not resend
  saved rows. Change `version` if you want that.
- With `task := 'sql'`, saved SQL stays as it is when your tables change.
  After you rename or drop a column, change `version` and pass
  `refresh := true` to write the SQL again.
- Requests run 16 at a time for hosted providers and 8 for local servers. Set
  `max_concurrent_requests` to change that.
- For OpenAI's cheaper asynchronous API, use [OpenAI Batch](#asynchronous-openai-batches).

#### `ai_enrich_jobs()`

Description: Lists the runs of `ai_enrich` that were started with
`background := true`, with their progress. Such a run is a job of the database.
It goes on when the connection that started it closes, for example the client of
a [Quack server](quack-server.md#run-long-jobs-in-the-background). Available in
the release after 0.13.1.

Example:

```sql
FROM ai_enrich('tickets', key := 'id', input := 'message',
               task := 'classify', labels := ['billing', 'support'],
               target := 'ticket_labels', background := true);

SELECT job_id, status, finished_calls, calls, error FROM ai_enrich_jobs();
```

The first statement checks the request, counts the calls and creates the table. A
mistake in the request is an error there. The statement then returns the row of the
job, and the calls start.

Result shape: one row per job, oldest first. `ai_enrich` with `background := true`
and `ai_enrich_cancel` return the same columns.

| Column | Meaning |
| --- | --- |
| `job_id` | ID for `ai_enrich_cancel` |
| `status` | `running`, `done`, `partial` when another run has work to do, `failed` or `cancelled` |
| `target`, `task`, `provider`, `model` | What the job does |
| `calls`, `finished_calls` | Distinct texts to send, and how many are answered |
| `succeeded`, `failed`, `remaining` | Rows saved so far, and rows that the job did not get to |
| `first_error` | First error of a row |
| `error` | Why the job failed |
| `tenant` | [Locked tenant](#pragma-ai_lock_tenant) of the connection that started the job |
| `started_at`, `finished_at` | `TIMESTAMPTZ`. `finished_at` is NULL while the job runs |

Good to know:

- **A job ends with the last connection to the database.** It then saves the answers
  it has. Run the statement again to continue. In a script, wait until no job has
  the status `running` before you close DuckDB.
- **Only one run can write to a target.** A second job for the same target is an
  error. A statement without `background` waits for the job.
- The job keeps the settings, session variables and search path that the connection
  had at the start.
- **`max_execution_time` limits only the start of a job.** To limit its cost, use
  `max_calls`, `max_rows`, the [limits per
  query](runtime-behavior.md#limit-requests-per-query) or a budget per
  [tenant](#ai_tenants).
- Up to 64 jobs run at the same time, and up to 64 for each locked tenant. The list
  is in memory. It keeps the last 1,000 jobs that ended, until the database closes.
- A connection with a locked tenant sees and cancels only the jobs of that tenant.

#### `ai_enrich_cancel(job_id)`

Description: Stops a job, waits until it has saved the answers that it already has,
and returns its row. Requests that were still open are dropped. Run the `ai_enrich`
statement again to continue. Available in the release after 0.13.1.

Example:

```sql
CALL ai_enrich_cancel('3f0c4c4e-6f1c-4f43-8a43-6a4f3f1f0b5e');
```

Result shape: the columns of [`ai_enrich_jobs()`](#ai_enrich_jobs). A job that has
already ended stays as it is.

## Native provider JSON

`ai_provider_call(request_json, provider := ..., secret := ..., api := 'chat',
base_url := ...)` returns a `VARCHAR` containing the full provider JSON response.
It uses existing secret/environment resolution, retries, timeouts, response-size
limits, host allowlists and opt-in caching. It never executes tools.

The body must be a JSON object with a non-empty `model`. Put generation options,
tools, conversation history and reasoning state in that body. Do not also pass
SQL model, temperature, token-limit, system or response-format options. Duplicate
top-level fields and credential fields are rejected. Credentials belong in
DuckDB secrets or environment variables.

`api` accepts `chat`, `messages`, `responses`, `embeddings`, `rerank`, `fim` and
`decisions`. Use `decisions` with OpenAI, Gemini, Perplexity or Cloudflare for native
schemas, such as Perplexity `locate` questions or Cloudflare Clairic `fields`.
Cloudflare returns its inner `result` object after the success check.
For non-chat APIs, set `base_url` (or secret BASE_URL) to the **complete endpoint**;
no path is appended. This supports regional and workspace-specific endpoints.
TypeSafe Jev uses its native `/systemone` endpoint automatically with
`provider := 'typesafe'` (alias `jev`), without an `api` override. Its body contains
`model`, `state`, and `questions`, and its response preserves `answers` and usage.
See the [Jev cookbook](cookbooks/jev-decisions.md) for several decisions in one call.

The service determines which models support each API. The extension does not
convert protocols or supply capabilities a provider does not offer.

```sql
SELECT ai_provider_call(
  '{"model":"hy4-preview","input":"Explain vector search.","max_output_tokens":512}',
  provider := 'hunyuan', api := 'responses',
  base_url := 'https://tokenhub-intl.tencentcloudmaas.com/v1/responses'
);
```

Result shape: the complete non-streaming JSON object, including tool calls,
reasoning, usage and finish/status fields. Refused, truncated and tool-only
responses remain inspectable; callers must check those fields. HTTP errors and
top-level error objects raise errors. `fail_on_error := false` returns NULL.

Requests with `"stream":true` buffer SSE and return
`{"events":[...provider event objects...]}` after completion. SQL rows are not
delivered incrementally. Missing terminators, invalid event JSON and error events
fail. Token usage for streaming remains in the event objects and may be absent
from summary usage counters. Native embedding/rerank results retain provider
indices; native calls do not automatically batch or reorder them. Use `ai_embed`
for the existing automatic embedding batching behavior.

For tool round trips, supply definitions and message history, extract returned
tool calls, perform approved work in the caller, and send tool results with the
original call IDs and reasoning/signature fields. Raw JSON is preserved, including
large integer values. No tool is executed by this extension.

Plain completion functions additionally accept `request_options := '{...}'` for
provider-native fields such as `thinking`, `enable_thinking`, `reasoning_effort`,
`preserve_thinking` and `top_p`. Overrides of extension-owned model/input, stream,
temperature, token-limit, response-format and cache fields are rejected.

```sql
SELECT ai_complete('Explain the proof.', provider := 'deepseek',
  request_options := '{"thinking":{"type":"enabled"},"reasoning_effort":"high"}');
```

Use `ai_provider_call` for tools and reasoning-only responses. `ai_complete`
continues to return final text. See [native APIs for reasoning providers](provider-guides.md#native-apis-for-reasoning-providers).

## Completion functions

#### `ai_decision_plan(state, questions[, ...])`

Plans a cold run of `ai_decide` without calling a model, populating a cache
or writing usage events. Use the same input order, model, questions, profile,
`pack_rows`, `batch_size`, `max_request_bytes` and `cache` as the real query.

```sql
WITH plan AS MATERIALIZED (
    SELECT ai_decision_plan(body, {urgent: 'Is the customer blocked?'},
               provider := 'openai', pack_rows := true, batch_size := 8,
               cache := true) AS p
    FROM support_tickets
)
SELECT countif(p.starts_request) AS requests, sum(p.request_rows) AS records,
       countif(p.duplicate) AS duplicates, count(p.error) AS rejected,
       sum(p.estimated_input_tokens) AS tokens,
       countif(p.starts_request AND p.estimated_cost_usd IS NULL) AS unpriced,
       sum(p.estimated_cost_usd) AS known_usd
FROM plan;
```

Returns `STRUCT(provider VARCHAR, model VARCHAR, starts_request BOOLEAN,
duplicate BOOLEAN, request_rows UBIGINT, request_bytes UBIGINT,
estimated_input_tokens BIGINT, estimated_cost_usd DOUBLE, error VARCHAR)`.
Only the first row in a request carries totals. Other rows have zero sizes
and NULL cost. A NULL input returns NULL. Rejected rows have an error and
do not start a request. The planner uses the serialized body, roughly one
token per four bytes, and any profile multiplier. An explicit input rate
takes precedence over the catalog. Unknown prices are NULL.

Request counts depend on DuckDB chunk boundaries. Network retries, warm
cache entries and provider-side tokenization can change actual counts and
charges. This estimate covers input only and does not enforce a budget.
See [compare batch sizes](cookbooks/batch-planning.md).

#### `ai_decision_request_json(state, questions[, ...])`

Constructs the single-row request body for `ai_decide` without a key, HTTP
request or usage event. Use the same questions, profile, model, provider and
byte limit as the real call. The preview contains the input text. TypeSafe
uses the first row's answer keys here and may pack multiple rows at execution.

```sql
SELECT ai_decision_request_json(
    'I was charged twice.', {refund: 'Does the customer want a refund?'},
    provider := 'openai'
);
```

Returns `VARCHAR` containing the provider JSON, or NULL for a NULL input.
The preview checks the request shape, not whether an account has access.

#### `ai_decide(state, questions[, ...])`

For a single yes/no question, [auto routing](#evaluations-and-auto-routing)
can select a qualified decision model and return its probability.

Description: Answers named, typed questions about each row with a decision
model and returns a typed `STRUCT`. Decision models return probabilities over
answers you define instead of generating text, so the result needs no parsing.
One call can ask several questions, which replaces separate `ai_classify`,
`ai_filter` and `ai_score` calls on the same text. The same SQL works with
every supported provider:

| Provider | Models | Endpoint | Credentials |
| --- | --- | --- | --- |
| `openai` | `gpt-6-luna` | `/v1/decisions` | `OPENAI_API_KEY` |
| `gemini` | `gemini-decision-1` (default), `gemini-decision-2` | `/v1beta/decisions` | `GEMINI_API_KEY` |
| `typesafe` (alias `jev`) | `jev-latest` (default), `jev-preview`, `jev-1.16.0`, `jev-1.14.0`, `jev-1.13.0` | `/v1/systemone` | `TYPESAFE_API_KEY` |
| `cloudflare` | `clef` (default), `clef-2`, `clef-omni`, `clef-flash` | Workers AI `/ai/run/@cf/cloudflare/<model>` | `CLOUDFLARE_API_KEY` and `CLOUDFLARE_ACCOUNT_ID` |
| `perplexity` | `pplx-decider-v1.1-27b` (default), `pplx-decider-v1.3`, `pplx-decider-flash-v1.3`, `guardian-1-decider` for security questions | `/v1/decisions` | `PERPLEXITY_API_KEY` |
| `ollama` | `nimble` (default), `nimble-v3`, `d3`, `tev1` and others | local `/v1/systemone` (Ollama 0.35 or later) | none |
| `systemone` | any; `model` is required | `<base_url>/v1/systemone` | optional `SYSTEMONE_API_KEY` |

Use `SELECT * FROM ai_model_catalog() WHERE task = 'decision'` for the
built-in list. [OpenAI Decisions](https://developers.openai.com/api/docs/guides/decisions)
accepts up to 400 questions and requires at least two choices. An OpenAI refusal
fails the row, preserving the all-or-nothing contract for its typed answers.
Use `ai_provider_call` if you need to inspect partial answers.
[Gemini Decision 1 and 2](https://aistudio.google.com/docs/decisions-api) support
up to 1,000 questions with 2 to 255 options per choice. This typed interface
uses text inputs and 2 to 10 score levels across providers. Tune your thresholds
again when you change to `gemini-decision-2`: it uses the full range from 0 to 1
for yes/no questions and computes the confidence of a score in another way.

Example:

```sql
SELECT ticket_id, d.team, d.team_confidence, d.severity, d.urgent
FROM (
    SELECT ticket_id,
           ai_decide(body, {
               team: MAP {'billing': 'Payments and refunds', 'technical': 'Errors and outages'},
               severity: ['Routine', 'Degraded', 'Blocked'],
               urgent: MAP {'true': 'Needs action now', 'false': 'Can wait'},
               refund: {instructions: 'Is the customer asking for money back?',
                        criteria: MAP {'true': 'Asks for a refund', 'false': 'Does not'}}
           }, provider := 'cloudflare', model := 'clef-flash') AS d
    FROM support_tickets
);
```

Result shape:

```text
STRUCT(team VARCHAR, team_confidence DOUBLE, severity DOUBLE, severity_confidence DOUBLE,
       urgent DOUBLE, refund DOUBLE)
```

Each field of `questions` is one question, and the field name becomes the
result field name. Its value selects the question type:

| Value | Question | Result fields |
| --- | --- | --- |
| `'Is a refund requested?'` | Yes/no question in plain language | `<field> DOUBLE`, the probability of yes |
| `MAP {'label': 'description', ...}` | Choice among 1 to 255 labels | `<field> VARCHAR`, the chosen label, and `<field>_confidence DOUBLE` |
| `['lowest level', ..., 'highest level']` | Score over 2 to 10 ordered levels | `<field> DOUBLE`, the level index from 0 to levels minus 1, and `<field>_confidence DOUBLE` |
| `MAP {'true': 'yes criterion', 'false': 'no criterion'}` | Yes/no question (TypeSafe calls it a Noul) | `<field> DOUBLE`, the probability of yes |
| `{instructions: '...', criteria: <one of the above>}` | Any of the above with its own instruction | as above |

Rules:

- Questions must be constant, so the result type is known when the query is
  planned. Map keys, descriptions and list entries must be non-null strings.
- A map with exactly the lowercase keys `true` and `false` is a yes/no
  question. Other maps are choices.
- The descriptions define the task. Field names are SQL names and are not sent
  as instructions; use `{instructions, criteria}` to add one.
- Field names, including the generated `_confidence` names, must be unique
  ignoring ASCII case.
- Confidence is NULL when the provider omits it. NULL input returns a NULL
  struct without a request.
- Providers enforce their own limits. For example, Ollama accepts at most 26
  options or levels and 64 questions per request.

Model and endpoint: the provider comes from `provider := ...`, a
`secret`/`profile`, or `duckdb_ai_provider`. The session settings
`duckdb_ai_model` and `duckdb_ai_base_url` name chat models and endpoints, so
`ai_decide` ignores them, and it also ignores the `MODEL` of a chat provider's
secret (for example an Ollama secret that names `qwen3.8:27b`). The model
comes from, in order:

1. `model := ...` or a `profile`.
2. `<PROVIDER>_DECISION_MODEL`, for example `OLLAMA_DECISION_MODEL`,
   `CLOUDFLARE_DECISION_MODEL`, `PERPLEXITY_DECISION_MODEL` or
   `TYPESAFE_DECISION_MODEL`.
3. For TypeSafe, `TYPESAFE_MODEL` or the `MODEL` of a TypeSafe secret. For
   systemone, `SYSTEMONE_MODEL` or the `MODEL` of a systemone secret.
4. The provider default in the table above.

TypeSafe packs up to 32 rows per request using per-question records.
Other providers receive one non-NULL input at a time by default. With
`pack_rows := true`, the extension places records in a shared JSON object
and targets each question at a specific record. A provider sees all the
records together. **Keep packing off for unrelated tenants, untrusted inputs
and tasks that require independent answers.** Evaluate quality against
`batch_size := 1` before using larger batches.

Packed requests use at most 400 questions on OpenAI, 1,000 on Gemini and a
conservative 64 on other non-Jev routes. Each row consumes one slot per question.
The serialized byte cap includes JSON escaping. A profile can lower the
row, token and byte limits further. Inputs are never truncated. A row
that cannot fit alone fails, or follows the configured error policy.

With `cache := true`, repeated text within one DuckDB vector shares the
first occurrence's answer or error. Cross-query reuse requires an identical
request including the other records in its batch. Use independent requests
if input order changes often. For TypeSafe, use `batch_size := 1` for this.

Errors: invalid choices, scores, probabilities and missing answers fail the
affected request. With `on_error := 'null'`, every row in that request is
NULL. To keep the reason, use [pipeline results](#pipeline-results).
Retries repeat the whole request.

| Option | Default | Behavior |
| --- | --- | --- |
| `provider`, `profile`, `secret` | Session provider | Select the decision provider and credentials. |
| `model` | See above | Pin a model version to keep results stable. |
| `base_url` | Provider default | Endpoint override; required for `systemone`. |
| `return_result` | `false` | Keep typed answers in `r.value` and read failures in `r.error`. |
| `include_probabilities` | `false` | Add a `<field>_probabilities MAP(VARCHAR, DOUBLE)` per choice and score. |
| `pack_rows` | `false` | Allow non-Jev providers to evaluate multiple rows together. Jev keeps its existing batching behavior. |
| `batch_size` | `32` | Maximum rows per packed request, from 1 to 32. Set 1 for independent evaluation. |
| `max_request_bytes` | `48000` | Request body cap, from 1024 to 1000000. |
| `on_error` | `fail` | `fail` stops the query, `null` returns NULL for affected rows. |

With `include_probabilities := true`, use `d.team_probabilities['billing']`
or `d.severity_probabilities['1']`. Choice keys are the original labels.
Score keys are zero-based level indexes as strings. A missing distribution
returns NULL. A malformed distribution fails the request. A yes/no answer
is already a probability. Provider confidence may differ from the winning
probability. Re-evaluate thresholds on labeled rows when switching models.

The [named options](#named-options) of embeddings for timeouts, retries, limits,
tenants, caching, prices and usage logs work here too. Up to 0.13.1, set `tenant`,
`deadline_ms`, `log_tags` and prices for the session instead. Options that need a
prompt or an output, such as `temperature`, and `fallback` are rejected. Decisions are
charged by their input, so `input_token_price_per_million` is enough for a cost estimate.
`ai_usage()` records one `ai_decide` event per request, so a TypeSafe batch of 32 rows is
one event.

Save results with `CREATE TABLE ... AS SELECT ...` before reading several
fields or exporting them. See [typed decisions](cookbooks/jev-decisions.md)
for a table-to-Parquet workflow and
[route rows by decision confidence](cookbooks/decision-routing.md) for
thresholds and fallbacks. Use `ai_provider_call` for the native response.

#### `ai_jev(text, questions[, ...])`

Description: `ai_jev(text, questions, ...)` is
`ai_decide(text, questions, provider := 'typesafe', ...)`. It does not accept
the `{instructions, criteria}` form or the `provider`, `profile` and
`secret_name` options or the plain-language yes/no shorthand. Existing queries keep working unchanged, and
`ai_usage()` records its events as `ai_jev`.

Example:

```sql
SELECT ai_jev('Production imports are blocked.', {
    team: MAP {'technical': 'Bugs and outages', 'other': 'Other issues'},
    severity: ['Routine', 'Degraded', 'Blocked'],
    urgent: MAP {'true': 'Needs immediate action', 'false': 'Can wait'}
}, model := 'jev-1.13.0', batch_size := 32) AS decision;
```

Result shape:

```text
STRUCT(team VARCHAR, team_confidence DOUBLE,
       severity DOUBLE, severity_confidence DOUBLE, urgent DOUBLE)
```

#### `ai_complete(prompt[, model[, provider]])`

Use [automatic model selection](#evaluations-and-auto-routing) with
`model := 'auto', eval := 'triage'` to apply the tested template and model.

Description: Calls a configured completion provider and returns the completion
text as `VARCHAR`. Reasoning that a server puts in front of the answer, such as a
`<think>...</think>` block, is removed.

Example:

```sql
SELECT ai_complete(
    'Write one sentence about DuckDB.',
    provider := 'openai',
    model := 'gpt-5.6-luna'
);
```

Result: `VARCHAR`

#### `ai_chat(messages[, model[, provider]])`

Description: Answers a conversation. `messages` is a list of STRUCT values with
the fields `role` and `content`, in order. Each turn is sent with its own role,
so text that a user writes cannot pass as an answer of the assistant. Other
fields are ignored. Available from 0.13.0.

Example:

```sql
SELECT conversation_id,
       ai_chat(list({role: role, content: content} ORDER BY turn),
               system_prompt := 'You help customers. Be brief.') AS answer
FROM messages
GROUP BY conversation_id;
```

- The roles are `user`, `assistant` and `system`. `developer` is the same as
  `system`.
- The last message must come from the user.
- System messages are allowed only before the first turn, after `system_prompt`.
  A system message in the middle is an error, because stored user data must not
  become an instruction.
- Messages with an empty or NULL `content` are left out. A NULL list returns NULL.
- `messages` can also be the same list as JSON text or JSON.
- With `prompt_cache := true`, Anthropic also caches the conversation up to the
  newest turn. OpenAI caches it without a setting.

All [completion options](#named-options) apply, such as `return_result`,
`fallback` and `deadline_ms`. The [chatbot guide](cookbooks/customer-chat.md)
shows history, search and limits per customer.

Result: `VARCHAR`

#### `ai_chat_stream(messages, ...)`

Description: Answers one conversation and returns the text in pieces while the
model writes it. Use it when your application shows the text to a person.
Everywhere else, use `ai_chat`. Available from 0.13.0.

Example:

```sql
SELECT delta FROM ai_chat_stream(
    [{role: 'user', content: 'Where is my order?'}],
    system_prompt := 'You help customers.'
);
```

`messages` is the same as for `ai_chat`, but must be a constant, a query
parameter or `getvariable('name')`. A NULL list returns no rows. The function
accepts the completion options without `return_result`.

| Column | Type | Description |
| --- | --- | --- |
| `delta_index` | `BIGINT` | Position of the piece, from 0. |
| `delta` | `VARCHAR` | The next piece of text. Join all pieces to get the answer. |
| `error` | `VARCHAR` | With `on_error := 'capture'` or `'null'`: why the answer stopped, in the last row. |
| `provider`, `model` | `VARCHAR` | The model that answers. |

- Whether a person sees the pieces early depends on the client. In Python, read
  with `fetchone()`. Clients that use `duckdb_fetch_chunk` of the C API need
  `SET streaming_buffer_size = '1 byte'`. The DuckDB shell and a
  [Quack server](quack-server.md) return all pieces at the end. Use
  [`ai_chat_start`](#ai_chat_startmessages-) there.
- `WHERE`, `ORDER BY`, joins and aggregates also collect the pieces.
- Closing the result stops the request. The provider can still charge for it.
- Retries and `fallback` work until the first piece. Text that was shown is not
  sent again.
- An answer can end with an error after many pieces, for example when it reaches
  `max_tokens`. Handle the error of the query as well as the rows.
- An answer from the response cache arrives as one piece.

#### `ai_chat_start(messages, ...)`

Description: Starts the answer of one conversation and returns its ID at once. The
database writes the answer in the background, and [`ai_chat_read`](#ai_chat_readchat_id-)
returns the text, one statement for each part. Use it instead of `ai_chat_stream`
where the rows of one statement arrive together, such as on a [Quack
server](quack-server.md#show-an-answer-while-it-is-written). Available in the release
after 0.13.1.

Example:

```sql
FROM ai_chat_start(
    [{role: 'user', content: 'Where is my order?'}],
    system_prompt := 'You help customers.'
);
```

Result shape: one row with `chat_id VARCHAR`. The arguments are those of
`ai_chat_stream`.

- An invalid conversation or option is an error of this function. What goes wrong
  later, such as a wrong key, is an error of `ai_chat_read`.
- **An answer that nobody reads for 60 seconds is stopped**, so that a user who left
  does not cost more.
- The answer does not need the connection that started it. Any connection can read it
  with the ID. When a [tenant is locked](#pragma-ai_lock_tenant), only connections of
  that tenant can.
- Up to 256 answers can be open at the same time, and up to 256 for each locked tenant.

#### `ai_chat_read(chat_id, ...)`

Description: Returns the text of an answer that `ai_chat_start` began. It waits until
there is new text, or for about 10 seconds. Available in the release after 0.13.1.

Example:

```sql
SELECT text, position, finished FROM ai_chat_read('5f0c4c4e6f1c4f438a436a4f3f1f0b5e', position := 0);
```

Pass the `position` of the last row to get the text after it. Repeat until `finished`
is true. Without `position`, the row has the whole text so far.

| Column | Type | Description |
| --- | --- | --- |
| `text` | `VARCHAR` | The new text. An empty string when there is none yet. |
| `position` | `BIGINT` | Where the next read starts. |
| `finished` | `BOOLEAN` | Whether the answer is complete. |
| `error` | `VARCHAR` | With `on_error := 'capture'` or `'null'`: why the answer stopped. |
| `provider`, `model` | `VARCHAR` | The model that answers. NULL before the first text. |

- When the request fails, the function first returns the text that it has. The next
  read is an error.
- Reads that wait do not take threads from other queries.
- With `max_execution_time`, a read waits for at most half of that time. It then returns
  an empty text, so the client can read again.
- An answer stays in memory for 10 minutes after the last read, so a client can read
  a part again after a lost connection.

#### `ai_chat_cancel(chat_id)`

Description: Stops an answer, for example when the user presses a stop button, and
returns the whole text so far. The provider can still charge for the request.
Available in the release after 0.13.1.

Example:

```sql
CALL ai_chat_cancel('5f0c4c4e6f1c4f438a436a4f3f1f0b5e');
```

Result shape: the columns of [`ai_chat_read`](#ai_chat_readchat_id-), with `finished`
true. An answer that already ended stays as it is.

#### `ai_try_complete(prompt[, model[, provider]])`

Description: Calls a configured completion provider and returns a
`STRUCT(response VARCHAR, error VARCHAR)`. Successful rows have `error = NULL`;
failed rows have `response = NULL` and the provider or validation error text.
Use this for batch enrichment when one bad row should be written to a rejected
rows table instead of failing the whole query.

Example:

```sql
WITH attempts AS (
    SELECT id, ai_try_complete(prompt, provider := 'openai') AS result
    FROM prompts
)
SELECT id, result.response
FROM attempts
WHERE result.error IS NULL;
```

Result: `STRUCT(response VARCHAR, error VARCHAR)`

#### `ai_complete_json(prompt[, model[, provider]])`

Description: Calls a completion provider, asks for JSON-only output, and
validates that the returned text is a top-level JSON object or array. If
`response_schema` or `json_schema` is supplied, the output is also validated
against the supported JSON Schema subset. Local JSON Pointer references such
as `#/$defs/Address` enforce the referenced constraints, together with sibling
constraints. Encountered unresolved or external references fail validation.
Non-progressing reference cycles and more than 128 active references also fail;
nullable unions keep accepting JSON null. References do not fetch remote schemas.

The JSON can be in a code fence or between sentences. Mistakes that leave no
doubt about the value are corrected: a backslash before punctuation, as in
`first\_name`, a line break inside a string, a comma after the last entry and
comments. Any other reply that is not valid JSON is an error.

Example:

```sql
SELECT ai_complete_json(
    'Extract a compact company profile for DuckDB.',
    provider := 'openai',
    response_schema := '{"type":"object","properties":{"name":{"type":"string"}},"required":["name"]}'
);
```

Result: `VARCHAR` containing valid JSON

#### `ai_complete_record(prompt, response_schema[, model[, provider]])`

Description: Table function that calls a completion provider, validates the JSON
response against `response_schema`, and projects top-level schema properties as
typed DuckDB columns.

Schema `integer` fields project as `BIGINT` without rounding through `DOUBLE`.
Values outside the signed 64-bit range fail projection. With
`fail_on_error := false`, a failed table result contains null columns.
Reference paths that include array indices retain their existing projection
types, including the `VARCHAR` fallback when no explicit type is supplied.
Local validation still enforces the referenced constraints.

Example:

```sql
SELECT *
FROM ai_complete_record(
    'Extract a compact company profile for DuckDB.',
    '{"type":"object","properties":{"name":{"type":"string"},"score":{"type":"number"}},"required":["name"]}',
    provider := 'openai'
);
```

Result: one row with columns derived from `response_schema`

#### `ai_extract_record(text, response_schema[, model[, provider]])`

Description: Scalar function that calls a completion provider for each input row
and returns a typed `STRUCT` projected from the top-level object properties in
`response_schema`. The schema must be constant so DuckDB can bind the return
type. Fields follow the order of the schema properties. Local `$ref`/`$defs`
are followed and an `anyOf`/`oneOf` with one non-null branch maps like that
branch, so pydantic-generated schemas work. A property with several types
becomes `VARCHAR`. JSON inside a code fence or after a sentence is accepted, with
the [same corrections](#ai_complete_jsonprompt-model-provider) as in `ai_complete_json()`.
References with array indices retain their existing projection types while
their constraints are validated.

Integer fields preserve exact `BIGINT` values. Schema or projection failures
follow `on_error`/`fail_on_error`; with `fail_on_error := false`, the entire
record is `NULL`.

Example:

```sql
SELECT
    ticket_id,
    extracted.product_area,
    extracted.urgency_score
FROM (
    SELECT
        ticket_id,
        ai_extract_record(
            subject || ': ' || body,
            '{
              "type": "object",
              "properties": {
                "product_area": {"type": "string"},
                "urgency_score": {"type": "integer"}
              },
              "required": ["product_area", "urgency_score"]
            }'
        ) AS extracted
    FROM support_tickets
);
```

Result: one `STRUCT` value whose fields are derived from `response_schema`

#### `ai_completion_request_json(prompt[, model[, provider]])`

Description: Builds the provider completion request body and returns it without
making a network call. Use this for deterministic tests and provider debugging.

Example:

```sql
SELECT ai_completion_request_json(
    'Summarize this text.',
    provider := 'openai',
    model := 'gpt-5.6-luna',
    max_tokens := 200
);
```

Result: `VARCHAR` containing provider request JSON

## Embedding functions

#### `ai_embed(text[, model[, provider]])`

Description: Calls an embedding provider and returns a DuckDB list of doubles.
A model or provider column can vary by row. Inputs with matching options
are packed together, and each vector is returned to its original row.
With `on_error := 'null'`, a local input-limit violation affects that input
only. A failed provider request affects the inputs in that request. See
[embedding request packing](runtime-behavior.md#embedding-request-packing).

Example:

```sql
SELECT ai_embed(
    'DuckDB is an analytical database.',
    provider := 'openai',
    model := 'text-embedding-3-small'
);
```

Result: `DOUBLE[]`

`list_cosine_similarity` works on the result directly. DuckDB's `array_*`
distance functions and the VSS extension need a fixed-size array, so cast
first, for example `ai_embed(body)::FLOAT[1536]` for a 1536-dimension model.

#### `ai_embedding_request_json(text[, model[, provider]])`

Description: Builds the provider embedding request body and returns it without
making a network call.

Example:

```sql
SELECT ai_embedding_request_json(
    'DuckDB vector smoke',
    provider := 'openai',
    model := 'text-embedding-3-small'
);
```

Result: `VARCHAR` containing provider request JSON

#### `ai_similarity(left_text, right_text[, model[, provider]])`

Description: Embeds both input strings with the same provider/model and returns
cosine similarity in `[-1, 1]`. Norms are scaled to support finite coordinates
with very large or small magnitudes. Zero-norm vectors are rejected;
`fail_on_error := false` returns `NULL` for those failures. With
`on_error := 'null'`, pairs that use a failed embedding return `NULL`.
Pairs with two successful embeddings still receive scores. For embeddings that
you already have, use `list_cosine_similarity(a, b)`, or
`array_cosine_similarity(a, b)` for arrays such as `FLOAT[1536]`.

Example:

```sql
SELECT ai_similarity(
    'DuckDB analytics',
    'analytical SQL database',
    provider := 'openai',
    model := 'text-embedding-3-small'
);
```

Result: `DOUBLE`

#### `ai_rerank(query, candidate[, model[, provider]])`

Description: Uses a completion model to score how relevant `candidate` is for
`query`. The reply must contain one decimal score from `0` to `1`. A
`Score:` label, markdown, a trailing explanation, a `{"score": ...}` object or a
sentence such as `I would rate the relevance as 0.8.` are accepted; other
replies raise an error or follow `on_error`.
Use it when you want LLM-based reranking over a short candidate set; use
`ai_similarity` for embedding-based semantic comparison at larger scale.

Example:

```sql
SELECT *
FROM documents
ORDER BY ai_rerank('analytics database', title || chr(10) || body) DESC
LIMIT 10;
```

Result: `DOUBLE`

#### `ai_score(input, criteria[, model[, provider]])`

Description: Uses a completion model with a strict JSON Schema containing one
numeric `score` to evaluate how well `input` satisfies `criteria`. Values
outside the inclusive `[0, 1]` range and malformed responses are rejected.

Example:

```sql
SELECT ai_score(
    ticket_body,
    'contains a reproducible production-impacting database issue'
) AS escalation_score
FROM support_tickets;
```

Result: `DOUBLE`

## Task wrappers

#### `ai_summarize(text[, model[, provider]])`

Description: Summarizes text and returns only the summary.

Example:

```sql
SELECT ai_summarize('DuckDB is an analytical database built for fast local queries.');
```

Result: `VARCHAR`

#### `ai_sentiment(text[, model[, provider]])`

Description: Convenience wrapper for `ai_classify(text, 'positive, neutral, negative')`.
It always returns `positive`, `neutral` or `negative`; any other reply raises an
error or follows `on_error`.

Example:

```sql
SELECT ai_sentiment('The import finished quickly and the query is fast.');
```

Result: `VARCHAR`

#### `ai_fix_grammar(text[, model[, provider]])`

Description: Fixes grammar, spelling, and punctuation while preserving meaning.

Example:

```sql
SELECT ai_fix_grammar('duckdb are fast');
```

Result: `VARCHAR`

#### `ai_redact(text[, model[, provider]])`

Description: Masks direct personal data, credentials, secrets, and payment
identifiers. With provider `openai_privacy_filter`, sends the raw input text to
a local or cloud-hosted OpenAI Privacy Filter service instead of wrapping it in a
chat prompt.

Example:

```sql
SELECT ai_redact('email alice@example.com');

SELECT ai_redact(
    'email alice@example.com token fake-token',
    provider := 'openai_privacy_filter',
    base_url := 'http://localhost:8080'
);
```

Result: `VARCHAR`

#### `ai_translate(text, target_language[, model[, provider]])`

Description: Translates text to `target_language` while preserving meaning and
formatting.

Example:

```sql
SELECT ai_translate('hello', 'Dutch');
```

Result: `VARCHAR`

#### `ai_classify(text, labels[, model[, provider]])`

Description: Classifies text into exactly one label from `labels`. `labels` can
be a list or fixed-size array (`['billing', 'support']`, also per row from a
column), a comma-separated string, a JSON array, the text of a list
(`'[billing, support]'`, as in a CSV file), or a constant
`MAP {'label': 'description', ...}` whose descriptions are added to the prompt.
Numbers and booleans in a JSON array count as their text, such as the ratings
`[1, 2, 3]`. Use a list when labels may contain commas. Use constant
`label_descriptions :=`, `instructions :=`, and `examples :=` to add label
semantics, global rules, and few-shot examples without changing the return
type. Labels must be non-empty, non-NULL and unique ignoring case; an invalid
label set fails (or returns NULL with `on_error := 'null'`) before any request
is sent. The returned value is validated against the configured set and
canonicalized to its original spelling. Replies that wrap the label in
markdown, quotes or JSON, put it after a `Label:` prefix or an introduction, or
follow it with punctuation or an explanation still match. When a reply answers
for each label, as in `billing: no` and `support: yes`, the one with "yes" is
returned. Labels can be in any language: `Жалоба` matches the label `жалоба`, and
`类别：投诉。` matches `投诉`. A reply that names no label, or only says which label
does not apply, raises an error or follows `on_error`.

With `provider := 'typesafe'` (alias `jev`), this sends a native Jev Choice
question rather than generating a label as text. Jev accepts at most 255 options.
To answer several questions about the same text in one call and get a
confidence per label, use [`ai_decide`](#ai_decidestate-questions-) with a
decision-model provider. Use `ai_provider_call` for the raw probability
distribution.

Example:

```sql
SELECT ai_classify('invoice overdue', 'billing, support');

SELECT ai_classify('invoice overdue', ['billing, overdue', 'support']);

SELECT ai_classify(
    'invoice overdue',
    ['billing', 'support'],
    label_descriptions := '{"billing":"payments, invoices, or charges","support":"product help"}',
    instructions := 'Prefer billing when an invoice is explicitly mentioned.',
    examples := '[{"input":"card charged twice","label":"billing"}]'
);
```

Result: `VARCHAR`

#### `ai_classify_labels(text, labels[, model[, provider]])`

Description: Classifies text into zero or more labels from `labels`, which takes
the same forms as for `ai_classify`. The model is asked for a JSON array of
labels from the configured set. Unquoted arrays (`[billing, other]`), a single
bare label, labels with commas, semicolons or "and" between them, and a bullet
or numbered list are also accepted, with a remark after a label or an
explanation below the list. Labels that the reply rules out are left out, as in
`other: no`, `other: not mentioned`, `- [ ] other`,
`{"billing": true, "other": false}` or a sentence below the list. `None` returns
an empty list, unless it is a label. The words for "and", "yes", "no" and "none"
are also known in other common languages, as in `Überweisung: nein`. Repeated
labels are returned once. A reply with a label outside the set raises an error or
follows `on_error`.

Example:

```sql
SELECT ai_classify_labels(
    'invoice overdue and app is slow',
    ['billing, overdue', 'performance', 'support']
);
```

Result: `VARCHAR[]`

#### `ai_classify_result(text, labels[, model[, provider]])`

Description: Multi-label classification with pipeline-safe diagnostics. It
always captures provider and parsing failures instead of failing the full
vector, preserves metadata for failed rows, and returns metadata describing the
selected provider and model when resolution succeeds.

Example:

```sql
WITH classified AS (
    SELECT id, ai_classify_result(body, ['billing', 'performance', 'support']) AS result
    FROM support_tickets
)
SELECT id, result.value, result.metadata
FROM classified
WHERE result.error IS NULL;
```

Result: `STRUCT(value VARCHAR[], error VARCHAR, metadata VARCHAR)`

#### `ai_classify_optimized(text, artifact[, ...])`

Description: Experimental single-label classification. The function embeds
`text`, compares it with the centroids in an `ai_build_classifier()` artifact,
and returns locally when the best/second-best cosine margin meets the artifact
threshold. It calls the fallback completion profile only when the artifact is
unusable, embedding fails, or the margin is too small. Embeddings are packed and
deduplicated by model options across each DuckDB vector chunk. If one
embedding request fails, only rows that need its vectors fall back. A fallback
can incur an additional model charge.

The `support_model` profile and `classifier_artifacts` table come from the
[`ai_build_classifier`](#ai_build_classifiertext-labels-) example; profiles are created with
[`CREATE EXTERNAL MODEL`](#create-external-model-and-ai_models).

Example:

```sql
SELECT
    ticket_id,
    result.value,
    result.used_fallback,
    result.metadata
FROM (
    SELECT
        ticket_id,
        ai_classify_optimized(body, artifact, fallback_profile := 'support_model') AS result
    FROM support_tickets
    CROSS JOIN classifier_artifacts
);
```

Result: `STRUCT(value VARCHAR, used_fallback BOOLEAN, confidence DOUBLE, error VARCHAR, metadata VARCHAR)`

#### `ai_extract(text, instruction[, model[, provider]])`

Description: Extracts requested information from text. When the instruction asks
for structured data, the function prompts for concise JSON.

Example:

```sql
SELECT ai_extract('name: DuckDB', 'name');
```

Result: `VARCHAR`

#### `ai_filter(text, predicate[, model[, provider]])`

Description: Evaluates whether `text` matches a natural-language predicate. The
reply must start with true, false, yes or no, or with the same word in another
common language, such as `Ja.`; punctuation, markdown, quotes and a following
reason are accepted. With `provider := 'typesafe'` (alias
`jev`), this sends a native yes/no question and returns `true` for a probability
of at least `0.5`. Invalid or out-of-range probabilities raise an error. To
keep the probability and choose your own threshold, use
[`ai_decide`](#ai_decidestate-questions-) with a
`MAP {'true': ..., 'false': ...}` question.

Example:

```sql
SELECT ai_filter('invoice overdue', 'is about billing');
```

Result: `BOOLEAN`

## Aggregate functions

#### `ai_agg(text, instruction[, model[, provider]])`

Description: Collects all grouped input text. When the input exceeds
`max_context_chars`, the default `overflow_policy := 'hierarchical'` recursively
maps chunks to compact evidence and reduces those partials until a final prompt
fits. No input is silently discarded, and a row is only split when it is longer
than the limit itself. `response_schema` applies to the final prompt. Use
`overflow_policy := 'error'` when the query must fail instead of issuing a
request tree.

Example:

```sql
SELECT ai_agg(message, 'List the top three recurring themes')
FROM customer_feedback;
```

Result: `VARCHAR`

#### `ai_summarize_agg(text[, model[, provider]])`

Description: Convenience wrapper around `ai_agg` with the built-in summarization
instruction. It uses the same hierarchical overflow behavior and returns one
summary per group.

Example:

```sql
SELECT customer_id, ai_summarize_agg(note ORDER BY created_at)
FROM support_notes
GROUP BY customer_id;
```

Result: `VARCHAR`

#### `ai_build_classifier(text, labels[, ...])`

Description: Experimental relation-level `MINIMIZE_COST` workflow. The
aggregate deterministically samples up to `sample_size` distinct texts across the
whole relation, labels them with the configured task
model, embeds the successful samples in packed requests, builds one centroid per
label, and validates on a deterministic held-out subset. The returned versioned
artifact includes quality, fallback margin, embedding profile, labels, and
centroids. Version 1 supports single-label classification only. Labels must be
nonblank and unique ignoring case and surrounding whitespace. Quoting preserves
commas, quotes, backslashes, and control characters through training and fallback.
Centroids use an incremental mean to avoid overflowing sums of finite embeddings.

Sampling selects the lowest stable text-hash priorities and merges across worker
partitions without depending on row order. Identical texts appear only once, so
exact duplicates cannot leak between training and holdout data. Artifact fields
`sampling` and `validation_strategy` describe this policy. Near-duplicate records
still require dataset-level grouping during independent evaluation.

The holdout split runs within each observed label and preserves at least one
training example for that label. Artifacts with no held-out validation examples
are marked unusable even when `quality_threshold := 0`. Reported accuracy
measures agreement with the labeling model on this sample; validate the artifact
against separately labeled, representative data before production use.

The `support_model` and `support_embeddings` profiles in this example are created with
[`CREATE EXTERNAL MODEL`](#create-external-model-and-ai_models).

Example:

```sql
CREATE TABLE classifier_artifacts AS
SELECT ai_build_classifier(
    body,
    ['billing', 'performance', 'support'],
    optimization := 'minimize_cost',
    sample_size := 256,
    quality_threshold := 0.85,
    confidence_margin := 0.08,
    embedding_profile := 'support_embeddings',
    profile := 'support_model'
) AS artifact
FROM support_tickets;
```

Result: `VARCHAR` containing a versioned JSON classifier artifact, or `NULL`
when `fail_on_error := false` and training cannot produce a usable artifact.

## RAG and document functions

#### `ai_generate_chunks(input[, ...])`

Description: Local deterministic chunking. `fixed` splits at exact Unicode code
point counts. `recursive` prefers paragraph, sentence, line, then word
boundaries. `overlap_percent` is limited to `0` through `50`; offsets are
zero-based Unicode code points and `end_offset` is exclusive. IDs are stable for
the same source text, source ID, strategy, size, overlap, and chunk index. Empty
and `NULL` input return zero rows. Every chunk adds new text. If a recursive
split would repeat only the previous paragraph or page ending, the next
chunk starts after that break. A Markdown table row, a line that starts with
`|`, stays whole when it fits in a chunk.

When upgrading to 0.10.0, refresh stored chunks and vectors together for
documents with overlap-only chunks or old platform-specific IDs. Generated
hashes now have exactly 16 lowercase hex digits. Older Linux builds could
produce 32 digits and older builds could format overlap differently under
a non-English numeric locale. From 0.13.1, paragraphs also end at empty lines
with Windows line endings, and after 0.13.1 table rows stay whole. Refresh the
stored chunks and vectors of documents with such line endings or tables. Other
documents keep their chunks and IDs.

Example:

```sql
SELECT *
FROM ai_generate_chunks(
    '# Introduction' || chr(10) || chr(10) ||
        'DuckDB is an in-process analytical database.',
    source_id := 'document-42',
    chunk_size := 1000,
    overlap_percent := 10,
    strategy := 'recursive'
);
```

To chunk every row of a table, call it with a lateral join. Options may then
also come from columns, for example a per-document `source_id`:

```sql
SELECT d.id, c.chunk_index, c.chunk
FROM documents AS d,
     ai_generate_chunks(d.body, source_id := 'doc-' || d.id, chunk_size := 1000) AS c;
```

Result columns: `source_id`, `chunk_id`, `chunk_index`, `start_offset`,
`end_offset`, `chunk_length`, `estimated_tokens`, `chunk`.

#### `ai_prep_search(input[, ...])`

Description: Builds retrieval-ready rows from text or Markdown. It keeps the
original chunk in `chunk_to_retrieve`, adds title and the active Markdown
heading to `chunk_to_embed`, preserves page numbers separated by form-feed page
breaks, and carries JSON metadata. Headings are lines that start with 1 to 6
`#` marks and a space. The chunks are those of `ai_generate_chunks()`, so a
Markdown table row stays whole when it fits the configured chunk size.

`enrich := false` is fully local and deterministic. `enrich := true` makes one
model call for concise document-level context and captures a row-level error
when `fail_on_error := false`.

Like `ai_generate_chunks`, it accepts a column through a lateral join:
`FROM documents AS d, ai_prep_search(d.body, title := d.title)`. With
`enrich := true`, each nonempty document costs one completion request.

Example:

```sql
SELECT *
FROM ai_prep_search(
    '# Billing' || chr(10) || chr(10) ||
        'The invoice was charged twice.',
    source_id := 'ticket-42',
    title := 'Duplicate charge',
    metadata := json_object('uri', '/tickets/42'),
    chunk_size := 1000,
    overlap_percent := 10,
    enrich := false
);
```

Result columns: `source_id`, `chunk_id`, `chunk_index`, `chunk_to_retrieve`,
`chunk_to_embed`, `heading`, `page`, `start_offset`, `end_offset`, `metadata`,
`error`.

#### `ai_parse_document(content, mime_type, parser_profile[, ...])`

Description: Sends binary content to the optional companion control plane's
normalized document parser. The core extension performs base64 transport and
schema normalization only; it does not bundle PDF, Office, OCR, or vendor SDK
dependencies. For local extraction, use DuckDB's community `pdf` extension and
pass its Markdown or text output to `ai_prep_search()`.

Example:

```sql
SET VARIABLE contract = (SELECT content FROM read_blob('contract.pdf'));

SELECT *
FROM ai_parse_document(
    getvariable('contract'),
    'application/pdf',
    'document-ai',
    pages := '1-10',
    fail_on_error := false
);
```

Result columns: `document_id`, `page`, `element_index`, `element_type`, `text`,
`markdown`, `bbox`, `confidence`, `metadata`, `error`.

When the parser reports an error for the document, the query fails. With
`fail_on_error := false`, the function returns the elements that were parsed
and a last row with the `error`.

## SQL assistant functions

#### `ai_sql(question[, schema_context[, model[, provider]]])`

Description: Calls a completion model to generate one DuckDB `SELECT` statement,
strips common markdown code fences and escapes such as `first\_name`, and rejects
output that is not one read-only `SELECT`. When `schema_context` is omitted, the function builds local catalog
context from `ai_schema_prompt()`. With `fix_attempts := N` (0 to 5, default 0),
the function verifies the generated SQL binds against the current catalog and,
when it does not, feeds the bind error back to the model for up to `N`
correction rounds before failing. Pass `dbt_manifest := getvariable('semantics')`
to add dbt semantic models, metrics, dimensions, measures and entity join keys.
The option requires `include_tables := [...]`. Only semantic models whose relation
matches that explicit allowlist are rendered. Invalid manifests, ambiguous scope,
and a manifest with no matching relation fail before a provider request.

Example:

```sql
SELECT ai_sql('count orders by status');
```

Example with self-correction:

```sql
SELECT ai_sql('count orders by status', fix_attempts := 2);
```

Load the artifact into a variable before binding the query.

```sql
SET VARIABLE semantics = (SELECT content FROM read_text('target/semantic_manifest.json'));
SELECT ai_sql(
    'revenue by customer and month',
    include_tables := ['analytics.orders'],
    dbt_manifest := getvariable('semantics')
);
```

Result: `VARCHAR` containing a read-only DuckDB `SELECT`

#### `ai_query_data(question[, schema_context[, model[, provider]]])`

Description: Table function that generates one read-only DuckDB `SELECT` at bind
time and executes it as a subquery. Successful generated SQL is cached in the
current DuckDB database instance for repeated binds with the same question,
schema context, dbt semantic context, resolved provider credentials, model profile, and output-affecting
options. The cache retains at most 1,024 entries and 64 MiB of key/SQL text, evicting
least recently used entries; oversized entries bypass caching. Use `on_error := 'null'` to return
an empty error-shaped relation instead of failing the bind; the error is
recorded in `ai_usage()`.

The generated SQL has to bind in the surrounding query. When it does not (a
hallucinated column, a wrong function name, a typo), the error shows the SQL and
`ai_usage()` has an `ai_query_data_bind_error` event. Such SQL is not cached, so
the next run asks the model again. With `fix_attempts := N` (0 to 5, default 0),
the DuckDB bind error is fed back to the model for up to `N` correction rounds
first. Each correction is a regular model call and appears in `ai_usage()`
alongside an `ai_query_data_fix_attempt` event. Cached SQL is checked on every
cache hit, so an entry that stopped binding after a schema change is generated
again.

`dbt_manifest` accepts constant JSON text, a JSON value or a nested STRUCT. It is a semantic context input, not a file path. The supported
artifact is dbt's `semantic_manifest.json`, whose top-level `semantic_models`
and `metrics` entries define the context. See dbt's [Semantic manifest artifact
contract](https://docs.getdbt.com/reference/artifacts/sl-manifest) and [semantic
model properties](https://docs.getdbt.com/reference/semantic-model-properties).

Example:

```sql
SELECT *
FROM ai_query_data('count orders by status', include_tables := ['main.orders']);

-- Table function arguments cannot be subqueries, so store a custom context in a variable first
SET VARIABLE orders_ctx = (SELECT summary FROM ai_schema_prompt(include_tables := ['main.orders']));
SELECT * FROM ai_query_data('count orders by status', schema_context := getvariable('orders_ctx'));
```

Example with self-correction (useful in views, scheduled queries, and other
non-interactive contexts):

```sql
SELECT *
FROM ai_query_data(
    'revenue by pickup borough',
    include_tables := ['trips', 'zones'],
    fix_attempts := 2
);
```

Result: the result columns of the generated query

#### `ai_schema_prompt([include_tables])`

Description: Table function that returns one `summary` row with deterministic
DuckDB catalog context. `include_tables` and `exclude_tables` accept table,
`schema.table`, or `catalog.schema.table` names. `sample_rows` includes bounded
sample rows for local DuckDB tables during execution. `dbt_manifest` accepts
manifest JSON, requires an explicit `include_tables` allowlist, and adds only
matching dbt semantic models, metrics, dimensions, measures and entity join
keys. It does not read files itself. Use `read_text` when the manifest is on
disk. With a manifest, the generated context keeps table names and typed
columns but omits catalog DDL and manifest SQL.

The context covers the current database and temporary tables. Other attached
databases are not read, so choose the database with `USE` first.

Views are described when `include_tables` names them, with their columns but
without their SQL. Without `include_tables`, only tables are described. A name
that matches nothing is reported in the text here, and stops `ai_sql()`,
`ai_query_data()`, `ai_explain_sql()` and `ai_fix_sql()` before a request is sent.

`estimated_rows` is rounded to one significant digit, so the text and the caches
that depend on it stay the same while a table grows.

Example:

```sql
SELECT summary
FROM ai_schema_prompt(
    include_tables := ['main.orders'],
    exclude_tables := ['main.internal_audit'],
    sample_rows := 3
);
```

Match `node_relation.alias` and `schema_name` against the actual tables in
DuckDB after exclusions. If supplied, `database` must also match. Qualify
ambiguous names. A custom `schema_context` cannot be combined with a
manifest. Metadata is limited to identifier names, field types, aggregation
names and direct column references. Only simple, unfiltered metrics on a
scoped measure are included. Complex expressions and derived metrics require
MetricFlow. The table list scopes the prompt, not SQL execution privileges.
Use a trusted manifest and restrict database permissions separately.

Preview the exact semantic context locally before sending a question.

```sql
SET VARIABLE semantics = (SELECT content FROM read_text('target/semantic_manifest.json'));
SELECT summary
FROM ai_schema_prompt(
    include_tables := ['analytics.orders'],
    dbt_manifest := getvariable('semantics')
);
```

Result: one `summary VARCHAR` column

#### `ai_explain_sql(sql[, ...])`

Description: Table function that explains one read-only DuckDB `SELECT`
statement using optional schema context.

Example:

```sql
SELECT explanation
FROM ai_explain_sql(
    'SELECT status, count(*) FROM orders GROUP BY status',
    include_tables := ['main.orders']
);
```

Result: one `explanation VARCHAR` column

#### `ai_fix_sql(sql[, ...])`

Description: Table function that asks the model to rewrite a broken query as one
corrected read-only DuckDB `SELECT` statement. With `mode := 'line'`, it rewrites
only the line identified by an error message and returns the detected line number
plus replacement line. An error that points past the last line of the query
fails before any request is sent.

In query mode, pass `error :=` to include the failure message in the correction
prompt. The error text is usually what makes the fix reliable. Passing `error`
without an explicit `mode` selects line mode for backward compatibility, so
combine it with `mode := 'query'` for full-query rewrites. Query mode also
accepts `fix_attempts := N` (0 to 5, default 0) to verify the corrected SQL
binds against the current catalog and re-correct with the bind error for up to
`N` rounds. `fix_attempts` without an explicit `mode` selects query mode.

Example:

```sql
SELECT sql
FROM ai_fix_sql('SEELECT status, count(*) FRUM orders GROUP BY status');
```

Example with the error message and bind verification:

```sql
SELECT sql
FROM ai_fix_sql(
    'SELECT statuss, count(*) FROM orders GROUP BY statuss',
    mode := 'query',
    error := 'Binder Error: Referenced column "statuss" not found',
    fix_attempts := 1
);
```

Result: one `sql VARCHAR` column

Example:

```sql
SELECT line_number, replacement_line
FROM ai_fix_sql(
    'SEELECT status FROM orders',
    mode := 'line',
    error := 'Parser Error: syntax error at or near "SEELECT" LINE 1'
);
```

Line-mode result: `line_number BIGINT`, `replacement_line VARCHAR`

## SQL validation functions

#### `ai_is_read_only_sql(sql[, check_binding])`

Description: Returns whether `sql` parses as exactly one read-only DuckDB
`SELECT` statement. With `check_binding` set to `true`, the statement must also
bind against the current catalog: hallucinated tables, columns, or functions
return `false` even when the SQL parses. The bind check runs in the current
session, so temporary tables are visible, and nothing is executed.

The whole statement is checked. These return `false`:

- `INSERT`, `UPDATE`, `DELETE` or `MERGE` inside a `WITH` clause.
- Functions with side effects, such as `nextval()`, `checkpoint()`,
  `ai_enrich()` and `ai_clear_cache()`.
- Functions of other extensions that change something, such as
  `postgres_execute()`, `dbgen()`, `s3_delete_bucket()`, `md_delete_flight()`
  and `ducklake_expire_snapshots()`.
- `postgres_query()`, `mysql_query()`, `sqlite_query()`, `odbc_query()`,
  `quack_query()` and similar functions, unless the SQL that they send is a
  plain string with one read-only `SELECT`. This SQL is checked with DuckDB's
  parser, which does not know the functions of the other database.
- `query()`, because it runs SQL that is only known at execution.

The check covers writes, not access: a `SELECT` can still read any table or file
the session can open, and user-defined macros and views are not inspected. For
SQL from a model or a user, also run on a read-only connection and
`SET enable_external_access = false`.

Example:

```sql
SELECT ai_is_read_only_sql('SELECT 42');
SELECT ai_is_read_only_sql('SELECT missing_column FROM my_table', true);
```

Result: `BOOLEAN`

#### `ai_validate_read_only_sql(sql[, check_binding])`

Description: Returns the input SQL when it is one read-only DuckDB `SELECT`;
otherwise raises an error. With `check_binding` set to `true`, the statement
must also bind against the current catalog.

Example:

```sql
SELECT ai_validate_read_only_sql('SELECT count(*) FROM my_table');
SELECT ai_validate_read_only_sql('SELECT count(*) FROM my_table', true);
```

Result: `VARCHAR`

#### `ai_count_tokens(text[, model[, provider]])`

Description: Returns a local approximate token count. This function does not
call a provider.

Example:

```sql
SELECT ai_count_tokens('DuckDB local analytics');
```

Result: `BIGINT`

#### `ai_estimate_cost(provider, model, task, input_tokens, output_tokens[, cache_reads[, cache_writes]])`

Estimate one request locally at the catalog's USD rates. Specify `completion`,
`decision`, `embedding` or `fields` to distinguish routes that share a model.
Counts are nonnegative integers. Input includes cache reads and writes,
which default to zero and together cannot exceed input. For Anthropic,
add uncached, read and write counts to obtain total input first. Embedding
and Gemini Decision calls take zero output, reads and writes.

```sql
SELECT ai_estimate_cost('openai', 'gpt-6-luna', 'decision', 1000, 0) AS usd;
```

Returns `DOUBLE` or NULL for a NULL argument or unpriced route. Apply it
per request before summing so long-context rates apply to the correct
inputs. It uses the same standard rate and cache assumptions as `ai_usage`.
Cache reads and writes cost the share of the input price that the provider
lists for the model, for example 10% for reads with GPT-5.4. For a model without
a known share, reads cost 50%, or 10% with the Anthropic protocol.
It excludes contract discounts, regional fees, tool charges and profile
overrides. For local response cache hits, use zero cost.

#### `ai_select_model(prediction_table[, ...])`

Compare binary predictions from saved runs and select the lowest USD cost
per correct answer that meets your quality requirements. The table macro
reads a local table or view by name. It never submits inference requests.
Use a view to rename columns and isolate a single task and policy revision.

```sql
CREATE TEMP TABLE trials AS SELECT * FROM (VALUES
  (1, 'openai', 'gpt-6-luna', 8, true,  0.2, 0.00001),
  (2, 'openai', 'gpt-6-luna', 8, false, 0.1, 0.00001),
  (1, 'gemini', 'gemini-decision-1', 1, true,  0.7, 0.00002),
  (2, 'gemini', 'gemini-decision-1', 1, false, 0.6, 0.00002)
) t(sample_id, provider, model, batch_size, actual, probability, cost_usd);

SELECT provider, model, batch_size, threshold
FROM ai_select_model('trials', thresholds := [0.5, 0.7],
                     min_recall := 0.95, min_specificity := 0.95)
WHERE selected;
```

These synthetic inputs select Gemini at threshold 0.7. Supply one row per
sample and candidate. Use the same non-NULL ID and BOOLEAN label across
candidates. Duplicate records and inconsistent labels raise errors.
Use NULL probability for a failed prediction. Attribute each request's full
cost exactly once across its rows, including failed attempts. Zero means
known free and NULL means unknown. A candidate with any unknown price is
ineligible. Missing sample IDs reduce coverage using the union of IDs.

The result has one row per provider, model, batch size and distinct threshold.
It includes `labelled`, `answered`, `correct`, `coverage`, `accuracy`, `recall`,
`specificity`, `cost_usd`, `cost_per_correct_usd`, `rejected_by` and `selected`.
Accuracy uses answered rows. Recall and specificity use all positive and
negative labels respectively, including missing predictions. A positive
minimum for an absent class fails. Limits range from 0 to 1.
Defaults are `min_coverage := 1`, `min_accuracy := 0`, `min_recall := 0`,
`min_specificity := 0` and `thresholds := [0.5]`.

The winner must have a correct answer. Ties favor more correct answers,
then provider, model, smaller batch size and lower threshold. If every
candidate fails, no row is selected. Save the selected configuration
and confirm it on a separate test set before routing production traffic.

#### `ai_evaluate_binary(label, probability[, threshold])`

Evaluate a yes/no probability against a BOOLEAN ground truth. A probability
at or above the constant threshold is positive. The default is 0.5. Both
arguments that represent probabilities must be finite and in [0, 1].

```sql
SELECT ai_evaluate_binary(actual, probability, 0.8) AS metrics
FROM (VALUES (true, 0.9), (false, 0.1), (true, NULL)) t(actual, probability);
```

Returns a STRUCT with `labelled` and `answered` as UBIGINT and `coverage`,
`accuracy`, `precision`, `recall`, `brier_score` and `ece` as DOUBLE.
NULL labels are excluded. NULL predictions reduce coverage. All other
metrics use answered rows only and return NULL for undefined ratios.
Brier score is the mean squared error against 0 or 1. Expected calibration
error (ECE) weights the absolute gap between the mean probability and
positive fraction in ten equal-width bins by each bin's population. The
last bin includes 1. Lower Brier score and ECE are better.

#### `ai_recommended_batch_size(input_tokens_per_row, max_output_tokens_per_row, token_limit_per_minute[, request_limit_per_minute[, safety_factor]])`

Description: Returns a conservative number of rows to process per batch or
minute for a rate-limited AI job. `input_tokens_per_row` can come from
`avg(ai_count_tokens(prompt))`, `max_output_tokens_per_row` should match the
planned `max_tokens`, and `safety_factor` defaults to `0.8`. Results outside
the `BIGINT` range raise an error.

Example:

```sql
SELECT ai_recommended_batch_size(100, 200, 200000, 500);
```

Result: `BIGINT`

## Trace import and review

See [Turn production traces into reviewed evals](cookbooks/trace-evaluations.md)
for the OTLP adapter, operation on DuckLake and Iceberg, and a complete
review workflow. These functions use the current connection. Loading
`ai` creates no tables.

#### `ai_trace_read(path, tenant[, include_content])`

Read normalized newline-delimited JSON with DuckDB's `json` extension.
Each row must match the specified tenant. Supply printable ASCII tenant
IDs without spaces, up to 128 characters. Use a single-tenant path.
Repeated identical spans collapse to one. Conflicting copies fail the
import. The default `include_content := false` clears the three content
columns before hashing or returning any row.

```sql
SELECT trace_id, span_id, service, status FROM ai_trace_read('spans.jsonl', 'acme');
```

The result contains the following columns. Optional input fields default
to NULL except for `status`.

| Columns | Type and meaning |
| --- | --- |
| `tenant`, `trace_id`, `span_id`, `parent_span_id` | VARCHAR. Tenant and nonzero hexadecimal trace (32 digits) and span (16 digits) IDs are required. The optional parent ID must differ from the span ID. |
| `start_ns`, `end_ns` | Required BIGINT Unix nanoseconds. Start must be positive and no later than end. |
| `service`, `operation`, `provider`, `model`, `workflow`, `revision` | VARCHAR metadata. Use sanitized values. |
| `conversation_hash`, `input`, `output` | VARCHAR content. A conversation hash uses `sha256:` and 64 lowercase hex digits. |
| `status`, `passed` | VARCHAR span status (`ok`, `error` or default `unset`) and an independent nullable BOOLEAN outcome. |
| `input_tokens`, `output_tokens` | Nonnegative BIGINT usage, NULL if unknown. |
| `content_hash` | Generated VARCHAR SHA-256 digest of the normalized stored fields. |

#### `PRAGMA ai_trace_ingest`

`ai_trace_ingest(table_name, tenant, path[, include_content])` creates the
target if absent, then inserts only new rows from `ai_trace_read`. Use a
simple table name, `schema.table` or `catalog.schema.table`. The default
schema is `main`. Use one writer per lakehouse destination. A native table
created by the pragma has a primary key on tenant, trace and span IDs.
An existing identity with a different digest aborts the insert. An empty
table may remain after a failed first import.

```sql
PRAGMA ai_trace_ingest('spans', 'acme', 'spans.jsonl', true);
```

The pragma writes the schema above and returns no model results.

#### `ai_trace_summary(table_name, tenant[, since_ns, until_ns])`

Group spans by `workflow`, `revision`, `provider` and `model` for one tenant.
The start-time range includes the lower bound and excludes the upper
bound. Defaults are 0 and the largest signed BIGINT.

```sql
SELECT * FROM ai_trace_summary('spans', 'acme');
```

Returns the grouping columns, `spans`, distinct `traces`, span `errors`,
`labeled` spans, `pass_rate` over known outcomes, `p95_ms` of span duration,
sums of known `input_tokens` and `output_tokens`, and `unmetered` spans
missing either count. Parent and child usage can overlap.

#### `ai_trace_questions(table_name, tenant, workflow[, ...])`

Group nonblank inputs by exact text. Specify `sample_size` from 1 to 10,000
(default 100), the same `since_ns` and `until_ns` bounds, and a strategy.
Use `common` for highest frequency, `failures` for most traces with a span
error or false outcome, or `uniform` for stable hash order. Case IDs break
ties. These queries perform no model calls.

```sql
SELECT * FROM ai_trace_questions('spans', 'acme', 'support', strategy := 'failures');
```

Returns `case_id` (hash of tenant, workflow and input), `input`, distinct
trace counts `frequency`, `failures`, `labeled`, and the latest example's
`last_seen_ns`, `trace_id`, `span_id` and `group_id` (conversation hash,
falling back to trace identity).

#### `PRAGMA ai_init_trace_review`

Create the persistent `main.ai_trace_reviews` table in a native DuckDB
database. No model calls or result rows.

```sql
PRAGMA ai_init_trace_review;
```

Each row holds the fields from `ai_trace_drafts`, an automatic `attempt_id`
and `created_at`, and nullable `expected`, `reviewer` and `reviewed_at`.
Protect both the review table and the derived case sets.

#### `ai_trace_drafts(table_name, tenant, workflow, provider, model, instructions, revision[, ...])`

Send only sampled inputs and your system instructions to the chosen
reference model. Accepts the same sampling options as `ai_trace_questions`.
Successful drafts already stored for the same case, provider, model,
instructions and revision are skipped. The response cache and external
usage log sampling are disabled for these calls. Insert the returned rows
to save progress. A plain SELECT can incur charges without saving anything.

```sql
INSERT INTO main.ai_trace_reviews BY NAME
SELECT * FROM ai_trace_drafts('spans', 'acme', 'support', 'openai', 'gpt-6.1-terra',
                              'Reply billing or support.', 'v1', sample_size := 25);
```

Returns `draft_id` (NULL for failures), `tenant`, `workflow`, `case_id`,
`group_id`, `trace_id`, `span_id`, `input`, `frequency`, `failures`, `provider`,
`model`, `reference_revision`, `instructions`, `draft` and `error`.

#### `ai_trace_cases(tenant, workflow, revision)`

Read reviewed answers for the requested reference revision. Only a
successful attempt with a reviewer, review time and nonblank expected
answer qualifies. Multiple approved answers to one case and revision
raise an error. Rejected, failed or untouched drafts stay out.

```sql
CREATE TABLE support_cases AS SELECT * FROM ai_trace_cases('acme', 'support', 'v1');
```

Returns `case_id`, `group_id`, `input`, `expected`, `label_source` set to
`verified`, `trace_id`, `span_id`, `draft_id`, `reviewer` and `reviewed_at`.

## Evaluations and auto routing

Start with [the runnable evaluation cookbook](cookbooks/automatic-evals.md).
The [evaluation architecture](evaluation-architecture.md) explains the
tables, transaction boundaries and refresh behavior.
Use `ai_eval` to qualify a model on reviewed examples. Use `ai_eval_report`
to compare outcomes you already collected from models, agents or other
systems. The report never dispatches candidate calls.

#### `ai_eval(table_name[, ...])`

Compare candidates on development cases, then test only the cheapest
eligible candidate on a separate holdout. The table name is also the use
case name. Like any table name, it ignores case. Supply a constant,
unqualified table name in the current database's `main` schema. Use a
committed DuckDB table, up to 10,000 rows.
Keep external data in your lake and copy a representative sample locally.

```sql
CREATE TABLE triage AS
SELECT ticket_id AS case_id, body AS input, reviewed_label AS expected
FROM reviewed_tickets;

SELECT provider, model, dev_pending, holdout_pending, max_new_calls, reason
FROM ai_eval('triage', provider := 'openai',
             prompt := 'Reply billing, support or other. Text: {{input}}',
             grader := 'normalized', dry_run := true);
```

Remove `dry_run := true` to run and save the comparison. Subsequent
`SELECT * FROM ai_eval('triage')` calls use the saved configuration.
Options you pass override saved values. A new candidate list resets any
manual prices. Supply prices again if needed.

| Input column | Meaning |
| --- | --- |
| `input`, `expected` | Required nonblank input and reviewed answer. Inputs use VARCHAR. Nested references use JSON. Inputs must be unique. For decisions use BOOLEAN or lowercase `true` and `false`. |
| `case_id` | Unique nonblank stable identifier. Defaults to a hash of the input. |
| `group_id` | Keep related examples together. Defaults to the case ID. A group cannot span splits. |
| `split` | `dev`, `holdout` or `auto` (default). The automatic split uses a deterministic hash of the group ID, approximately half each. |
| `slice` | Optional segment such as language, intent or region. Defaults to `all`. |
| `critical` | BOOLEAN, default false. Any unsuccessful trial on a critical case disqualifies the candidate. |
| `label_source` | `human` (default) or `verified` for usable examples. `model` and `pending` are excluded before evaluation and may have missing expected answers. |

| Option | Default and behavior |
| --- | --- |
| `provider` | Choose a built-in completion shortlist for one provider. OpenAI compares `gpt-6-luna` and `gpt-6.1-terra`, Anthropic compares `claude-haiku-5-5` and `claude-sonnet-5-5`, Gemini compares `gemini-3.8-flash` and `gemini-4-neon`. Check availability in your account. |
| `models` | Alternative to `provider`. List 1 to 32 distinct `provider/model` strings. Specify one of these two options on the first run. Each candidate gets the development inputs. |
| `task`, `prompt` | `completion` defaults to the literal template `{{input}}`. For `decision`, supply a single yes/no question without a placeholder and an explicit `models` list. All trials use independent requests. |
| `grader`, `tolerance` | Local [scoring](#ai_eval_scoreactual-expected-grader-tolerance) defaults to `exact` for completion and requires `boolean` for decisions. Only numeric grading accepts a tolerance. |
| `threshold` | Decision probability at or above which the prediction is true, default 0.5. Regrading uses saved probabilities. |
| `trials` | 1 to 20, default 1. Increasing the count adds only missing trials. Each new trial bypasses local response caching. |
| `min_cases` | Minimum in each split, default 10. |
| `min_accuracy` | Default 0.9. Minimum fraction of cases passing **every** trial in each split. Boolean grading also requires both classes and this minimum on each class. |
| `min_slice_accuracy` | Minimum fraction passing every trial in each observed slice, default 0. |
| `min_lower_bound` | Default 0.7. Minimum lower endpoint of a two-sided 95% Wilson interval on the holdout. A group counts as one success only if all its cases pass every trial. |
| `cost_per_1000` | Optional MAP from canonical candidate ID to measured USD per thousand calls. Zero must be explicit for free routes. Otherwise use reported tokens at catalog rates. A missing price or missing usage without an override disqualifies a candidate. Overrides never relax `duckdb_ai_budget_usd`. |
| `max_calls` | Default 1000. Reject before dispatch if the sum of new development calls and the largest candidate's pending holdout exceeds this limit. Excludes HTTP retries and production calls. |
| `revision` | Explicit policy or model revision, default `'1'`. Change it for a fresh set of trials, including after updates behind model aliases. |
| `auto_refresh` | True by default. A changed dataset triggers incremental requalification on the next auto request. False requires an explicit `ai_eval` refresh before serving changed data. |
| `dry_run` | False by default. True previews the candidates and pending counts without inference, table creation or policy changes. |

The result has one row per candidate. Order by `selected DESC` or filter
`WHERE selected`. Zero winners is a valid result. Treat it as a stopped
deployment. The runner requires complete answers and known prices. Among
eligible candidates it minimizes estimated development cost, then prefers
more consistently correct cases and finally candidate list order.
It never substitutes a runner-up after a failed holdout.

| Columns | Meaning |
| --- | --- |
| `eval_name`, `run_id`, `provider`, `model`, `selected`, `reason` | Identity, winner flag and first rejection or planning reason. A dry run has no run ID. |
| `dev_cases`, `holdout_cases`, `excluded_cases` | Count of cases in each split and excluded labels. |
| `accuracy`, `coverage`, `pass_at_k`, `pass_all_k`, `worst_slice` | Development trial accuracy, answered fraction, any-trial and every-trial success rates and lowest slice reliability. Errors count against accuracy. |
| `critical_failures`, `holdout_coverage`, `holdout_accuracy`, `holdout_lower_bound` | Critical cases missed across evaluated splits, holdout response rate, every-trial success and lower bound. Untested metrics are NULL. |
| `pricing`, `cost_per_1000` | Price source and estimated development USD per thousand predictions. Reused answers retain their original token counts for ranking. |
| `new_calls`, `reused` | New prediction attempts and reused answers. New attempts can be blocked locally. See `ai_usage_totals()` for actual HTTP attempts. |
| `dev_pending`, `holdout_pending`, `max_new_calls` | Missing predictions before this run. The maximum is a single upper bound repeated on every row. |

#### `ai_auto(eval_name, input[, run_id])`

Apply the selected prompt and model to new input. By default the first non-NULL input
per statement checks for dataset changes. Use materialized results when
referencing multiple fields.

```sql
CREATE TEMP TABLE routed AS
SELECT ticket_id, ai_auto('triage', body) AS r FROM new_tickets;
SELECT ticket_id, r.value, r.error, r.provider, r.model FROM routed;
```

Returns the usual `STRUCT(value VARCHAR, error VARCHAR, provider VARCHAR,
model VARCHAR)`. Decisions yield `'true'` or `'false'`. NULL input skips
routing. A missing or unqualified route raises a configuration error.
There is no silent fallback to a different provider. A changed credential
or endpoint requires explicit requalification.

```sql
SELECT ai_complete(body, model := 'auto', eval := 'triage') FROM new_tickets;

SELECT ai_decide(body, {urgent: 'Urgent?'}, model := 'auto', eval := 'urgency')
FROM new_tickets;
```

The first form returns VARCHAR unless `return_result := true`. The second
requires a decision evaluation with that exact question and returns the
usual named probability. Auto mode accepts result, error and local cache
controls. Provider, prompt, packing and generation overrides are rejected.
A provider's own model called `auto` keeps its existing behavior when
`eval` is absent.

For a controlled rollout, pass a constant `run_id` from a selected row in
`ai_eval_history`. This reads the saved route without scanning the source
table or running new evaluations. The same setting is named `eval_run`
on `ai_complete` and `ai_decide` when `model := 'auto'` and `eval` are set.
Unknown, unqualified and cross-suite runs fail before sending user input.
A later evaluation or a correction to a label **does not revoke a pin**.
Choose another run explicitly for rollback or promotion.

```sql
SELECT run_id, completed_at, model, holdout_accuracy, cost_per_1000
FROM ai_eval_history('triage') WHERE selected ORDER BY completed_at DESC;

-- Set this to a reviewed run ID in deployment configuration.
SET VARIABLE approved_run = 'replace-with-reviewed-run-id';
SELECT ai_auto('triage', body, run_id := getvariable('approved_run'))
FROM new_tickets;
```

A pin preserves the saved prompt, model ID, threshold and provider checks.
Use a provider snapshot for immutable weights. Aliases may change behind
a fixed name. Keep the saved policy and required provider credentials
available. Choose a new approved ID after credential or endpoint changes.

#### `ai_eval_score(actual, expected[, grader[, tolerance]])`

Grade one prediction locally. DuckDB numbers and booleans work directly.
Nested values such as STRUCT and LIST use JSON. Returns BOOLEAN or NULL
if any argument is NULL.

```sql
SELECT ai_eval_score('Billing ', 'billing', 'normalized') AS matched,
       ai_eval_score(42.01, 42, 'numeric', 0.05) AS close_enough;
```

Both return true. `exact` compares bytes. `normalized` trims ASCII whitespace
and folds ASCII case. `contains` searches for a nonempty substring. `regex`
uses RE2 partial matching. `numeric` compares finite doubles with absolute
tolerance, default zero. `json` compares objects without regard to key order,
preserves array order and compares decimal values without rounding large
integers to doubles. `boolean` compares lowercase tokens strictly. Malformed
predictions fail their check. Invalid references and invalid options raise
errors. JSON inputs with duplicate object keys are invalid.

#### `ai_eval_judge(input, actual, expected, rubric, provider, model)`

Ask an explicit judge to assess a saved answer against a reference.
This sends the input, answer, reference and rubric to the named provider.
The last three arguments must be constant. NULL input, answer or reference
skips grading.

```sql
SELECT ai_eval_judge(question, reply, reference,
  'Does the reply give the verified delivery date without inventing a tracking number?',
  'openai', 'gpt-6-luna') AS judgment
FROM reviewed_answers;
```

Returns a pipeline result with `value.verdict` (`pass`, `fail` or
`abstain`), `value.reason`, `error`, `provider` and `model`. Materialize
predictions before grading. Validate the judge against independent human
reviews before using its scores. It cannot change the active route.

#### `ai_eval_history(eval_name)`

Read the saved leaderboard, policy and workload fingerprints for every run.

```sql
SELECT completed_at, model, selected, reason, policy.revision
FROM ai_eval_history('triage');
```

Returns the `ai_eval` columns plus `completed_at`, `dataset_hash`,
`config_hash` and `policy`. The latest completed run determines the
active route, including when it has no winner.

#### `ai_eval_details(eval_name)`

Read individual trials for diagnosis.

```sql
SELECT run_id, case_id, trial, model, expected, actual, error
FROM ai_eval_details('triage') WHERE NOT passed;
```

Returns run, candidate, case, group and request identifiers, label source,
split, slice, critical flag, expected and actual text, probability for
decisions, trial number, pass flag, error, estimated cost, reuse flag,
reported input and output tokens, elapsed milliseconds and run time.
Missing token counts are stored as -1. Failed trials keep their original
error after a later retry succeeds.

#### `ai_eval_slices(eval_name)`

Inspect performance within each segment and split.

```sql
SELECT model, slice, cases, coverage, pass_all_k, critical_failures
FROM ai_eval_slices('triage') WHERE split = 'holdout';
```

Returns one row per run, provider, model, split and slice with `cases`,
`accuracy`, `coverage`, `pass_at_k`, `pass_all_k` and `critical_failures`.

#### `ai_eval_report(observation_table)`

Score already recorded outcomes from any model or workflow. Pass a local
table or view with `candidate`, `case_id`, `trial` and nullable BOOLEAN
`passed`. Trial IDs must be aligned across cases, such as 1, 2 and 3.
Duplicate observations or NULL identifiers raise errors.

```sql
CREATE TEMP VIEW observed AS
SELECT agent_version AS candidate, case_id, trial, booking_confirmed AS passed
FROM booking_attempts;
SELECT * FROM ai_eval_report('observed');
```

Returns one row per candidate with `cases`, `trials`, `coverage`,
`accuracy`, `pass_at_k` and `pass_all_k`. The denominator uses the union
of observed cases and trial IDs. Missing attempts and NULL results count
against coverage and success. Include explicit NULL rows for cases absent
from every candidate.

## Provider metadata functions

#### `ai_provider_base_url(provider)`

Description: Returns the default base URL for a supported provider after alias
normalization.

Example:

```sql
SELECT ai_provider_base_url('ollama');
```

Result: `VARCHAR`

#### `ai_provider_protocol(provider)`

Description: Returns the internal request protocol used for provider request and
response shaping.

Example:

```sql
SELECT ai_provider_protocol('anthropic');
```

Result: `VARCHAR`

## Usage and catalog table functions

#### `ai_usage()`

Description: Returns recent completion, embedding, and local usage events for
the current DuckDB database instance. The buffer keeps the latest 1,024 events.

Example:

```sql
SELECT *
FROM ai_usage()
ORDER BY event_id DESC;
```

Result columns: `event_id`, `created_at`, `event`, `function_name`, `query_id`,
`operation_id`, `parent_operation_id`, `provider`, `protocol`, `model`, character counts, token counts,
cached-token counts, elapsed time, retry count, HTTP status, cache hit flag,
status, error, estimated cost, `tags` and `tenant`. `tags` holds the `log_tags` of the
call, or NULL. `tenant` holds the [customer of the call](#ai_tenants), or NULL.
Counts the provider did not report, and
`http_status` for events without an HTTP call, are `NULL`. `completion_tokens`
includes the thinking that the provider charges for. Character counts
are Unicode characters. A reply that fails validation still records its token
counts, with `status = 'error'` and the reason in `error`.

Cost per customer or job, when each call sets `log_tags`:

```sql
SELECT tags, count(*) AS calls, sum(total_tokens) AS tokens,
       sum(estimated_cost_usd) AS estimated_usd
FROM ai_usage() GROUP BY tags ORDER BY estimated_usd DESC NULLS LAST;
```

The buffer keeps 1,024 events, so save it regularly before relying on totals.
See [usage and cost](cookbooks/usage-cost-observability.md).

#### `ai_usage_summary()`

Description: Groups the retained usage buffer by `query_id`. `calls` counts
per-input events (one event per request for `ai_decide` and `ai_jev`), while `batch_count` counts distinct provider request operation
IDs, so packed embedding execution is visible without losing row-level token and
error details. The result also includes retries, cache hits, total tokens,
elapsed time, estimated cost, retained events, and a counter for usage events
dropped from the bounded buffer. `queued_log_events` and `dropped_log_events`
count the [usage logs](best-practices.md#log-usage-without-leaking-text) that wait
for the collector and those that did not reach it. `total_tokens` and
`estimated_cost_usd` are `NULL` when no call in the group reported tokens or had a
price.

Example:

```sql
SELECT query_id, provider, calls, batch_count, retries, cache_hits,
       estimated_cost_usd, dropped_events
FROM ai_usage_summary()
ORDER BY estimated_cost_usd DESC;
```

Result columns: `query_id`, `provider`, `model`, `calls`, `batch_count`,
`retries`, `failures`, `cache_hits`, `total_tokens`, `elapsed_ms`,
`estimated_cost_usd`, `retained_events`, `dropped_events`, `queued_log_events`,
`dropped_log_events`.

#### `ai_usage_totals()`

Description: One-row snapshot of per-database provider counters since database
startup or `ai_clear_usage()`, independent of the bounded event buffer. Local
helper events are excluded. `request_attempts` includes retries and attempted
transports, including failures; cache hits and requests canceled while waiting
for pacing do not increment it.

```sql
SELECT * FROM ai_usage_totals();
```

Result: `provider_events`, `request_attempts`, `failures`, `cache_hits`,
`known_total_tokens`, and `unknown_token_events`, all `UBIGINT`. Provider events
count rows, so a packed request can produce multiple events. Known tokens are the
sum of event-reported totals, including the existing cached-event accounting;
they are partial when `unknown_token_events > 0`, and are not a billing total.
These counters survive event eviction but not database shutdown. Persist snapshots
for jobs that need totals after reopening, as in the resumable enrichment example.

#### `ai_budget()`

Set a shared spending limit for the running DuckDB database. Each new
synchronous model HTTP attempt reserves an estimate before dispatch, across
connections and workers. A cache hit or a waiter on an identical request
needs no reservation. Set the limit before starting work.

```sql
SET GLOBAL duckdb_ai_budget_usd = 5.00;
SELECT * FROM ai_budget();
```

Returns one row with `limit_usd`, `reserved_usd`, `reported_usd`,
`estimated_usd`, `remaining_usd` and `overrun_usd` as DOUBLE and
`in_flight`, `unconfirmed`, `rejected` as UBIGINT. Reported spend uses
provider token counts at catalog rates. A missing usage report, failed
transport or failed HTTP response keeps the estimate as unconfirmed.
Each retry and split reserves again. The estimate uses the input estimate
plus the output limit (default 512 for text, zero for typed decisions and
embeddings). A larger reported charge can exceed the limit. Use the
provider's billing controls for a hard cap.

While enabled, unpriced routes and arbitrary `ai_provider_call` requests
fail before dispatch. Manual price overrides affect usage reporting only.
The budget excludes usage logs and control-plane operations. A rejection
follows the model function's normal error policy. Use `return_result := true`
to retain partial results.

Zero blocks new model requests. `RESET GLOBAL duckdb_ai_budget_usd` disables
accounting and sets the limit, balance and overrun columns to NULL.
Raising the limit, resetting it or clearing usage leaves previous totals
intact. The ledger only tracks attempts made while enabled and lasts until
the database instance closes. Configuration changes require trusted SQL
clients or a locked configuration.

#### `ai_tenants()`

Description: Returns one row per customer for calls that set `tenant`. Available
from 0.13.0.

Example:

```sql
SET GLOBAL duckdb_ai_tenant_max_concurrent_requests = 4;
SET GLOBAL duckdb_ai_tenant_budget_usd = 5;
SELECT ai_complete('Where is my order?', tenant := 'acme');
SELECT * FROM ai_tenants();
```

| Column | Type | Description |
| --- | --- | --- |
| `tenant` | `VARCHAR` | The value of `tenant`. |
| `requests` | `UBIGINT` | Requests sent to a provider, with retries. |
| `in_flight` | `UBIGINT` | Requests that wait for an answer now. |
| `spent_usd` | `DOUBLE` | Cost of the finished requests, estimated where the provider reported no tokens. Counted while a budget is set. |
| `reserved_usd` | `DOUBLE` | Estimated cost of the requests in flight. |
| `rejected` | `UBIGINT` | Requests that a budget stopped. |

The tenant budget works like [`ai_budget()`](#ai_budget): it counts in memory,
starts again when the database closes and needs a model with a built-in price.
A call without `tenant` has no tenant limits. A connection with a
[locked tenant](#pragma-ai_lock_tenant) sees only its own row.

#### `PRAGMA ai_lock_tenant`

Description: `PRAGMA ai_lock_tenant(tenant)` gives this connection a tenant until
it is closed. Use it before you hand the connection to SQL that you do not
control. Available in the release after 0.13.1.

```sql
SET GLOBAL duckdb_ai_tenant_budget_usd = 5;
PRAGMA ai_lock_tenant('acme');
SELECT ai_complete('Where is my order?');                      -- counts for acme
SELECT ai_complete('Where is my order?', tenant := 'globex');  -- error
```

On a connection with a locked tenant:

- `tenant := ...` with another name is an error, and `duckdb_ai_tenant` has no
  effect.
- `tenant_budget_usd`, `tenant_max_concurrent_requests` and their settings can
  lower the limits that `SET GLOBAL` gave the database, and not raise them.
- `ai_usage()`, `ai_usage_summary()` and `ai_tenants()` show only this tenant.
  `ai_clear_usage()`, `ai_clear_cache()` and `ai_set_tenant_token()` are errors.

The lock covers what `ai` functions do. SQL on the connection can still run
`SET GLOBAL` and read every table, so also
[lock the configuration](https://duckdb.org/docs/current/operations_manual/securing_duckdb/overview)
and give each tenant only the data it may see.

#### `ai_set_tenant_token(tenant, token)`

Description: Sets the token that a tenant uses to connect to a
[Quack server with several teams](quack-server.md#give-each-team-its-own-token).
Available in the release after 0.13.1.

```sql
CALL ai_set_tenant_token('team-a', getenv('TEAM_A_TOKEN'));
```

A token has at least 16 characters, and each tenant needs its own. `NULL` as the
token revokes the access. `NULL` as the tenant is the owner of the server, whose
connections have no locked tenant. A new token ends the sessions that used the old
one: their next query fails. Tokens are kept in memory, so set them each time the
server starts.

Returns one row with `tenant VARCHAR` and `has_access BOOLEAN`.

#### `ai_quack_login(session_id, token, server_token)`

Description: Hook for Quack's `quack_authentication_function` setting. It accepts
the tokens of [`ai_set_tenant_token()`](#ai_set_tenant_tokentenant-token) and
remembers the tenant of the session. It does not accept the token of the server.
See [Give each team its own token](quack-server.md#give-each-team-its-own-token).
Available in the release after 0.13.1.

```sql
SET GLOBAL quack_authentication_function = 'system.main.ai_quack_login';
```

#### `ai_quack_query(session_id, query)`

Description: Hook for Quack's `quack_authorization_function` setting. It returns
the query, and for the first query of a session it puts a call of
`ai_quack_session(session_id)` in front, which locks the connection to its tenant.
The client can read the name with `getvariable('ai_tenant')`. Available in the
release after 0.13.1.

```sql
SET GLOBAL quack_authorization_function = 'system.main.ai_quack_query';
```

#### `ai_cache_stats()`

Inspect the database's in-memory response cache without exposing its
keys, prompts or answers. Query it after materializing a workload.

```sql
SELECT entries, bytes, hits, misses, coalesced, deduplicated_inputs
FROM ai_cache_stats();
```

Returns one row. All fields are UBIGINT.

| Columns | Meaning |
| --- | --- |
| `entries`, `bytes`, `max_bytes` | Retained entries, bytes for both keys and bodies, and the 64 MiB bound. Container overhead is extra. |
| `in_flight` | Keys currently reserved by active requests. |
| `hits`, `misses`, `coalesced` | Stored responses found, new reservations, and joins to outstanding requests. Each distinct embedding input has its own key. |
| `deduplicated_inputs` | Repeated embedding or decision inputs skipped within chunks when caching is enabled. |
| `evictions`, `expirations`, `invalidations`, `storage_skips` | Removals for capacity, age or failed validation, and successful responses skipped for size or disabled storage. |

`ai_clear_cache()` resets these counters. `ai_clear_usage()` leaves them
intact. A miss can fail locally and several misses can share a request.
Use `ai_usage_totals().request_attempts` for transport attempts.

#### `ai_query_cache_stats()`

Description: One-row snapshot of generated SQL cache retention and lookup counters
for the current database. It makes no provider request.

```sql
SELECT * FROM ai_query_cache_stats();
```

Result: `entries`, `bytes`, `max_entries`, `max_bytes`, `hits`, `misses`,
`evictions`, and `oversized_skips`, all `UBIGINT`. Bytes count retained SQL and both
owned key copies; container overhead is additional. `ai_clear_cache()` clears
entries and resets these counters. Replacing an entry is not an eviction.

#### `ai_clear_usage()`

Description: Clears the current DuckDB database instance's usage event buffer
and returns one confirmation row.

Example:

```sql
SELECT *
FROM ai_clear_usage();
```

Result: one `cleared BOOLEAN` column

#### `ai_clear_cache()`

Description: Clears the current DuckDB database instance's opt-in in-memory
response cache, `ai_query_data()` generated-SQL cache, and bounded query-local
`ai_similarity()` embedding cache, then returns one confirmation row.

Example:

```sql
SELECT *
FROM ai_clear_cache();
```

Result: one `cleared BOOLEAN` column

#### `PRAGMA ai_init_registry`

Create two ordinary tables in the current database's `main` schema. Loading
the extension alone makes no tables. Run this once per database, or again
to ensure both tables exist. The pragma returns no rows.

```sql
PRAGMA ai_init_registry;

INSERT INTO main.ai_evaluation_samples
VALUES ('support', '2026-01', 'ticket-1', 'I was billed twice', 'billing');

INSERT INTO main.ai_prompt_versions
    (prompt_name, revision, template, provider, model, model_revision,
     dataset, dataset_revision)
VALUES ('triage', 'v1', 'Classify as billing or other. Text: {{input}}',
        'openai', 'gpt-6-luna', 'baseline', 'support', '2026-01');
```

The version key is `(prompt_name, revision)`. A dataset uses
`(dataset, dataset_revision, sample_id)`. Use new keys for changes. Primary
keys reject duplicate inserts. Normal SQL updates and deletes remain
possible, so grant write access only to trusted maintainers. Tables store
plaintext, including samples. Keep credentials in provider secrets.
A revision labels your chosen model configuration. Pin a provider model ID
to prevent changes behind an alias.

#### `ai_prompts()`

List saved revisions and their content-based cache keys.

```sql
SELECT prompt_name, revision, provider, model, cache_namespace FROM ai_prompts();
```

Returns the eight prompt columns above, `created_at TIMESTAMPTZ` and
`cache_namespace VARCHAR`. The namespace changes with any prompt column,
including model and dataset revisions. Supply it explicitly when reusing
results. Sample content changes require a new dataset revision.

#### `ai_prompt(name, revision, input)`

Render the pinned template as VARCHAR. Each literal `{{input}}` is replaced
once. The replacement text is never interpreted as SQL or another template.
NULL input returns NULL. An unknown revision raises an error.

```sql
SELECT ai_prompt('triage', 'v1', 'Please explain my invoice');
```

#### `ai_prompt_eval(name, revision)`

Join a prompt revision to the matching labeled dataset and render one
prompt per sample. This makes no model calls. For large evaluations, save
these rows once and pass the rendered prompt, model and provider to
`ai_complete` in a second statement.

```sql
CREATE TEMP TABLE candidates AS FROM ai_prompt_eval('triage', 'v1');
SELECT sample_id, expected, prompt FROM candidates;
```

Returns `sample_id`, `input_text`, `expected`, `provider`, `model`,
`model_revision`, `prompt_name`, `revision`, `dataset`, `dataset_revision`,
`cache_namespace` and `prompt` as VARCHAR. Missing revisions or empty
datasets return no rows. Keep revision columns with the predictions.

#### `ai_config([...])`

Description: Shows which provider, model and endpoint each kind of call would
use with the current settings, secrets and environment variables, and what
would stop it. It makes no provider request and never returns a key. Run it
first when a call fails or goes to an unexpected provider.

Pass `provider`, `model`, `secret`, `profile` or `base_url` to check a call
that uses those options.

Example:

```sql
SELECT family, ready, provider, model, api_key FROM ai_config();

SELECT problem FROM ai_config(provider := 'anthropic') WHERE family = 'completion';
```

With no configuration, every family uses a local Ollama server:

| family | ready | provider | model | api_key |
| --- | --- | --- | --- | --- |
| completion | true | ollama | llama3.2 | not needed |
| task | true | ollama | llama3.2 | not needed |
| aggregate | true | ollama | llama3.2 | not needed |
| sql_assistant | true | ollama | llama3.2 | not needed |
| embedding | true | ollama | nomic-embed-text | not needed |
| decision | true | ollama | nimble | not needed |

Result columns: `family`, `example_function`, `ready`, `provider`, `model`,
`base_url`, `api_key`, `problem`

- `api_key` is `secret`, `environment`, `missing` or `not needed`.
- `ready = true` means that nothing is missing in the configuration. It does
  not prove that the server is running, the key is valid or the model exists.

#### `ai_secrets()`

Description: Lists configured `duckdb_ai` secrets with credential values
redacted.

Example:

```sql
SELECT name, provider, model, base_url, has_api_key
FROM ai_secrets();
```

Result columns: `name`, `provider`, `model`, `base_url`, `scope`, `storage`,
`persistent`, `has_api_key`

#### `CREATE EXTERNAL MODEL` and `ai_models()`

Description: `CREATE EXTERNAL MODEL` registers a non-secret model profile in
DuckDB's local secret catalog. The object stores provider routing, a reference
to a `TYPE duckdb_ai` credential secret, capabilities, and safe JSON options; it
never stores API keys. Existing `profile :=` resolution checks external models
first and then falls back to a credential-secret profile with that name.

Example:

```sql
CREATE OR REPLACE SECRET azure_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'azure',
    API_KEY '...',
    BASE_URL 'https://my-resource.openai.azure.com/openai/v1'
);

CREATE OR REPLACE EXTERNAL MODEL support_model
WITH (
    provider = 'azure',
    model = 'gpt-4o',
    location = 'https://my-resource.openai.azure.com/openai/v1',
    credential = 'azure_ai',
    model_type = 'completion',
    capabilities = 'completion,json_schema',
    options = '{"max_input_tokens":128000,"max_batch_inputs":512,"input_token_price_per_million":2.5,"output_token_price_per_million":10}'
);

SELECT ai_complete('Summarize this ticket.', profile := 'support_model');
SELECT * FROM ai_models();
```

The key is only sent to the scheme, host and port in the `BASE_URL` of its
secret, or to the built-in endpoint of the provider. A `location` on another
host fails before a request is sent.

`credential` is optional. Without it, a model uses the secret of its provider, like
any other call. If the model has a `location`, that secret must belong to the same
scheme, host and port. For another server, name its secret, or the model uses only
environment variables.

Quote option values. An unquoted value is read up to the next `,` or `)` with
its whitespace removed, so `model = gpt-5.6-luna` works but a value containing
spaces must be quoted.

A model stays in memory until DuckDB closes, like a temporary secret, so create it
again after each start. `CREATE OR REPLACE EXTERNAL MODEL` changes one. To remove
one, drop its secret: `DROP SECRET __duckdb_ai_model_support_model`.

Embedding profiles can set `max_batch_inputs`, `max_inputs`,
`max_batch_tokens`, `max_request_bytes`, `context_size`, `max_input_tokens`,
`token_estimate_multiplier`,
`embedding_dimensions`, and `native_batch_support` in `options`. Packing uses
these limits before sending requests and recursively splits provider HTTP 413
responses. Declared embedding dimensions are validated against provider output.
Completion profiles enforce declared input-token and request-byte limits before
issuing an HTTP request. `model_type` accepts `completion`, `embedding` or `decision`.
Decision profiles use `max_batch_inputs`, `max_batch_tokens`, `max_input_tokens`,
`token_estimate_multiplier` and `max_request_bytes` to constrain packing.
A profile alone never opts a non-Jev provider into sharing rows.
Profiles can also set non-negative `input_token_price_per_million` and
`output_token_price_per_million`; an explicit per-call or session price takes
precedence.
An unknown name or an invalid value in `options` is an error.

`ai_models()` result columns: `name`, `provider`, `model`, `location`,
`credential`, `model_type`, `capabilities`, `options`, `max_batch_inputs`,
`max_batch_tokens`, `max_request_bytes`, `context_tokens`,
`embedding_dimensions`, `native_batch_jobs`, input/output token prices,
`storage`, `persistent`, and `validation_status`. A price comes from `options`,
or else from the built-in catalog, as in cost estimates.

#### Endpoint control-plane functions

Description: Optional table functions for an external, asynchronous endpoint
service. Registration and inference never create billable cloud resources.
`ai_provision_endpoint()` defaults to a local dry run. Submission requires both
`dry_run := false` and a positive `max_hourly_cost_usd`; the service is expected
to make operations idempotent and keep cloud credentials server-side.

```sql
SELECT * FROM ai_provision_endpoint('support_model');

SELECT *
FROM ai_provision_endpoint(
    'support_model',
    dry_run := false,
    max_hourly_cost_usd := 5.00
);

SELECT * FROM ai_endpoint_status('operation-id');
SELECT * FROM ai_deprovision_endpoint('support_model');
```

Set `DUCKDB_AI_CONTROL_PLANE_URL` for applied operations and optionally
`DUCKDB_AI_CONTROL_PLANE_TOKEN` for bearer authentication. The normalized result
columns are `operation_id`, `status`, `endpoint_url`,
`estimated_hourly_cost_usd`, `action_required`, and `response`.

#### `ai_model_catalog()`

Lists built-in provider defaults, priced models and known local decision
models without reading credentials or contacting a provider. The catalog
is a snapshot. It does not show account entitlements or installed Ollama
models. You can still supply other compatible model IDs. Use `ai_models()`
for external model profiles created in this database.

```sql
SELECT provider, model, task, is_default, max_batch_rows,
       input_token_price_per_million
FROM ai_model_catalog()
WHERE task = 'decision'
ORDER BY provider, is_default DESC, model;
```

Columns are `provider`, `model`, `task`, `is_default`, `max_batch_rows`,
`input_token_price_per_million`, `output_token_price_per_million`,
`source_url` and `last_reviewed`. Tasks are `completion`, `embedding`,
`decision`, `fields` and `redaction`. A default is the extension fallback
before session or environment overrides. For decisions, `max_batch_rows`
shows the default row limit. Explicit `pack_rows` may raise it, and payload
size, question count or profile limits may reduce it. A NULL price means unknown or inapplicable. Rates are USD per million
tokens. For context windows, special rates and other conditions, consult the
linked source and `ai_model_prices()`.

#### `ai_model_prices()`

Description: Returns the small built-in provider/model pricing catalog used by
opt-in cost estimation.

Example:

```sql
SELECT provider, model, operation, input_token_price_per_million
FROM ai_model_prices();
```

Result columns: `provider`, `model`, `operation`,
`input_token_price_per_million`, `output_token_price_per_million`,
`source_url`, `source_note`, `last_reviewed`

## Asynchronous OpenAI batches

Use a **file-backed DuckDB database** for jobs you want to resume in a new
process. Staging and inspection are local. Submission uploads a JSONL file
and starts a potentially billable [OpenAI Batch job](https://developers.openai.com/api/docs/guides/batch/).
Use a Batch-compatible chat or embedding model. This API has a 24-hour
completion window and can deliver partial results. The extension supports
one text input per request. Typed decisions use [synchronous packing](#ai_decidestate-questions-).

#### `PRAGMA ai_batch_init`

Create `main.ai_batch_jobs` in the current database if absent. Returns no
rows. Use ordinary SQL to stage a bounded list of inputs with unique,
nonempty VARCHAR IDs. Make a separate job per model and task. Allowed
tasks are `completion` and `embedding`.

```sql
PRAGMA ai_batch_init;
INSERT INTO main.ai_batch_jobs (job_key, model, task, inputs)
SELECT 'nightly', 'gpt-6-luna', 'completion',
       list(struct_pack(custom_id := ticket_id::VARCHAR,
                        input := 'Summarize: ' || body) ORDER BY ticket_id)
FROM (SELECT ticket_id, body FROM tickets
      WHERE body IS NOT NULL ORDER BY ticket_id LIMIT 1000)
HAVING count(*) > 0;
```

Staged inputs and imported results are plaintext. Keep job keys unique
and restrict access to this table. Never put secrets in row IDs or prompts.
The provider limit is 50,000 requests and 200 MB per input file. Leave
room for the result file, especially for large embedding vectors. Each
download respects `DUCKDB_AI_MAX_RESPONSE_BYTES` (64 MiB by default).
The job and its results must fit in memory. Split large runs into multiple
bounded jobs.

#### `ai_batch_submit(job_key[, secret := ...])`

Use an OpenAI secret or the process's `OPENAI_API_KEY`. Run submission and
resume in autocommit mode against a trusted database. Each operation commits
checkpoints on a separate connection so closing the client cannot roll back
a saved remote ID. The caller's later SQL errors cannot undo those writes.
A competing submission can upload a spare file. Only the winner of the
checkpoint update creates a remote job.

```sql
SELECT * FROM ai_batch_submit('nightly');
```

Returns one row with `job_key VARCHAR`, `batch_id VARCHAR`, `status VARCHAR`
and `imported BOOLEAN`. A second submission of a known job returns its
checkpoint. Submission needs two HTTP attempts. An enabled
`duckdb_ai_budget_usd`, or a budget for the tenant of the connection, blocks it,
since the provider processes and bills the job independently. Transport attempts count toward the query limit.
Remote tokens and charges are outside the synchronous usage ledger.

#### `ai_batch_status()`

Inspect saved state locally, without polling.

```sql
SELECT job_key, batch_id, status, submitted_rows, imported, failed_rows
FROM ai_batch_status();
```

One row per job also includes `model`, `task`, `input_file_id`,
`config_hash` and `updated_at`. The hash covers the model, task and ordered
inputs. Counts describe staged rows and imported failures. Failed rows are
unknown until import.

#### `ai_batch_resume(job_key[, secret := ...][, remote_id := ...])`

Poll once, using the same account and API base URL as the submitter. Run
again later if the provider is still processing. Completed, failed,
expired or cancelled jobs import available output and error files together.
A repeated resume after import reads the checkpoint without another poll.

```sql
SELECT * FROM ai_batch_resume('nightly');
```

Returns the same four columns as submission. If a submission response was
lost, the checkpoint can show `submitting` with an input file ID and no
batch ID. Resume looks for a unique matching file in the 100 most recent
jobs and verifies its endpoint. If that lookup is inconclusive, find the
matching job in the provider account and pass
`remote_id := 'batch_...'`. The file ID and endpoint must match.
The extension never retries creation automatically. If you have confirmed
that no remote job exists, stage a new key. Check provider file retention
and remove unused uploads according to your data policy.

#### `ai_batch_results(job_key)`

Read the imported rows, joined by ID regardless of file order.

```sql
SELECT custom_id, value, embedding, error FROM ai_batch_results('nightly')
ORDER BY custom_id;
```

Returns `job_key`, `batch_id`, `custom_id`, `value`, `embedding`, `error`,
`provider` and `model`. All are VARCHAR except `embedding DOUBLE[]`.
Failures have NULL values, and `error` has the reason, as for a direct call.
Missing IDs get an error too. If OpenAI rejected the whole job, for example
because the model has no batch support, that error includes the reason.
Duplicate or unexpected IDs abort the import and leave the job available for
another resume.

#### `ai_batch_retry(job_key)`

Prepare only the failed or missing inputs. This returns one row with
`model VARCHAR`, `task VARCHAR` and `inputs STRUCT(custom_id VARCHAR, input VARCHAR)[]`,
or no rows if there is nothing to retry. The following statement stages
work locally. Submit the new key separately after checking the errors.

```sql
INSERT INTO main.ai_batch_jobs (job_key, model, task, inputs)
SELECT 'nightly-retry-1', * FROM ai_batch_retry('nightly');
```

## Named options

Completion functions accept constant named options unless noted otherwise.
`ai_decide` and `ai_jev` accept those that apply to embeddings.
Provider credentials are resolved from environment variables or DuckDB secrets,
not from direct API key arguments.

| Option | Type | Applies to | Description |
| --- | --- | --- | --- |
| `return_result` | `BOOLEAN` | [Supported row functions](#pipeline-results) | Return a typed value, error, provider and model. Default `false`. |
| `model` | `VARCHAR` | Completion, embedding, SQL assistant, aggregate | Provider model name. |
| `provider` | `VARCHAR` | Completion, embedding, SQL assistant, aggregate | Provider name or alias. |
| `profile`, `secret`, `secret_name` | `VARCHAR` | Completion, embedding, SQL assistant, aggregate | DuckDB secret name or profile. |
| `eval`, `eval_run` | `VARCHAR` | `ai_complete` and `ai_decide` with `model := 'auto'` | The name of an evaluation whose qualified model answers, and the approved run to pin. See [`ai_auto`](#ai_autoeval_name-input-run_id). |
| `temperature` | `DOUBLE` | Completion, SQL assistant, aggregate | Optional sampling temperature between 0 and 2. When omitted, the provider or model default is used. It is left out for models that reject it, such as [OpenAI's reasoning models](provider-guides.md#openai), Claude 4.7 and later, and [current Kimi models](provider-guides.md#moonshot-ai--kimi). |
| `system_prompt` | `VARCHAR` | Completion, SQL assistant, aggregate | Optional system message for providers that support chat-style payloads. |
| `max_tokens` | `BIGINT` | Completion, SQL assistant, aggregate | Maximum provider output tokens. Must be greater than 0. OpenAI, Azure, Cloudflare, MiniMax, Moonshot/Kimi, Xiaomi MiMo, and Snowflake requests emit the current `max_completion_tokens` API field; other compatible providers retain `max_tokens`. |
| `base_url` | `VARCHAR` | Completion, embedding, SQL assistant, aggregate | Provider or gateway base URL override. |
| `timeout_seconds` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | HTTP timeout. Must be greater than 0. |
| `connect_timeout_seconds` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | HTTP connection timeout from 1 to 31536000 seconds. It must be less than or equal to the total timeout when a provider call runs. |
| `deadline_ms` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | Most milliseconds that one model call can take, with waiting, retries and fallback models. From 1 to 86400000. See [deadlines](runtime-behavior.md#deadlines). Available from 0.13.0. |
| `fallback` | `VARCHAR` or `VARCHAR[]` | Completion, SQL assistant, aggregate | [External models](#create-external-model-and-ai_models) or secrets to try in order when a model fails, for example `'backup,local'`. See [fallback models](runtime-behavior.md#fallback-models). Available from 0.13.0. |
| `tenant` | `VARCHAR` | Completion, embedding, SQL assistant, aggregate | The customer of this call. Calls of one tenant share a budget, request slots and cached answers. See [ai_tenants](#ai_tenants). Available from 0.13.0. |
| `tenant_budget_usd` | `DOUBLE` | Completion, embedding, SQL assistant, aggregate | Most USD that the requests of one tenant can cost until the database closes. `0` blocks new calls. |
| `tenant_max_concurrent_requests` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | Requests of one tenant at the same time, from 0 to 64. `0` removes the limit. |
| `retry_count` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | Retry count from 0 to 10 for curl failures and retryable HTTP status codes. Retries honor `Retry-After` on 429/5xx responses when present. Without it, [brief failures are retried twice](runtime-behavior.md#cancellation-and-retries). |
| `retry_backoff_ms` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | Base retry backoff from 0 to 60000 milliseconds; exponential jitter is added per retry. |
| `max_concurrent_requests` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | Per-database request concurrency cap from 0 to 64. Queries that wait for a slot take turns. |
| `min_request_interval_ms` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | Per-database minimum interval between provider request starts. |
| `token_limit_per_minute` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | Per-database estimated token cap per rolling minute. `0` disables the token cap. |
| `cache` | `BOOLEAN` | Completion, embedding, SQL assistant, aggregate | Enables the current database instance's in-memory response cache for successful provider responses. |
| `cache_namespace` | `VARCHAR` | Model calls and generated SQL | Separate local cache keys by job or revision. Up to 256 bytes. Does not enable caching or change the outgoing body. |
| `cache_ttl_seconds` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | Optional response-cache expiration from 0 to 31536000 seconds. `0` means entries do not expire by age. The `DUCKDB_AI_CACHE_TTL_SECONDS` environment variable sets the default. |
| `cache_max_entries` | `BIGINT` | Completion, embedding, SQL assistant, aggregate | Maximum in-memory response-cache entries from 0 to 1000000. `0` disables response-cache storage. The `DUCKDB_AI_CACHE_MAX_ENTRIES` environment variable sets the default. |
| `prompt_cache` | `BOOLEAN` | Completion, task wrappers, SQL assistant, aggregate | Emits provider-side prompt-cache controls where supported. OpenAI requests include a stable `prompt_cache_key`; GPT-5.6 and GPT-6 requests also mark the stable system-message prefix with an explicit cache breakpoint. Anthropic requests attach ephemeral cache control to the system prompt; xAI requests send `x-grok-conv-id`. The `DUCKDB_AI_PROMPT_CACHE` environment variable enables this by default. |
| `allowed_hosts` | `VARCHAR` | Completion, embedding, SQL assistant, aggregate | Comma-separated provider/logging host allowlist. Entries may be hostnames, `host:port`, full URLs, `*.example.com`, or `*`. An entry with a port allows only that port. |
| `on_error` | `VARCHAR` | Completion, embedding, SQL assistant, aggregate | Error handling mode: `fail`, `null`, or `capture`. `capture` is used by `ai_try_complete`; scalar/table functions that cannot return an error field use `NULL` behavior. |
| `fail_on_error` | `BOOLEAN` | Completion, embedding, SQL assistant, aggregate | Compatibility alias: `true` maps to `on_error := 'fail'`, `false` maps to `on_error := 'null'`. |
| `response_format` | `VARCHAR` | Completion, SQL assistant, aggregate | `text`, `json_object` for JSON without a schema, or `json_schema` together with `response_schema`. [Response schemas](provider-guides.md#response-schemas) describes what each provider receives. Poe's Chat Completions API ignores this field, so non-text formats are rejected for that provider. |
| `response_schema`, `json_schema` | `VARCHAR` | Completion, SQL assistant, aggregate | JSON Schema object for provider-enforced structured output where supported, including OpenAI-compatible APIs, Anthropic, Cohere, llama.cpp, and Ollama. The extension [adapts it to the provider](provider-guides.md#response-schemas). `ai_complete_json`, `ai_complete_record` and `ai_extract_record` also validate the response locally; `ai_complete`, `ai_try_complete` and `ai_agg` return the text as received. Poe is excluded because its Chat Completions API ignores `response_format`. |
| `api` | `VARCHAR` | `ai_provider_call` | The API of the provider that receives the JSON body, `chat` by default. See [native provider JSON](#native-provider-json). |
| `request_options` | `VARCHAR` | Completion, SQL assistant, aggregate | JSON object with provider-native fields, such as `reasoning_effort`, that the extension adds to the request. See [native provider JSON](#native-provider-json). |
| `input_token_price_per_million` | `DOUBLE` | Completion, embedding, SQL assistant, aggregate | Manual input-token price for cost estimation. |
| `output_token_price_per_million` | `DOUBLE` | Completion, SQL assistant, aggregate | Manual output-token price for cost estimation. |
| `use_builtin_model_prices` | `BOOLEAN` | Completion, embedding, SQL assistant, aggregate | Enables lookup from `ai_model_prices()` when manual prices are not supplied. |
| `log_format` | `VARCHAR` | Completion, embedding, SQL assistant, aggregate | `generic`, `json`, `generic_json`, `otlp`, or `otlp_json`. |
| `log_tags` | `VARCHAR` | Completion, embedding, SQL assistant, aggregate | Tags that identify the app, job or customer, for example `'customer=42'`. Shown in `ai_usage()` and copied into usage logs. Do not include secrets. |
| `log_sample_rate` | `DOUBLE` | Completion, embedding, SQL assistant, aggregate | Stable sampling rate from 0 to 1. |
| `log_include_text` | `BOOLEAN` | `ai_complete_record`; all families through `duckdb_ai_log_include_text` or `DUCKDB_AI_LOG_INCLUDE_TEXT` | Include prompt/output text in outbound usage logs. Defaults to false. |
| `log_strict` | `BOOLEAN` | `ai_complete_record`; all families through `duckdb_ai_log_strict` or `DUCKDB_AI_LOG_STRICT` | Post outbound usage logs synchronously and fail the SQL query when logging fails. Without strict logging, outbound logs are queued asynchronously on a best-effort basis. |

See [Runtime behavior](runtime-behavior.md) for the execution semantics behind
volatility, per-database state, concurrency, cancellation, retries, response
caching, and egress allowlisting.

SQL assistant table functions also accept:

| Option | Type | Description |
| --- | --- | --- |
| `schema_context`, `schema` | `VARCHAR` | Prompt context to use instead of generated local catalog context. |
| `include_tables` | `VARCHAR[]` | Limit generated local catalog context to matching tables. |
| `exclude_tables` | `VARCHAR[]` | Remove matching tables from generated local catalog context. |
| `sample_rows` | `BIGINT` | Include up to 100 sample rows per local table. |
| `dbt_manifest` | `ANY` | dbt `semantic_manifest.json` content, supplied as JSON text or a nested DuckDB value. Requires `include_tables`; only matching semantic models and their metrics are rendered. `dbt_manifest_json` is an alias. |
| `mode` | `VARCHAR` | `ai_fix_sql` only. `query` or `full` rewrites the full query; `line` rewrites one error line. |
| `error` | `VARCHAR` | `ai_fix_sql` only. Error text included in the correction prompt; in line mode it also identifies the target line. Without an explicit `mode`, passing `error` without `fix_attempts` selects line mode. |
| `fix_attempts` | `BIGINT` | `ai_sql`, `ai_query_data`, and `ai_fix_sql` query mode. Number of bind-verified self-correction rounds from 0 to 5. Default 0 keeps single-shot behavior. |

Aggregate functions also accept:

| Option | Type | Description |
| --- | --- | --- |
| `instruction`, `task` | `VARCHAR` | Constant instruction for `ai_agg`. |
| `separator` | `VARCHAR` | Separator inserted between grouped input values. |
| `max_context_chars` | `BIGINT` | Maximum grouped text sent to the model in one request, in Unicode characters. |
| `overflow_policy` | `VARCHAR` | `hierarchical` (default) recursively reduces every input, while `error` rejects groups that exceed `max_context_chars`. |

`ai_classify()`, `ai_classify_labels()` and `ai_classify_result()` also accept:

| Option | Type | Description |
| --- | --- | --- |
| `label_descriptions` | `VARCHAR` | Constant label semantics, commonly encoded as JSON. |
| `instructions` | `VARCHAR` | Constant global classification rules. |
| `examples` | `VARCHAR` | Constant few-shot examples, commonly encoded as JSON. |

`ai_build_classifier()` accepts `optimization := 'minimize_cost'`,
`sample_size`, `quality_threshold`, `confidence_margin`, `embedding_model`,
`embedding_provider`, and `embedding_profile`. `ai_classify_optimized()` accepts
`fallback_profile` plus completion options for the uncertain-row fallback. In both
functions, options that are not about the model, its server, its price or errors,
such as `tenant`, `allowed_hosts`, `cache` and `log_tags`, also apply to the
embedding requests.

## Provider settings and secrets

Supported provider names and aliases are:

| Provider | Aliases | Completion support | Embedding support | Default completion model |
| --- | --- | --- | --- | --- |
| `ollama` | none | Yes | Yes | `llama3.2` |
| `openai` | none | Yes | Yes | `gpt-5.6-luna` |
| `azure` | `azure_openai`, `azure-openai` | Yes | Yes | `gpt-5.6-luna` |
| `anthropic` | `claude` | Yes | No | `claude-haiku-5-5` |
| `bedrock` | `aws`, `aws_bedrock`, `amazon_bedrock`, `bedrock_mantle` | Yes | No | `openai.gpt-oss-120b` |
| `cerebras` | `cerebras_cloud` | Yes | No | `gpt-oss-120b` |
| `cloudflare` | `workers_ai`, `cloudflare_workers_ai`, `cloudflare_ai` | Yes | Yes | `@cf/zai-org/glm-4.7-flash` |
| `cohere` | `cohere_ai` | Yes | Yes | `command-a-plus-05-2026` |
| `dashscope` | `qwen`, `alibaba`, `alibaba_cloud`, `alibaba_model_studio`, `model_studio` | Yes | Yes | `qwen-plus` |
| `databricks` | `mosaic`, `mosaic_ai`, `databricks_ai` | Yes | No | `databricks-gpt-oss-120b` |
| `deepinfra` | `deepinfra_ai` | Yes | Yes | `meta-llama/Meta-Llama-3.1-8B-Instruct-Turbo` |
| `deepseek` | none | Yes | No | `deepseek-flash` |
| `fireworks` | `fireworks_ai` | Yes | Yes | `accounts/fireworks/models/glm-5p3-flash` |
| `gemini` | `gcp`, `google`, `google_gemini` | Yes | Yes | `gemini-3.8-flash` |
| `groq` | `groqcloud`, `groq_cloud` | Yes | No | `openai/gpt-oss-20b` |
| `huggingface` | `hf`, `hugging_face`, `huggingface_hub`, `hf_inference` | Yes | No | `openai/gpt-oss-120b` |
| `hunyuan` | `tencent`, `tencent_hunyuan` | Yes | No | `hy3` |
| `minimax` | `mini_max` | Yes | No | `MiniMax-M3.1-Flash` |
| `mimo` | `xiaomi`, `xiaomi_mimo` | Yes | No | `mimo-v2.6-flash` |
| `mistral` | none | Yes | Yes | `mistral-small-latest` |
| `moonshot` | `kimi`, `moonshot_ai`, `kimi_api` | Yes | No | `kimi-k3` |
| `nebius` | `nebius_ai`, `nebius_token_factory`, `token_factory` | Yes | No | `Qwen/Qwen3-30B-A3B-Instruct-2507` |
| `nvidia` | `nvidia_nim`, `nim` | Yes | No | `nvidia/nemotron-3-super-120b-a12b` |
| `openrouter` | none | Yes | Yes | `openai/gpt-5.6-luna` |
| `perplexity` | `pplx` | Yes | No | `sonar` |
| `poe` | `poe_api` | Yes | No | `GPT-5.4` |
| `qianfan` | `baidu`, `baidu_qianfan`, `ernie`, `wenxin` | Yes | No | `ernie-5.1` |
| `sambanova` | `sambanova_ai`, `samba_nova`, `sambacloud`, `samba_cloud` | Yes | No | `MiniMax-M3.1-Flash` |
| `siliconflow` | `silicon_flow` | Yes | No | `Qwen/Qwen2.5-72B-Instruct` |
| `snowflake` | none | Yes | No | `claude-sonnet-4-5` |
| `stepfun` | `step`, `step_fun`, `stepfun_ai` | Yes | No | `step-3.5-flash` |
| `together` | `together_ai` | Yes | With `model :=` | `Qwen/Qwen3.5-9B` |
| `vercel` | `vercel_ai_gateway`, `vercel_gateway`, `ai_gateway` | Yes | Yes | `openai/gpt-5.6-luna` |
| `vertex` | `google_vertex`, `vertex_ai`, `gcp_vertex` | Yes | No | `google/gemini-3.8-flash` |
| `volcengine` | `volcano`, `volcano_engine`, `volcengine_ark`, `doubao`, `ark` | Yes | No | `doubao-seed-2-1-pro-260628` |
| `xai` | `x.ai`, `x-ai`, `grok` | Yes | No | `grok-4.6` |
| `zai` | `zhipu` | Yes | Yes | `glm-4.7-flash` |
| `openai_privacy_filter` | `privacy_filter`, `pii_filter`, `opf` | Redaction only | No | `openai/privacy-filter` |
| `openai_compatible` | `local`, `openai-compatible`, `local_openai`, `local-models`, `local_models` | Yes | Yes | `gpt-4o-mini` |
| `llamacpp` | `llama.cpp`, `llama-cpp`, `llama_cpp`, `llama-server`, `llama_server` | Yes | Yes | `default` (llama-server answers with its loaded model) |
| `typesafe` | `jev` | Decisions only (`ai_decide`, `ai_jev`, `ai_classify`, `ai_filter`) | No | `jev-latest` |
| `systemone` | `system_one`, `decision` | Decisions only (`ai_decide`) | No | none; pass `model :=` or set `SYSTEMONE_MODEL` |

Most multi-word aliases also accept a hyphen in place of the underscore, for
example `aws-bedrock` or `together-ai`. Names are case-insensitive.

### Session and database settings

Use session settings for repeated calls in one connection. For example,
these defaults send calls to OpenAI and enable the local response cache.

```sql
SET duckdb_ai_provider = 'openai';
SET duckdb_ai_model = 'gpt-5.6-luna';
SET duckdb_ai_embedding_model = 'text-embedding-3-small';
SET duckdb_ai_base_url = 'https://api.openai.com/v1';
SET duckdb_ai_timeout_seconds = 120;
SET duckdb_ai_allowed_hosts = 'api.openai.com,collector.example';
SET duckdb_ai_cache = true;
```

A matching named option on a call overrides its session default. The
[shared spending budget](#ai_budget) applies across connections in the
database instance. Inspect your installed settings and defaults locally.

```sql
SELECT name, input_type, description FROM duckdb_settings()
WHERE starts_with(name, 'duckdb_ai_') ORDER BY name;
```

| Setting | Type | Description |
| --- | --- | --- |
| `duckdb_ai_provider` | `VARCHAR` | Default provider. |
| `duckdb_ai_model` | `VARCHAR` | Global default model. |
| `duckdb_ai_completion_model` | `VARCHAR` | Default model for completion functions. |
| `duckdb_ai_task_model` | `VARCHAR` | Default model for text task functions. |
| `duckdb_ai_aggregate_model` | `VARCHAR` | Default model for aggregate functions. |
| `duckdb_ai_sql_assistant_model` | `VARCHAR` | Default model for SQL assistant functions. |
| `duckdb_ai_embedding_model` | `VARCHAR` | Default model for embedding functions. |
| `duckdb_ai_base_url` | `VARCHAR` | Provider base URL override for text and embedding calls. `ai_decide` ignores it and uses the provider's own endpoint, unless a secret or `base_url := ...` names another one. |
| `duckdb_ai_allowed_hosts` | `VARCHAR` | Comma-separated provider and logging host allowlist. Empty allows all hosts that the `DUCKDB_AI_ALLOWED_HOSTS` environment variable allows; it can narrow that variable but not widen it. |
| `duckdb_ai_timeout_seconds` | `BIGINT` | HTTP timeout in seconds. `0` uses the extension default. |
| `duckdb_ai_connect_timeout_seconds` | `BIGINT` | Connection timeout from 1 to 31536000 seconds. |
| `duckdb_ai_retry_count` | `BIGINT` | Retries from 0 to 10 for transport failures and retryable HTTP statuses. `-1`, the default, [retries brief failures twice](runtime-behavior.md#cancellation-and-retries). |
| `duckdb_ai_retry_backoff_ms` | `BIGINT` | Base retry backoff from 0 to 60000 milliseconds. |
| `duckdb_ai_budget_usd` | `DOUBLE` | Shared database spending limit for priced requests. `-1` disables it and `0` blocks new calls. See [ai_budget](#ai_budget). |
| `duckdb_ai_deadline_ms` | `BIGINT` | Default [`deadline_ms`](runtime-behavior.md#deadlines). `-1` has no deadline. |
| `duckdb_ai_fallback` | `VARCHAR` | Default [`fallback`](runtime-behavior.md#fallback-models), for example `'backup,local'`. |
| `duckdb_ai_tenant` | `VARCHAR` | Default `tenant`. Set it per connection with `SET SESSION`, and again when a pooled connection changes customer. [`PRAGMA ai_lock_tenant`](#pragma-ai_lock_tenant) sets one that SQL cannot change. |
| `duckdb_ai_tenant_budget_usd` | `DOUBLE` | Spending limit for each tenant. `-1` disables it and `0` blocks new calls. See [ai_tenants](#ai_tenants). |
| `duckdb_ai_tenant_max_concurrent_requests` | `BIGINT` | Concurrent requests for each tenant, from 0 to 64. `0` and `-1` remove the limit. |
| `duckdb_ai_max_requests_per_query` | `BIGINT` | Maximum model HTTP attempts in one query, including retries and splits. `-1` is unlimited. `0` allows only reuse. |
| `duckdb_ai_stop_after_failures` | `BIGINT` | Stop new calls after consecutive terminal network, authentication, rate limit or server failures in one query. `0` disables this. See [query limits](runtime-behavior.md#limit-requests-per-query). |
| `duckdb_ai_max_concurrent_requests` | `BIGINT` | Concurrent provider requests from 0 to 64. `0` removes the explicit cap; each chunk then uses up to 8 workers. Queries that wait for a slot take turns. |
| `duckdb_ai_min_request_interval_ms` | `BIGINT` | Minimum interval between request starts, from 0 to 60000 milliseconds. |
| `duckdb_ai_token_limit_per_minute` | `BIGINT` | Estimated token cap per rolling minute. `0` disables the limit. |
| `duckdb_ai_on_error` | `VARCHAR` | Error handling: `fail`, `null`, or `capture`. |
| `duckdb_ai_response_format` | `VARCHAR` | Default response format: `text`, `json_object`, or `json_schema`. It applies to `ai_complete`, `ai_try_complete`, `ai_complete_json`, `ai_chat`, `ai_chat_stream`, `ai_chat_start`, `ai_agg` and `ai_completion_request_json`. The other functions have an output format of their own. |
| `duckdb_ai_response_schema` | `VARCHAR` | Default JSON Schema object for the same functions. |
| `duckdb_ai_cache` | `BOOLEAN` | Cache successful provider responses in the current DuckDB instance. |
| `duckdb_ai_cache_max_entries` | `BIGINT` | Response-cache entries from 0 to 1000000. `0` disables cache storage. |
| `duckdb_ai_cache_ttl_seconds` | `BIGINT` | Response-cache entry age from 0 to 31536000 seconds. `0` disables age expiry. |
| `duckdb_ai_prompt_cache` | `BOOLEAN` | Send provider-side prompt-cache hints where supported. |
| `duckdb_ai_input_token_price_per_million` | `DOUBLE` | Input token price for estimated usage cost. `-1` disables manual pricing. |
| `duckdb_ai_output_token_price_per_million` | `DOUBLE` | Output token price for estimated usage cost. `-1` disables manual pricing. |
| `duckdb_ai_use_builtin_model_prices` | `BOOLEAN` | Estimate cost from the built-in `ai_model_prices()` catalog. |
| `duckdb_ai_log_endpoint` | `VARCHAR` | HTTP endpoint for privacy-minimized usage logs. |
| `duckdb_ai_log_format` | `VARCHAR` | Usage log payload format: `generic_json` (aliases `generic`, `json`) or `otlp_json` (alias `otlp`). |
| `duckdb_ai_log_tags` | `VARCHAR` | Tags shown in `ai_usage()` and included in usage logs. Set it per connection with `SET SESSION`. |
| `duckdb_ai_log_sample_rate` | `DOUBLE` | Usage log sampling rate from 0 to 1. |
| `duckdb_ai_log_include_text` | `BOOLEAN` | Include prompt and response text in usage logs. |
| `duckdb_ai_log_strict` | `BOOLEAN` | Fail the SQL query when usage log delivery fails. |

`duckdb_ai_model` is the global model fallback. Family-specific model settings
override it for their function groups, while per-call `model := ...` still takes
highest precedence:

| Setting | Applies to |
| --- | --- |
| `duckdb_ai_completion_model` | `ai_complete`, `ai_try_complete`, `ai_complete_json`, `ai_complete_record`, `ai_extract_record`, `ai_chat`, `ai_chat_stream`, `ai_chat_start`, `ai_completion_request_json`, `ai_rerank`, `ai_score` |
| `duckdb_ai_task_model` | `ai_summarize`, `ai_sentiment`, `ai_fix_grammar`, `ai_redact`, `ai_translate`, `ai_classify`, `ai_classify_labels`, `ai_classify_result`, `ai_extract`, `ai_filter`, `ai_prep_search` with `enrich := true`, classifier labeling and fallback |
| `duckdb_ai_aggregate_model` | `ai_agg`, `ai_summarize_agg` |
| `duckdb_ai_sql_assistant_model` | `ai_sql`, `ai_query_data`, `ai_explain_sql`, `ai_fix_sql` |
| `duckdb_ai_embedding_model` | `ai_embed`, `ai_embedding_request_json`, `ai_similarity`, `ai_build_classifier`, `ai_classify_optimized` |

### How provider and model settings combine

The first matching value wins.

1. Per-call `provider := ...` and `model := ...`
2. External model selected through `profile := ...`
3. Session settings: the matching function-family model setting, then
   `duckdb_ai_provider` and `duckdb_ai_model`
4. `AI_PROVIDER` and `MODEL` stored in a `TYPE duckdb_ai` secret (named with
   `secret := ...`, or found by provider scope). A secret only fills what the
   steps above left unset, but it always supplies the API key.
5. Provider environment variables, such as `OPENAI_MODEL`, then
   `DUCKDB_AI_MODEL`. Embedding calls first try `OPENAI_EMBEDDING_MODEL` (the
   provider name in capitals, then `_EMBEDDING_MODEL`) and
   `DUCKDB_AI_EMBEDDING_MODEL`.
6. Provider default model

If steps 1 to 4 name no provider, it comes from `DUCKDB_AI_PROVIDER`, and
otherwise is a local Ollama server. The secret of that provider applies too.

`SELECT * FROM ai_config();` shows the result of these rules for each kind of
call. API keys and base URLs follow the same idea: a value in the call or
secret wins, then the provider's own variables, then the generic
`DUCKDB_AI_API_KEY` and `DUCKDB_AI_BASE_URL`.

A secret for a different provider than the resolved one is skipped, or raises
an error when it was named with `secret :=`. If session settings select Ollama
and you call a hosted model through a secret, pass `provider := ...` and
`model := ...` on the call or `RESET duckdb_ai_provider; RESET duckdb_ai_model;`
first. `ai_decide` and `ai_jev` resolve models differently; see
[`ai_decide`](#ai_decidestate-questions-).

Runtime defaults when nothing is set: a 120-second total timeout per request
(`DUCKDB_AI_TIMEOUT_SECONDS` overrides it), two
[retries of brief failures](runtime-behavior.md#cancellation-and-retries), and up to
8 concurrent requests per execution chunk.

### Named secrets

Provide `OPENAI_API_KEY` to the process before starting DuckDB. This example
keeps the provider and model in a named secret. The final query sends a
prompt to OpenAI and can incur charges.

```sql
CREATE OR REPLACE SECRET openai_ai (
    TYPE duckdb_ai,
    AI_PROVIDER 'openai',
    MODEL 'gpt-5.6-luna'
);

SELECT ai_complete('hello', secret := 'openai_ai');
```
