# <img src="website/static/img/duck.svg" width="48" alt=""> DuckDB AI

**Run models on your data with SQL.** The `ai` extension turns rows into labels,
probabilities, typed records and embeddings. Use a local model or a hosted API.
With reviewed examples, DuckDB can also choose the cheapest model that meets
your quality requirements.

[Get started](https://leonardovida.github.io/duckdb-ai/docs) ·
[SQL reference](https://leonardovida.github.io/duckdb-ai/docs/functions) ·
[Providers](docs/provider-guides.md) ·
[Cookbooks](docs/cookbooks/index.md) ·
[Releases](https://github.com/leonardovida/duckdb-ai/releases)

[![CI](https://github.com/leonardovida/duckdb-ai/actions/workflows/MainDistributionPipeline.yml/badge.svg)](https://github.com/leonardovida/duckdb-ai/actions/workflows/MainDistributionPipeline.yml)
[![Latest release](https://img.shields.io/github/v/release/leonardovida/duckdb-ai)](https://github.com/leonardovida/duckdb-ai/releases/latest)
[![MIT license](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

## Try it without an API key

In [DuckDB 2.0](https://duckdb.org/install/), install the community extension
once and load it in your session. This query splits text locally. It needs no
model server and sends no text to a provider.

```sql
INSTALL ai FROM community;
LOAD ai;

SELECT chunk_index, trim(chunk) AS sentence
FROM ai_generate_chunks('My invoice was wrong. Please refund it.',
                        chunk_size := 24, overlap_percent := 0)
ORDER BY chunk_index;
```

| chunk_index | sentence |
| ---: | --- |
| 0 | My invoice was wrong. |
| 1 | Please refund it. |

> [!NOTE]
> The community package and GitHub releases ship separately. Check your
> installed version before using newer examples. For Python, upgrades or a
> pinned release, see [installation](docs/installation.md).

```sql
SELECT extension_version AS ai_version,
       EXISTS (FROM duckdb_functions() WHERE function_name = 'ai_eval') AS has_evals
FROM duckdb_extensions() WHERE extension_name = 'ai';
```

## Run your first model

### Use Ollama locally

Start [Ollama](https://ollama.com/download) and run `ollama pull llama3.2`
in a terminal. In the same DuckDB session, classify two tickets.

```sql
SELECT message,
       ai_classify(message, ['billing', 'support'],
                   provider := 'ollama', model := 'llama3.2') AS team
FROM (VALUES ('I was charged twice.'), ('I cannot sign in.')) t(message);
```

The result has a message and a single label per row. A model might route the
first to `billing` and the second to `support`. Inspect the actual calls with
`SELECT * FROM ai_usage_summary();`.

### Connect a hosted provider

Make `OPENAI_API_KEY` available to the process before starting DuckDB.
This query sends one message to OpenAI and can incur charges.

```sql
LOAD ai;
SELECT ai_classify('I was charged twice.', ['billing', 'support'],
                   provider := 'openai', model := 'gpt-5.6-luna') AS team;
```

Keep credentials in the environment or a DuckDB secret of type `duckdb_ai`.
The [provider matrix](docs/provider-guides.md#provider-matrix) covers Anthropic,
Gemini, Bedrock, OpenRouter, local gateways and other endpoints.
[Preview requests](docs/index.md#preview-a-request-without-a-model) before sending real data.

**Not working?** `SELECT * FROM ai_config();` shows which provider, model and
key source each kind of call uses and what is missing, without calling a
provider (from 0.12.0). See [troubleshooting](docs/troubleshooting.md) for common errors.

## Choose a workflow

**Labeling a whole table?** `ai_enrich` saves one result per row. Run it again
and it calls the model only for new, changed or failed rows (after 0.12.0):

```sql
FROM ai_enrich('tickets', key := 'id', input := 'message',
               task := 'classify', labels := ['billing', 'support'],
               target := 'ticket_labels', dry_run := true);
```

The dry run shows the number of calls. Remove `dry_run` to start. `task` accepts
the name of [any row function](docs/functions.md#ai_enrichsource-), such as `extract_record`,
`embed` or `summarize`.

Building a pipeline, an application or a dashboard? [Choose your setup](docs/choose-your-setup.md)
has the recommended settings and SQL for each.

| I want to… | Start with | What I get |
| --- | --- | --- |
| [Label, filter or summarize rows](docs/cookbooks/support-ticket-enrichment.md) | `ai_classify`, `ai_filter`, `ai_summarize` | A label, boolean or text |
| [Route cases by confidence](docs/cookbooks/decision-routing.md) | `ai_decide` | Choices and probabilities in a `STRUCT` |
| [Extract fields from documents](docs/cookbooks/structured-triage-records.md) | `ai_extract_record` | Typed fields from a JSON Schema |
| [Search by meaning](docs/cookbooks/support-ticket-similarity.md) | `ai_embed`, `ai_similarity` | Vectors and similarity scores |
| [Build a chatbot for your customers](docs/cookbooks/customer-chat.md) | `ai_chat`, `ai_chat_stream` | Answers with sources and limits per customer |
| [Ask about tables](docs/cookbooks/sql-assistant.md) | `ai_schema_prompt`, `ai_sql` | Schema context and SQL to review |
| [Choose a model on my data](docs/cookbooks/automatic-evals.md) | `ai_eval`, `ai_auto` | A qualified route and per-row results |
| [Review agent behavior](docs/cookbooks/trace-evaluations.md) | `ai_trace_questions`, `ai_eval_report` | Sampled questions and outcome scores |
| [Keep a table of results up to date](docs/choose-your-setup.md#pipelines) | `ai_enrich` | Saved results, without paying twice |
| [Run a large job at a lower price](docs/functions.md#asynchronous-openai-batches) | OpenAI Batch | Results within hours |

## Use typed results in a pipeline

On **0.10.0 or later**, add `return_result := true` to a supported row
function. Save the result once so reading several fields or retrying failures
doesn't repeat successful calls. This example uses the local model above.

```sql
CREATE TEMP TABLE routed AS
SELECT id, ai_classify(message, ['billing', 'support'],
                       provider := 'ollama', model := 'llama3.2',
                       return_result := true) AS r
FROM (VALUES (1, 'Charged twice.'), (2, 'Login failed.'), (3, NULL)) t(id, message);

SELECT id, r.value AS team, r.error, r.provider, r.model
FROM routed ORDER BY id;
```

`r.value` keeps the function's SQL type. A failed call has `r.error`.
A skipped NULL input has `r IS NULL`. [See all supported functions](docs/functions.md#pipeline-results).

## Let your evals choose a model

On **0.11.0 or later**, start with two columns, `input` and `expected`.
Try this in a fresh DuckDB session after `LOAD ai`. The preview makes
**no model calls**.

```sql
CREATE TABLE demo_triage AS
SELECT * FROM (VALUES
    ('Charged twice.',       'billing'),
    ('I cannot sign in.',    'support'),
    ('Please resend my bill.', 'billing'),
    ('My export failed.',    'support')
) t(input, expected);

SELECT model, dev_cases, holdout_cases, max_new_calls, reason
FROM ai_eval('demo_triage', provider := 'openai', grader := 'normalized',
             prompt := 'Reply billing or support. Message: {{input}}',
             dry_run := true);
```

Expect two candidates and `insufficient cases in dev or holdout`. Four
examples show the mechanics. The defaults require at least ten reviewed
cases per split. [Run the complete example](docs/cookbooks/automatic-evals.md)
to compare candidates and check the cheapest eligible finalist on a holdout.

Once a model qualifies, use `ai_auto('demo_triage', message)` on new rows.
If no model qualifies, serving stops. Changed cases trigger incremental
evaluation by default. Teams can [pin an approved run](docs/evaluation-architecture.md#controlled-deployments)
for a controlled rollout or rollback.

Have production traces? [Import OpenTelemetry exports](docs/cookbooks/trace-evaluations.md)
into DuckDB, DuckLake or Iceberg. Sample common questions and failures.
Review any model-generated reference answers before using them as labels.

## Before you scale up

- [Limit calls and spending](docs/cookbooks/batch-planning.md). Bound the input
  **before** calling a model. Prices and token budgets are estimates.
- [Choose what to cache](docs/runtime-behavior.md). Packed rows share model
  context. Keep unrelated tenants separate.
- [Check what leaves DuckDB](docs/security-data-flow.md). Even redaction can
  send raw input to a provider. Review generated SQL and restrict access.
- [Use the agent guide](docs/agent-guide.md) or give your tools the
  [plain-text documentation](https://leonardovida.github.io/duckdb-ai/llms-full.txt).

## Build from source

Follow the [pinned build instructions](docs/installation.md#build-a-pinned-release-from-source)
or [contribute on main](CONTRIBUTING.md). See [AGENTS.md](AGENTS.md) for
repository conventions and [SECURITY.md](SECURITY.md) for reporting issues.

[Changelog](CHANGELOG.md) · [MIT license](LICENSE)
