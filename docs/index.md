---
slug: /
title: "Get started with DuckDB AI"
sidebar_label: "Get started"
description: "Install the ai extension, inspect a model request locally, classify support tickets and check usage in DuckDB SQL."
---

# Get started with DuckDB AI

In this walkthrough you'll split a support ticket, inspect the exact text
a provider would receive, then classify two tickets with a local model.
**The first two steps need only DuckDB.** You can stop there without an API
key or a model server.

## Install

Open the [DuckDB CLI](https://duckdb.org/install/) for DuckDB 2.0. Install
the community package once and load it in your session. For Python or a
specific release, see [installation and upgrades](installation.md).

```sql
INSTALL ai FROM community;
LOAD ai;

SELECT version() AS duckdb, extension_version AS ai, loaded
FROM duckdb_extensions() WHERE extension_name = 'ai';
```

Look for one row with `loaded = true`. The two version numbers refer to
different things. `duckdb` is the database engine and `ai` is this extension.

## Preview a request without a model

First, split a ticket at a sentence boundary. Then build an embedding
request for each part. Both functions run locally. Only the installation
step above needs to download a package.

```sql
SELECT chunk_index, trim(chunk) AS sentence,
       ai_embedding_request_json(trim(chunk), provider := 'ollama',
                                 model := 'nomic-embed-text') AS request_body
FROM ai_generate_chunks('My invoice was wrong. Please refund it.',
                        chunk_size := 24, overlap_percent := 0)
ORDER BY chunk_index;
```

| chunk_index | sentence | request_body |
| ---: | --- | --- |
| 0 | My invoice was wrong. | `{"model":"nomic-embed-text","input":"My invoice was wrong."}` |
| 1 | Please refund it. | `{"model":"nomic-embed-text","input":"Please refund it."}` |

The preview shows the request shape. To generate actual vectors later,
use [`ai_embed`](functions.md#embedding-functions) with an installed embedding
model. A single embedding request can include several inputs.

## First query

For this step, start [Ollama](https://ollama.com/download) on your machine.
If you use the command line, run `ollama serve` in a separate terminal and
leave it running. Download the chat model in another terminal.

```sh
ollama pull llama3.2
```

Back in DuckDB, set the provider and model for this session, then classify
two synthetic messages. This step **calls Ollama**.

```sql
SET duckdb_ai_provider = 'ollama';
SET duckdb_ai_model = 'llama3.2';

CREATE TEMP TABLE demo_tickets AS
SELECT * FROM (VALUES
    (1, 'I was charged twice.'),
    (2, 'I cannot sign in.')
) t(id, message);

CREATE TEMP TABLE demo_routes AS
SELECT id, message, ai_classify(message, ['billing', 'support']) AS team
FROM demo_tickets;

SELECT * FROM demo_routes ORDER BY id;
```

An example result is shown below. The model chooses a label for each row.

| id | message | team |
| ---: | --- | --- |
| 1 | I was charged twice. | billing |
| 2 | I cannot sign in. | support |

The temporary table keeps the results until you close the connection.
Filter it, join it or inspect usage without repeating inference.

```sql
SELECT team, count(*) AS tickets FROM demo_routes GROUP BY team ORDER BY team;
SELECT function_name, provider, model, elapsed_ms
FROM ai_usage() WHERE function_name = 'ai_classify';
```

If the call fails, `SELECT * FROM ai_config();` shows the provider, model and
URL in use and anything that is missing. The error message says how to
continue, and [troubleshooting](troubleshooting.md) covers the common cases.
For a hosted endpoint, start a clean session
and follow the [provider guide](provider-guides.md). Hosted requests can
send your input off the machine and incur charges.

## Check which examples you can run

These docs track the source on `main`. GitHub releases can reach the
[community catalog](https://duckdb.org/community_extensions/extensions/ai)
later. Check the actual functions in your session before starting a job.

```sql
SELECT DISTINCT function_name FROM duckdb_functions()
WHERE function_name IN ('ai_classify', 'ai_decide', 'ai_model_catalog',
                        'ai_eval', 'ai_auto', 'ai_trace_questions')
ORDER BY function_name;
```

| Goal | Start here |
| --- | --- |
| Work with your own data | [Try the cookbooks](cookbooks/index.md) |
| Build a pipeline, application or dashboard | [Choose your setup](choose-your-setup.md) |
| Look up a function or its return type | [SQL reference](functions.md) |
| Get a label and a confidence score | [Decision routing](cookbooks/decision-routing.md) |
| Keep typed values and errors together | [Pipeline results](functions.md#pipeline-results), from 0.10.0 |
| Choose a cheaper model on reviewed examples | [Automatic evals](cookbooks/automatic-evals.md), from 0.11.0 |
| Create evals from agent traces | [Trace review](cookbooks/trace-evaluations.md), from 0.11.0 |
| Resolve a missing function | [Upgrade or build a release](installation.md) |

Use [the agent guide](agent-guide.md) when generating SQL with an assistant.
[Security and data flow](security-data-flow.md) explains what providers can
receive and which controls apply to a shared database.
