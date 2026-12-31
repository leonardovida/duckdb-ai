# Changelog

All notable changes to `duckdb_ai` are documented here.

This project uses semantic versioning. Before `1.0.0`, minor versions may
include SQL API changes and patch versions should preserve the SQL API.

## Unreleased

### Documentation

- The provider guide and the `source_note` of `ai_model_prices()` no longer mention TypeSafe's introductory price for `jev-1.16.0`, which ends on December 31, 2026. Cost estimates stay the same, because they already used the standard price.

## 0.14.0 - 2026-12-26

### Highlights

- Queries call the model only for the rows whose answer they need. `ORDER BY ... LIMIT 10`, joins, views, `WITH` tables, `INSERT ... ON CONFLICT DO NOTHING` and `MERGE INTO` could send every row of a table. [#268](https://github.com/leonardovida/duckdb-ai/pull/268) [#273](https://github.com/leonardovida/duckdb-ai/pull/273) [#281](https://github.com/leonardovida/duckdb-ai/pull/281) [#282](https://github.com/leonardovida/duckdb-ai/pull/282)
- A Quack server can serve several teams. Each team has its own token and limits, and queries take turns at the provider. [#194](https://github.com/leonardovida/duckdb-ai/pull/194) [#196](https://github.com/leonardovida/duckdb-ai/pull/196)
- `ai_enrich(..., background := true)` labels a table in a job that goes on when the client disconnects, and `ai_chat_start()` with `ai_chat_read()` shows an answer while the model writes it, also through a Quack server. [#200](https://github.com/leonardovida/duckdb-ai/pull/200) [#202](https://github.com/leonardovida/duckdb-ai/pull/202)
- Functions with a structured answer, such as `ai_score()` and `ai_extract_record()`, send each provider a schema that it accepts. Several providers rejected or ignored them. [#206](https://github.com/leonardovida/duckdb-ai/pull/206) [#237](https://github.com/leonardovida/duckdb-ai/pull/237) [#238](https://github.com/leonardovida/duckdb-ai/pull/238)

### Upgrading from 0.13

This release is a minor version because it adds functions, adds a column to `ai_usage()` and changes some defaults.

1. Add the new column to tables that store `SELECT * FROM ai_usage()`: `ALTER TABLE ai_usage_events ADD COLUMN tenant VARCHAR;`. [#196](https://github.com/leonardovida/duckdb-ai/pull/196)
2. If you use Fireworks, MiniMax, SambaNova, Together, OpenRouter or Vercel AI Gateway without `model`, check the new default model and its price. `ai_embed()` with Together needs a `model`. [#209](https://github.com/leonardovida/duckdb-ai/pull/209)
3. If you limit hosts with `duckdb_ai_allowed_hosts`, `allowed_hosts` or `DUCKDB_AI_ALLOWED_HOSTS`, check the entries with a port, which now allow only that port. For Vertex AI with a location, add its regional host. [#214](https://github.com/leonardovida/duckdb-ai/pull/214) [#215](https://github.com/leonardovida/duckdb-ai/pull/215)
4. Correct misspelled names and invalid values in the `options` of `CREATE EXTERNAL MODEL`. They are errors now. [#220](https://github.com/leonardovida/duckdb-ai/pull/220)
5. Change `version` in `ai_enrich()` to get new answers of `ai_filter()`, whose prompt changed. Saved answers stay as they are. [#250](https://github.com/leonardovida/duckdb-ai/pull/250)
6. Refresh stored chunks and vectors of documents with Markdown tables. [#191](https://github.com/leonardovida/duckdb-ai/pull/191)

Some replies that were accepted before are now errors, which follow `on_error` and `return_result`: answers that stop for a tool call or inside the reasoning of the model, streams with a damaged part, and replies that only repeat the question. Budgets and cost estimates change for models with cached or thinking tokens, because they now use the prices of the provider. [#183](https://github.com/leonardovida/duckdb-ai/pull/183) [#184](https://github.com/leonardovida/duckdb-ai/pull/184) [#212](https://github.com/leonardovida/duckdb-ai/pull/212) [#253](https://github.com/leonardovida/duckdb-ai/pull/253) [#266](https://github.com/leonardovida/duckdb-ai/pull/266)

### Features

- `ai_model_catalog()`, `ai_model_prices()` and cost estimates include TypeSafe `jev-1.16.0`. Estimates use the standard price of $0.042 per million input tokens, not the lower introductory price that ends on December 31, 2026. [#176](https://github.com/leonardovida/duckdb-ai/pull/176)
- Queries of one database take turns at the provider. Each query has its own workers, up to 64 in total, and a free worker or request slot goes to the query that has waited longest. A question no longer waits for the bulk job of another connection: 16 short calls next to a 400-row job took 4.7 seconds and now take 0.6. [#194](https://github.com/leonardovida/duckdb-ai/pull/194)
- A Quack server can give each team its own token with `ai_set_tenant_token()`, `ai_quack_login()` and `ai_quack_query()`. The server then sets the tenant of every connection, and `tenant :=` or `SET` cannot change it or raise its limits. `PRAGMA ai_lock_tenant` does the same for a connection inside your own application. See [Run on a Quack server](https://leonardovida.github.io/duckdb-ai/docs/quack-server). [#196](https://github.com/leonardovida/duckdb-ai/pull/196)
- `ai_chat_start()` starts an answer and returns its ID at once. `ai_chat_read(chat_id, position := ...)` waits for the next text, and `ai_chat_cancel(chat_id)` stops the answer. Clients of a Quack server can so show an answer while the model writes it. [#202](https://github.com/leonardovida/duckdb-ai/pull/202)
- `ai_enrich(..., background := true)` returns at once and sends the calls in a job of the database, which goes on when the client disconnects. `ai_enrich_jobs()` shows the progress of each job, and `ai_enrich_cancel(job_id)` stops one and keeps its answers. [#200](https://github.com/leonardovida/duckdb-ai/pull/200)
- `ai_usage()` has a last column `tenant` with the customer of the call. Unlike the tag `tenant=<name>`, `log_tags` does not replace it. A table that you fill with `SELECT * FROM ai_usage()` needs the new column once: `ALTER TABLE ai_usage_events ADD COLUMN tenant VARCHAR`. [#196](https://github.com/leonardovida/duckdb-ai/pull/196)

### Fixed

- `ai_batch_submit()` is an error on a connection whose tenant has a budget. The provider bills these jobs later, so their cost was not counted. [#196](https://github.com/leonardovida/duckdb-ai/pull/196)
- Calls without `max_concurrent_requests` no longer use up the request slots of calls that have it when a tenant is set. [#194](https://github.com/leonardovida/duckdb-ai/pull/194)
- With `cache := true`, a query that waits for the same request as another connection no longer fails when that other query is cancelled or reaches its own deadline, budget, request limit or shorter timeout. It sends the request itself. It failed with `Interrupted!` or with the limit of the other query. [#182](https://github.com/leonardovida/duckdb-ai/pull/182)
- Reasoning in front of an answer is also removed when the reply has only the closing tag, as in `reasoning</think>answer`. DeepSeek, Qwen, MiniMax and other models reply like that on servers without a reasoning parser. The reasoning became part of the answer, and `ai_classify()` could read its first word as the label. `[THINK]` and `<thought>` blocks are removed too. [#183](https://github.com/leonardovida/duckdb-ai/pull/183)
- A reply that ends inside its reasoning is an error instead of an empty string. [#183](https://github.com/leonardovida/duckdb-ai/pull/183)
- An answer that stops for a tool call, a paused Claude turn or a server timeout is an error. The text before it, such as `Let me search for that.`, was returned as the answer. [#184](https://github.com/leonardovida/duckdb-ai/pull/184)
- An empty answer from Claude, and `null` content from OpenAI-compatible servers, is an empty string. It was an error, unlike an empty answer from other providers. [#184](https://github.com/leonardovida/duckdb-ai/pull/184)
- `ai_classify_labels()` returns every label of replies such as `billing; support`, `billing and support` and `["billing, support"]`. It returned only the first one. [#185](https://github.com/leonardovida/duckdb-ai/pull/185)
- `ai_classify_labels()` leaves out a label that the model answers with "no", as in `billing: yes` and `support: no`. It returned both. [#185](https://github.com/leonardovida/duckdb-ai/pull/185)
- `ai_classify_labels()` fails for a list such as `- billing` and `- other` when `other` is not an allowed label. It returned `billing` and dropped the rest. [#185](https://github.com/leonardovida/duckdb-ai/pull/185)
- `ai_classify()` and `ai_classify_labels()` find the labels in a JSON object, in an array with text around it, and below a line such as `Here are the labels:`. `ai_classify_labels()` reads `None` as no label. These replies were errors. [#185](https://github.com/leonardovida/duckdb-ai/pull/185)
- `ai_usage()` has the token counts of Ollama embeddings, and the cost of embeddings from servers that report only `total_tokens`. Both were `NULL`. [#186](https://github.com/leonardovida/duckdb-ai/pull/186)
- `batch_count` in `ai_usage_summary()` counts the requests of every `ai_agg()` and `ai_summarize_agg()` group. It was 1 for all groups together, because they shared one `operation_id`. [#186](https://github.com/leonardovida/duckdb-ai/pull/186)
- The `metadata` of `ai_classify_result()` and `ai_classify_optimized()` names the model that answered. After a `fallback` it named the model that failed. [#186](https://github.com/leonardovida/duckdb-ai/pull/186)
- `ai_complete_json()`, `ai_complete_record()` and `ai_extract_record()` check the `dependencies` keyword of older JSON Schemas. It had no effect. [#187](https://github.com/leonardovida/duckdb-ai/pull/187)
- A `pattern` that RE2 does not support is an error everywhere in a JSON Schema. Inside `anyOf`, `oneOf`, `not`, `if` and `contains` it only counted as "does not match", so a wrong reply could pass. [#187](https://github.com/leonardovida/duckdb-ai/pull/187)
- `ANTHROPIC_BASE_URL` and `BASE_URL` for Claude can leave out `/v1`, as for Claude Code and the Anthropic SDKs. Requests to such a URL, for example `https://api.anthropic.com`, failed with HTTP 404. If a gateway serves `/messages` without `/v1`, use its full URL, which ends with `/messages`. [#188](https://github.com/leonardovida/duckdb-ai/pull/188)
- A base URL for Ollama can end with `/api` or `/v1`, as in Ollama's documentation, and `OLLAMA_HOST` can be an IPv6 address such as `::1`. A base URL for Azure can be the full endpoint of a deployment, end with `/openai` or leave out `https://`. All of these failed. [#188](https://github.com/leonardovida/duckdb-ai/pull/188)
- A query in a base URL, such as `?api-version=...`, stays at the end of the request URL. The path was added behind it, so the request failed. [#188](https://github.com/leonardovida/duckdb-ai/pull/188)
- `ai_sql()`, `ai_query_data()` and `ai_fix_sql()` reject a reply with a `DELETE`, `UPDATE`, `INSERT` or `CREATE` that is spread over several lines. The last lines could be a valid query, such as `FROM users WHERE id = 1`, and were returned as the answer. [#189](https://github.com/leonardovida/duckdb-ai/pull/189)
- These functions find the query in more replies: with an explanation behind it and no semicolon, below a sentence that starts with a word such as `With` or `From`, and in the second code block when the first one has no SQL. These replies were errors. [#189](https://github.com/leonardovida/duckdb-ai/pull/189)
- `ai_fix_sql(..., mode := 'line')` uses the line that DuckDB reports, as in `LINE 3:`. A name such as `"line 1"` or `pipeline 1` in the message was read as the line number. [#189](https://github.com/leonardovida/duckdb-ai/pull/189)
- `ai_enrich()` sees session variables. `getvariable()` in `input` or in a source view was `NULL`, so rows were skipped without an error. [#190](https://github.com/leonardovida/duckdb-ai/pull/190)
- `ai_enrich()` counts a failed attempt when a model reply or a provider message only quotes words such as "HTTP 500". It sent such a row again in every run, and "HTTP 401" made every run fail. [#190](https://github.com/leonardovida/duckdb-ai/pull/190)
- `ai_enrich()` does not give rows up because of a missing model, or a wrong Gemini or xAI key. After 3 failed runs it skipped them, also once the model or the key was there. [#190](https://github.com/leonardovida/duckdb-ai/pull/190)
- `ai_enrich()` applies `max_concurrent_requests` when `eval` picks the model. It had no effect. [#190](https://github.com/leonardovida/duckdb-ai/pull/190)
- `ai_generate_chunks()` and `ai_prep_search()` keep a Markdown table row whole when it fits in a chunk, as documented. A sentence inside the row could split it. Refresh the stored chunks of documents with such tables. [#191](https://github.com/leonardovida/duckdb-ai/pull/191)
- `ai_prep_search()` finds headings that are indented by up to 3 spaces or have a tab after the `#`, and leaves the closing marks of `## Title ##` out of `heading`. [#191](https://github.com/leonardovida/duckdb-ai/pull/191)
- An error that comes with HTTP status 200, as from OpenRouter when a model fails, or in a Claude stream before the first piece, counts as the HTTP status that it names. It is retried and passed to `fallback` models. The call failed at once, and `ai_enrich()` counted a failed attempt for a rate limit. [#192](https://github.com/leonardovida/duckdb-ai/pull/192)
- An empty answer with citations is an empty string, and an error that repeats the prompt is an error. The text of a citation, or the prompt, was returned as the answer. `ai_redact()` no longer takes a text that a Privacy Filter service found for the masked text. [#192](https://github.com/leonardovida/duckdb-ai/pull/192)
- Provider errors include the reason that OpenRouter passes on, instead of only `Provider returned error`, and the type of a Claude error, such as `overloaded_error`. [#192](https://github.com/leonardovida/duckdb-ai/pull/192)
- `ai_batch_results()` shows why OpenAI rejected a job, such as a model without batch support, and why an answer is missing, such as `max_tokens` or a refusal. It only had `Missing batch result` and `Missing or incomplete batch completion`. [#193](https://github.com/leonardovida/duckdb-ai/pull/193)
- `ai_batch_resume()` imports the other answers when one answer cannot be read. The import failed, also when it was repeated. [#193](https://github.com/leonardovida/duckdb-ai/pull/193)
- `ai_fix_sql(..., error := ..., fix_attempts := 2)` works without `mode := 'query'`, as in its documented example. It failed with "only supports fix_attempts with mode query". The error can also be the second argument in query mode. [#195](https://github.com/leonardovida/duckdb-ai/pull/195)
- `ai_evaluate_binary()` accepts a prepared statement parameter as threshold. It failed with "threshold must be constant". [#195](https://github.com/leonardovida/duckdb-ai/pull/195)
- `ai_eval()` accepts provider aliases in `cost_per_1000`, as in `models`. `claude/claude-haiku-5-5` was rejected as a key. [#195](https://github.com/leonardovida/duckdb-ai/pull/195)
- The documented examples of `ai_parse_document()` and `CREATE EXTERNAL MODEL` for Azure run. The first was not valid SQL, and the second had no `BASE_URL` in its secret, so its key could not be sent. [#195](https://github.com/leonardovida/duckdb-ai/pull/195)
- `ai_is_read_only_sql()` and the SQL functions reject more functions that change something, such as `dbgen()`, `s3_delete_bucket()`, `iceberg_expire_snapshots()` and `mssql_exec()`, and `nextval()` in the `FOR` of a `PIVOT`. They passed as read-only. [#197](https://github.com/leonardovida/duckdb-ai/pull/197)
- `postgres_query()`, `sqlite_query()`, `odbc_query()` and similar functions only count as read-only when the SQL that they send is a plain string with one read-only `SELECT`. `postgres_query('db', 'DELETE FROM t RETURNING *')` passed. [#197](https://github.com/leonardovida/duckdb-ai/pull/197)
- Usage logs in the `otlp_json` format have a time, a severity number and `ai.cache_hit`. Some collectors, such as Quickwit, drop a record without a time, and the tokens of a cached answer looked like new ones. [#198](https://github.com/leonardovida/duckdb-ai/pull/198)
- `ai_parse_document()` no longer hides the error of a partly parsed document. By default the query fails, and `fail_on_error := false` returns the parsed elements and a row with the error. [#199](https://github.com/leonardovida/duckdb-ai/pull/199)
- A failed event stream in `ai_provider_call()` and a failed Cloudflare decision tell the provider's reason. [#199](https://github.com/leonardovida/duckdb-ai/pull/199)
- `ai_agg()` and `ai_summarize_agg()` keep rows whole when a group is longer than `max_context_chars`. They cut it after an exact number of characters, so the model could read `total 17` in one request and `9190` in another. [#201](https://github.com/leonardovida/duckdb-ai/pull/201)
- `response_schema` in `ai_agg()` applies to the final answer of such a group. Every part of the group had to match it too, so the facts in it were lost before the last request. [#201](https://github.com/leonardovida/duckdb-ai/pull/201)
- `ai_query_data()` does not cache SQL that does not bind, such as a query with a column that does not exist. Running the statement again returned the same broken query without asking the model. A cached query that no longer binds, for example after a column was renamed, is generated again. [#203](https://github.com/leonardovida/duckdb-ai/pull/203)
- `ai_query_data(..., on_error := 'null')` returns an empty result when the generated SQL does not bind, as documented. The statement failed. The error now shows the generated SQL. [#203](https://github.com/leonardovida/duckdb-ai/pull/203)
- `ai_query_data(..., fix_attempts := 2)` accepts SQL that uses a CTE of the surrounding query. [#203](https://github.com/leonardovida/duckdb-ai/pull/203)
- The secret of a provider is found when the provider comes from `DUCKDB_AI_PROVIDER` or is the default, Ollama. The secret was ignored, and the error asked for `CREATE SECRET` although it existed. [#204](https://github.com/leonardovida/duckdb-ai/pull/204)
- An external model without a `credential` uses the secret of its provider, unless its `location` is another server. It failed with a missing API key. [#204](https://github.com/leonardovida/duckdb-ai/pull/204) [#230](https://github.com/leonardovida/duckdb-ai/pull/230)
- `duckdb_ai_response_format` and `duckdb_ai_response_schema` no longer apply to functions with an output format of their own, such as `ai_classify()`, `ai_filter()`, `ai_summarize()` and `ai_sql()`. These asked the model for the JSON of the session, which then failed as a label or came back as the summary. [#204](https://github.com/leonardovida/duckdb-ai/pull/204)
- A web page, an empty reply or a redirect instead of an answer is reported as such, with the address to check. `ai_decide()` and `ai_provider_call()` said that an event stream ended early, and `ai_embed()` that an embedding was empty. [#205](https://github.com/leonardovida/duckdb-ai/pull/205)
- Retries follow a `Retry-After` header with a fraction of a second. A delay of 0 or a time in the past uses the normal backoff, where it used up all retries at once. [#205](https://github.com/leonardovida/duckdb-ai/pull/205)
- Each provider gets `response_schema` in the form that it accepts. OpenAI, Azure, Claude, Groq and Bedrock answered schemas without `"additionalProperties": false` with HTTP 400, and Azure, Claude and Bedrock also `ai_score()` and other schemas with limits such as `minimum`. [#206](https://github.com/leonardovida/duckdb-ai/pull/206)
- A schema with an optional property works with OpenAI, Azure and Groq. They only take it with `"strict": false`. [#206](https://github.com/leonardovida/duckdb-ai/pull/206)
- DeepSeek, MiMo, MiniMax, SiliconFlow and Z.ai get `response_schema` in the system prompt. Their APIs have no parameter for it, so `ai_complete()` and `ai_score()` failed or ignored it. [#206](https://github.com/leonardovida/duckdb-ai/pull/206)
- `temperature` is left out of requests to OpenAI's reasoning models, such as the default `gpt-5.6-luna`, which reject it. Calls with `temperature` failed with HTTP 400. With `request_options := '{"reasoning_effort":"none"}'` it is sent. Azure, Bedrock and `openai_compatible` follow the same rule. [#207](https://github.com/leonardovida/duckdb-ai/pull/207)
- `openai_compatible` and Bedrock send `max_tokens` as `max_completion_tokens` to OpenAI's reasoning models, which only accept that name. [#207](https://github.com/leonardovida/duckdb-ai/pull/207)
- GPT-5 and later, Grok and Gemma 4 work on Amazon Bedrock. AWS serves them under `/openai/v1` and rejected the requests, which always went to `/v1`. [#208](https://github.com/leonardovida/duckdb-ai/pull/208)
- A `BASE_URL` with Bedrock's `bedrock-runtime` endpoint works, as in `https://bedrock-runtime.us-east-1.amazonaws.com`. The path of its OpenAI-compatible API was missing. [#208](https://github.com/leonardovida/duckdb-ai/pull/208)
- `response_schema` with an optional property works with GPT-5 and later on Bedrock. They follow the rules of OpenAI. [#208](https://github.com/leonardovida/duckdb-ai/pull/208)
- Fireworks, MiniMax, SambaNova and Together have new default models. The providers removed the old ones, so calls without `model` failed. The defaults are now `accounts/fireworks/models/glm-5p3-flash`, `MiniMax-M3.1-Flash` for MiniMax and SambaNova, and `Qwen/Qwen3.5-9B`. [#209](https://github.com/leonardovida/duckdb-ai/pull/209)
- The default model of OpenRouter and Vercel AI Gateway is `openai/gpt-5.6-luna`. OpenAI shuts down `gpt-4o-mini` on January 14, 2027. [#209](https://github.com/leonardovida/duckdb-ai/pull/209)
- `ai_embed()` with Together asks for a `model`. The default was a model that Together removed in September 2026, and it has no other embedding model for every account. [#209](https://github.com/leonardovida/duckdb-ai/pull/209)
- `ai_embed()` works with more than one row on Gemini. Google leaves out `"index": 0` in its reply, so every batch failed with `AI provider embedding response mixed indexed and unindexed entries`. [#210](https://github.com/leonardovida/duckdb-ai/pull/210)
- `ai_embed()` sends at most 64 texts in one request to Z.ai, which is the documented limit. It sent up to 512. [#210](https://github.com/leonardovida/duckdb-ai/pull/210)
- `ai_decide()` accepts Google's newer decision model `gemini-decision-2`, and later ones. They failed with `Gemini decisions require model gemini-decision-1`. The default stays `gemini-decision-1`, because the two models give different probabilities. [#211](https://github.com/leonardovida/duckdb-ai/pull/211)
- `response_schema` works on llama.cpp servers from before December 2026, which ignored it. [#206](https://github.com/leonardovida/duckdb-ai/pull/206)
- `max_tokens` and `temperature` work with GPT-5 and GPT-6 deployments on Azure, which answered them with HTTP 400. [#206](https://github.com/leonardovida/duckdb-ai/pull/206)
- Cost estimates and budgets use the price that each provider lists for cached prompt tokens. For GPT-5.4 and GPT-5.5, Gemini 3, DeepSeek, GLM, Grok, Kimi and Mistral Large, and for most models on OpenRouter, they counted cached tokens at half of the input price. The real price is 2% to 25% of it. [#212](https://github.com/leonardovida/duckdb-ai/pull/212)
- Thinking of Gemini and Grok models counts in `completion_tokens`, in the estimated cost and in budgets. These providers report it only in the total and charge for it as output, so most of the cost of a thinking model was missing. [#212](https://github.com/leonardovida/duckdb-ai/pull/212)
- Cost estimates include the higher price for long prompts of GPT-5.4 and GPT-5.5 (above 272,000 tokens) and Grok (from 200,000 tokens). [#212](https://github.com/leonardovida/duckdb-ai/pull/212)
- `temperature` is left out of requests for Kimi K2.5 and later at Moonshot AI, such as the default `kimi-k3`, and for MiniMax M3 and later. These models have a fixed temperature, and Moonshot AI rejects any other value, so every call with `temperature` failed. [#213](https://github.com/leonardovida/duckdb-ai/pull/213)
- With `GOOGLE_CLOUD_LOCATION` set to a region, `us` or `eu`, requests to Vertex AI go to the host that Google documents for it, such as `europe-west4-aiplatform.googleapis.com`. They went to the host of the global location. If you use `duckdb_ai_allowed_hosts`, add the new host. [#214](https://github.com/leonardovida/duckdb-ai/pull/214)
- `VERTEX_BASE_URL` can be the endpoint of a model that you deployed yourself on Vertex AI. The extension added `/endpoints/openapi` to it, which is an address that does not exist. [#214](https://github.com/leonardovida/duckdb-ai/pull/214)
- `DATABRICKS_HOST` can be the address of the workspace from the browser, with its `?o=123`. [#214](https://github.com/leonardovida/duckdb-ai/pull/214)
- An entry with a port in `duckdb_ai_allowed_hosts`, `allowed_hosts` or `DUCKDB_AI_ALLOWED_HOSTS` allows only that port. The port was ignored, so `localhost:11434` allowed every service on the machine. The error now names the port, too. [#215](https://github.com/leonardovida/duckdb-ai/pull/215)
- A proxy that refuses a connection is reported as such, with its HTTP status. The error was "Failure when receiving data from the peer", after 2 retries that could not help. Errors about certificates now say what is wrong with the certificate and which variable to set. [#217](https://github.com/leonardovida/duckdb-ai/pull/217)
- The documentation listed `HTTP_PROXY`, which libcurl ignores. For `http://` endpoints, set `http_proxy`. [#217](https://github.com/leonardovida/duckdb-ai/pull/217)
- Spaces and line breaks around an API key, a base URL or a model name are ignored in environment variables and secrets. A key from a file or a Kubernetes secret often ends with a line break, and then every call failed with an error that did not name the key. [#218](https://github.com/leonardovida/duckdb-ai/pull/218)
- `ai_decide()`, `ai_jev()`, `ai_filter()` and `ai_eval()` accept a probability or a score that is just above its maximum because the server added up rounded numbers, such as 2.00000001 on a scale from 0 to 2. The row failed. [#219](https://github.com/leonardovida/duckdb-ai/pull/219)
- `CREATE EXTERNAL MODEL` rejects an unknown name or an invalid value in `options`. A misspelled limit, such as `max_batch_input`, or a price in quotes had no effect, and `ai_models()` showed the model as valid. [#220](https://github.com/leonardovida/duckdb-ai/pull/220)
- `ai_decide()` works when the base URL is the full chat or embedding endpoint, such as `https://api.openai.com/v1/chat/completions`, or the full URL of a Cloudflare model, such as `.../ai/run/@cf/cloudflare/clef-2`. Requests went to a path that does not exist and ended in HTTP 404. [#221](https://github.com/leonardovida/duckdb-ai/pull/221)
- `examples/otlp_to_jsonl.py` reads piped input as UTF-8 on every system. On Windows, special characters in questions and answers were garbled. [#222](https://github.com/leonardovida/duckdb-ai/pull/222)
- `CREATE EXTERNAL MODEL` keeps its options when DuckDB writes the statement back as text. It lost `OR REPLACE` and everything in `WITH (...)`. [#223](https://github.com/leonardovida/duckdb-ai/pull/223)
- `ai_enrich()` creates the result table on the first run, also when the source has no rows or a request limit holds all of them back. The run said `done` or `partial`, and the next query on the table failed. A text that consists of tabs or line breaks is skipped like an empty one. [#224](https://github.com/leonardovida/duckdb-ai/pull/224)
- `ai_sql()`, `ai_query_data()`, `ai_schema_prompt()` and the other functions that describe tables work while another attached database cannot be reached. They listed the tables of every attached database, although they only use the current one and temporary tables. [#225](https://github.com/leonardovida/duckdb-ai/pull/225)
- During an outage, `fallback` skips the failing model after 3 calls also when other calls are answered from the cache. Each cached answer started the count again, so every new call waited for the provider that was down. An answer that is cut off at `max_tokens` now ends the outage. [#226](https://github.com/leonardovida/duckdb-ai/pull/226)
- `ai_decide()` and `ai_jev()` accept the options that every other model function has: `tenant` and its limits, `deadline_ms`, `connect_timeout_seconds`, `fail_on_error`, `log_tags` and the other log options, and prices, of which the one for input tokens is enough. With `duckdb_ai_on_error = 'capture'`, they return NULL for a failed row instead of an error for the whole query. [#228](https://github.com/leonardovida/duckdb-ai/pull/228)
- `ai_model_catalog()` lists the decision models that Perplexity (`guardian-1-decider`) and Ollama (`clef-2`, `d3.1-nano`, `nemotron-3.5-decision`) added. A budget refused Perplexity's, because its price was missing. [#229](https://github.com/leonardovida/duckdb-ai/pull/229)
- `ai_sql()`, `ai_query_data()` and `ai_fix_sql()` reject a lower-case statement that writes when it follows a line of text. They returned its last lines as the query, such as the `select` of an `insert into ... select`. [#231](https://github.com/leonardovida/duckdb-ai/pull/231)
- The table descriptions of `ai_schema_prompt()` and the functions that write SQL show a generated column as `GENERATED ALWAYS AS (...)`. The list of columns called its expression a `DEFAULT`. [#231](https://github.com/leonardovida/duckdb-ai/pull/231)
- `ai_build_classifier()` and `ai_classify_optimized()` use options such as `tenant`, `tenant_budget_usd`, `allowed_hosts`, `deadline_ms`, `cache` and `log_tags` also for their embedding requests. They applied only to the requests for labels. [#232](https://github.com/leonardovida/duckdb-ai/pull/232)
- `ai_models()` shows the built-in prices for a model name with a date, such as `claude-haiku-5-5-20261015`, and for `@cf/cloudflare/...` decision models, as cost estimates do. They were NULL. [#233](https://github.com/leonardovida/duckdb-ai/pull/233)
- An answer that an OpenAI model declined keeps its token counts and cost in `ai_usage()`, like a declined answer of Claude or Gemini. Next to a refusal, empty content is an error and no longer an empty answer. [#234](https://github.com/leonardovida/duckdb-ai/pull/234)
- `OLLAMA_HOST=ollama.com` leads to Ollama's cloud at `https://ollama.com`, as in Ollama itself. Requests went to `http://ollama.com:11434`, where no server answers. `http://0.0.0.0:11434` is reached through `127.0.0.1`, because Windows cannot connect to `0.0.0.0`. [#235](https://github.com/leonardovida/duckdb-ai/pull/235)
- `ai_batch_submit()` and `ai_batch_resume()` accept a base URL that ends with `/chat/completions` or `/embeddings`, as the other functions do. They failed with HTTP 404. [#235](https://github.com/leonardovida/duckdb-ai/pull/235)
- `ai_decide()` with Gemini says why Google blocked an input and keeps its token counts. It said that the reply had no answers. [#236](https://github.com/leonardovida/duckdb-ai/pull/236)
- `ai_complete_json()` without a schema and `response_format := 'json_object'` work with Perplexity and with Claude on Snowflake and Databricks, which rejected the request. With Anthropic's own API the option had no effect. The instruction to return JSON now goes into the system prompt, also when a request does not mention JSON, which OpenAI and others rejected. For LM Studio, the error says what to pass instead. [#237](https://github.com/leonardovida/duckdb-ai/pull/237)
- Functions with a structured answer, such as `ai_score()` and `ai_extract_record()`, work with Claude 5.5 and later on Databricks, which rejected the schema. Snowflake's models other than Claude and OpenAI's ignore the schema and now read it in the system prompt. [#237](https://github.com/leonardovida/duckdb-ai/pull/237)
- The documentation says how to stop an AI query in Python and in notebooks. It said that an interrupt ends the calls at once, but Ctrl+C in Python often waits until all of them were sent and billed. [#251](https://github.com/leonardovida/duckdb-ai/pull/251)
- `ai_classify()` and `ai_classify_labels()` find labels in every language. A reply such as `Жалоба` for the label `жалоба`, `Catégorie : écran` or `类别：投诉` was an error. [#253](https://github.com/leonardovida/duckdb-ai/pull/253)
- `ai_classify_labels()` knows the words for "and", "yes", "no" and "none" in about 30 languages. `überweisung: ja` and `rückgabe: nein` returned both labels, and `şikayet ve iade` only the first one. [#253](https://github.com/leonardovida/duckdb-ai/pull/253)
- `ai_filter()`, `ai_rerank()`, `ai_score()` and `ai_sentiment()` read replies such as `Ja.`, `Оценка: 0.8` and `情感：positive。`. These were errors. [#253](https://github.com/leonardovida/duckdb-ai/pull/253)
- `ai_filter()` fails when a reply only repeats the question, such as `yes or no`, and finds the answer in `True/False: false`. Both returned `true`. [#253](https://github.com/leonardovida/duckdb-ai/pull/253)
- `ai_classify()` and the other functions with labels reject labels that differ only in case in every script, such as `Ü` and `ü`. Only A to Z were compared. [#253](https://github.com/leonardovida/duckdb-ai/pull/253)
- `ai_classify_labels()` and `ai_classify()` do not return a label that the reply rules out, as in `- sales: not mentioned`, `sales: [0]` or `Sales does not apply.` They returned it. [#254](https://github.com/leonardovida/duckdb-ai/pull/254)
- `ai_classify_labels()` and `ai_classify()` read check marks and boxes, a list with an explanation below it, remarks with commas, JSON with an answer for each label or an empty list inside, and labels with Markdown escapes such as `bug\_report`. These replies were errors. [#254](https://github.com/leonardovida/duckdb-ai/pull/254)
- When the process has reached its limit of open files, the error says so, and the call is retried. It said that the server was not reachable. [#255](https://github.com/leonardovida/duckdb-ai/pull/255)
- `ai_complete_json()`, `ai_extract_record()` and the other functions with a JSON answer correct small mistakes in it: Markdown escapes such as `first\_name`, a line break inside a string, a comma after the last entry and comments. These replies were errors. [#256](https://github.com/leonardovida/duckdb-ai/pull/256)
- `ai_score()` reads its JSON answer after or before a sentence. It was an error. [#256](https://github.com/leonardovida/duckdb-ai/pull/256)
- `ai_sql()`, `ai_query_data()` and `ai_fix_sql()` read a query with Markdown escapes, such as `SELECT first\_name FROM my\_table`. It was a syntax error. [#256](https://github.com/leonardovida/duckdb-ai/pull/256)
- A build from source on macOS names the limit of its libcurl, 1,024 open files in the process, and tries the call again. It said that a libcurl function was given a bad argument. The published extension has a newer libcurl without this limit. [#257](https://github.com/leonardovida/duckdb-ai/pull/257)
- An answer that vLLM or SGLang broke off, because the server dropped the request or the model repeated itself, is an error. The text so far was returned as the answer. [#258](https://github.com/leonardovida/duckdb-ai/pull/258)
- A reply that is nested deeply under a recursive `response_schema` is an error when the check needs more than 512 schemas inside each other. It crashed DuckDB, first of all on macOS, where threads have small stacks. For the same reason, `ai_extract_record()` returns fields more than 256 levels deep as JSON text. [#259](https://github.com/leonardovida/duckdb-ai/pull/259)
- `CREATE EXTERNAL MODEL` reads values in double quotes, dollar quotes and `E'...'` strings, and `NULL` as no value. The quotes became part of the model name, and `NULL` became a model named NULL. An unknown provider is an error at once and no longer at the first call. [#260](https://github.com/leonardovida/duckdb-ai/pull/260)
- A number, boolean, list or struct in the place of the model is an error, as in `ai_summarize(body, 20)`. It became the name of the model, which some local servers ignore. `ai_similarity()` and `ai_embed()` reject embeddings, whose digits they embedded as a text. When the text and the model are swapped, as in `ai_complete('gpt-5.6-luna', body)`, the provider's error says so. [#261](https://github.com/leonardovida/duckdb-ai/pull/261)
- Labels can be a JSON array with numbers or booleans, such as the ratings `'[1, 2, 3]'::JSON`, or a `JSON[]` such as `config->'$.labels[*]'`. The first made the right answer an error, and the second returned labels with quotes. A list of structs or a JSON object as labels is an error before any request. [#261](https://github.com/leonardovida/duckdb-ai/pull/261)
- `ai_enrich()` keeps the type of JSON values inside a STRUCT option, such as `request_options := {stop: '["END"]'::JSON}`. It sent them as text. [#261](https://github.com/leonardovida/duckdb-ai/pull/261)
- `ai_select_model()`, `ai_eval()` and `ai_enrich()` with `max_rows` give the same result with `SET default_order = 'desc'`. The first one picked the most expensive model or none, and `ai_eval()` could not read its saved answers. [#262](https://github.com/leonardovida/duckdb-ai/pull/262)
- Usage logs that are sent in the background (`duckdb_ai_log_endpoint`) all reach the collector when a script ends right after its calls. Most of them were lost: 2 of 100 arrived in a test with a collector that takes 10 ms. A collector that does not answer keeps DuckDB from closing for 5 seconds at most, instead of the timeout of the request, and `dropped_log_events` in `ai_usage_summary()` also counts logs that the collector refused. [#263](https://github.com/leonardovida/duckdb-ai/pull/263)
- `ai_eval()`, `ai_auto()` and the functions that read saved evaluations ignore the case of the table name, as DuckDB does. `ai_eval('Triage')` did not find the results saved for `triage`, and with options it paid for all calls again. [#264](https://github.com/leonardovida/duckdb-ai/pull/264)
- A typo in an option of `ai_build_classifier()` or `ai_classify_optimized()` gives an error that suggests their own options, such as `quality_threshold`. It named a function that does not exist, `ai_build_classifier_label`, or listed no options. `CREATE EXTERNAL MODEL` accepts a comma behind its last option, as DuckDB does in other lists. [#265](https://github.com/leonardovida/duckdb-ai/pull/265)
- `ai_chat_stream()` and `ai_chat_start()` fail when a part of the answer arrives damaged. They left it out without an error, so "The total is 100 euros" could arrive as "The total is euros". Parts that a server sends on several `data:` lines are read. [#266](https://github.com/leonardovida/duckdb-ai/pull/266)
- `ai_classify()`, `ai_classify_labels()` and `ai_build_classifier()` accept labels as the text of a list, such as `'[billing, technical]'`, which is how DuckDB writes a list into a CSV file. The labels were read as `[billing` and `technical]`, so every row paid for a call and failed. An incomplete list, such as `'["billing", "technical"'`, is an error before the first call. [#267](https://github.com/leonardovida/duckdb-ai/pull/267)
- A query calls the model only for the rows that it returns. `SELECT ai_complete(body) FROM t ORDER BY created LIMIT 10` sent every row of the table and threw all but 10 answers away. The same goes for `OFFSET`, `DISTINCT ON`, `QUALIFY`, `USING SAMPLE` and `WHERE x IN (SELECT ...)`, also when a view or a subquery calls the model. [#268](https://github.com/leonardovida/duckdb-ai/pull/268)
- `WHERE ai_filter(...) LIMIT 5` starts with 16 rows and stops when enough of them match. The model saw 2,048 rows before the query could stop. The same goes for `LIMIT` over a view or join with a condition on an answer, and for `EXISTS (...)`. [#269](https://github.com/leonardovida/duckdb-ai/pull/269)
- Copies that DuckDB makes of a model call share one call and one answer. `SELECT unnest(ai_extract_record(...))` called the model once per field, so a row could mix the fields of different replies. `NULLIF(ai_complete(...), 'x')`, `CASE ai_classify(...) WHEN ...`, macros that use an argument several times and an aggregate that `HAVING` repeats made 2 or more calls per row, and could return another answer than the one they checked. [#270](https://github.com/leonardovida/duckdb-ai/pull/270)
- `WHERE ai_filter(...) AND id NOT IN (SELECT id FROM done)` calls the model only for the rows that pass the other conditions. It called the model for every row of the table. The same goes for conditions with `IN`, `EXISTS` or `(SELECT max(created_at) FROM done)`, for anti joins, and for a prompt or threshold that comes from another table. [#271](https://github.com/leonardovida/duckdb-ai/pull/271)
- A condition that is false for the whole query, such as `(SELECT sum(cost) FROM spent) < 10` for a budget or `(SELECT enabled FROM settings)`, stops it before the first model call. The query paid for every row and returned none. [#271](https://github.com/leonardovida/duckdb-ai/pull/271)
- `LIMIT`, `NOT EXISTS` and other correlated subqueries also save calls for a view with common table expressions, as dbt writes them. The model saw every row of such a view. [#271](https://github.com/leonardovida/duckdb-ai/pull/271)
- A model call in a join condition runs once per row. `JOIN levels ON ai_score(body, ...) BETWEEN low AND high` called the model for every pair of rows, so a row could match 2 levels or none. The same goes for `ASOF JOIN`, outer joins, `UPDATE ... FROM` and correlated subqueries. [#272](https://github.com/leonardovida/duckdb-ai/pull/272)
- A join condition such as `t.team = r.team AND ai_classify(t.body, ...) = r.label` calls the model only for the rows that have a partner in the other conditions. It called the model for every row of the table. [#272](https://github.com/leonardovida/duckdb-ai/pull/272)
- Rows that a join drops need no call. `FROM tickets JOIN customers ... WHERE country = 'IT' AND ai_filter(body, ...)` called the model for every ticket, and `FROM orders LEFT JOIN customer_summaries` made every summary of the view instead of those in the result. [#273](https://github.com/leonardovida/duckdb-ai/pull/273)
- `IN`, `EXISTS`, `NOT IN` and `NOT EXISTS` with a model condition in the subquery call the model only for rows that can match. `WHERE id IN (SELECT ticket_id FROM notes WHERE ai_filter(note, ...))` called it for every note. [#273](https://github.com/leonardovida/duckdb-ai/pull/273)
- A join with a view that has `ai_agg(...) GROUP BY` or a `UNION ALL` computes only the groups and rows that the join needs. It computed all of them. [#273](https://github.com/leonardovida/duckdb-ai/pull/273)
- An answer of a view or subquery is computed only for the rows that need it. `SELECT coalesce(manual_label, ai_label) FROM labeled_tickets` also called the model for tickets that have a `manual_label`. The same goes for `CASE WHEN ... THEN ai_label END` and for conditions that read the answer. [#274](https://github.com/leonardovida/duckdb-ai/pull/274)
- `count(*) FILTER (WHERE is_open AND ai_filter(body, ...))` and `SELECT is_open AND ai_filter(body, ...)` call the model only for the rows that are open. They called it for every row, and so did `WHERE ai_filter(body, ...) OR is_open`. [#274](https://github.com/leonardovida/duckdb-ai/pull/274)
- `WHERE ai_filter(...) ORDER BY created_at DESC LIMIT 10` sorts the rows first and stops when 10 of them match. It called the model for every row of the table. [#275](https://github.com/leonardovida/duckdb-ai/pull/275)
- `WHERE ai_filter(...) LIMIT 1000` makes the same calls with any number of DuckDB threads, and reads the second table of a `UNION ALL` only if the first one has too few matches. Each thread and each table paid for 1,000 matches of its own. [#275](https://github.com/leonardovida/duckdb-ai/pull/275)
- `ORDER BY ... LIMIT 10` after a join or a `UNION ALL` limits the rows before the model sees them. With a view that calls a model, such as `FROM ticket_summaries JOIN customers USING (customer_id) ORDER BY created_at DESC LIMIT 10`, the query summarized every ticket that has a customer. [#276](https://github.com/leonardovida/duckdb-ai/pull/276)
- `ORDER BY customers.revenue DESC LIMIT 10` after a join also limits the rows before the model sees them, although the sort column is in the other table. `FROM ticket_summaries JOIN customers USING (customer_id)` summarized every ticket that has a customer. [#277](https://github.com/leonardovida/duckdb-ai/pull/277)
- A join of two views that both call a model asks each of them only for the rows that the query returns. `FROM ticket_summaries JOIN customer_profiles USING (customer_id) ORDER BY created_at DESC LIMIT 10` made 10 summaries, but asked for the profile of every customer. With a `LEFT JOIN` that sorts by a column of the customers, it also summarized every ticket. [#278](https://github.com/leonardovida/duckdb-ai/pull/278)
- `WHERE ai_filter(body, 'is a number') AND body::INTEGER > 30` works, in either order and also in `UPDATE` and `DELETE`. The cast ran before the model, so the query failed with `Could not convert string` for a text that the model leaves out. On a view with a model condition, `body::INTEGER > 30` now saves the calls for the numbers up to 30. The model was called for every row. [#279](https://github.com/leonardovida/duckdb-ai/pull/279)
- A subquery that looks up an answer of a view, as in `(SELECT profile FROM customer_profiles p WHERE p.customer_id = t.customer_id)`, `EXISTS` or `LATERAL`, makes one call for each row of the view that is needed. It made a new call for each row of the outer query, and the answers could differ. With an `ai_agg()` view, it summarized every group again for each of these rows. [#280](https://github.com/leonardovida/duckdb-ai/pull/280)
- A subquery that looks up an answer of a `SECURE VIEW` works. The query stopped with an internal error. [#280](https://github.com/leonardovida/duckdb-ai/pull/280)
- A model function in a `WITH` table that a query reads twice, for example to keep the latest ticket of each customer, is called only for the rows whose answer is needed. It was called for every row. [#281](https://github.com/leonardovida/duckdb-ai/pull/281)
- `INSERT OR IGNORE`, `INSERT ... ON CONFLICT DO NOTHING` and `MERGE INTO ... WHEN NOT MATCHED` call the model only for new rows. They called it for every row, also for those that the table already has. A call in another action of `MERGE INTO` is made only for the rows of that action. [#282](https://github.com/leonardovida/duckdb-ai/pull/282)
- `coalesce(manual_labels.label, ai_label)` and `CASE WHEN customers.is_active THEN ai_label END` after a join call the model only for the rows that need its answer. They called it for every row, also for those with a manual label. The same goes for the source of a `MERGE INTO` whose `WHEN MATCHED AND ...` leaves out some rows. [#284](https://github.com/leonardovida/duckdb-ai/pull/284)
- Functions with a structured answer, such as `ai_score()` and `ai_extract_record()`, support models that have JSON mode only: Llama and others on Groq, and ERNIE 5.1 and older on Baidu Qianfan. The schema now goes into the system prompt, also for Alibaba's DashScope, where most models ignore it in the request. [#238](https://github.com/leonardovida/duckdb-ai/pull/238)
- A `response_schema` for Volcengine and Cerebras keeps to what they accept: limits such as `minimum` for Volcengine move to the description, and `strict` is off for keywords that they reject. Volcengine rejected the schema of `ai_score()`, and Cerebras rejects free-form objects, `uniqueItems` and others since July. [#238](https://github.com/leonardovida/duckdb-ai/pull/238)
- `ai_complete()` and chats return the answer when Mistral ran a connector or another tool itself. They returned the tool's result or an empty answer. [#239](https://github.com/leonardovida/duckdb-ai/pull/239)
- An answer that stops for a tool is also an error with Ollama, and with a tool that the request forces at OpenAI. It was an empty answer. [#239](https://github.com/leonardovida/duckdb-ai/pull/239)
- A Gemini reply without content is an empty answer, or an error with Gemini's reason such as `MALFORMED_FUNCTION_CALL`, and keeps its token counts and cost. It was reported as an unreadable response. [#239](https://github.com/leonardovida/duckdb-ai/pull/239)
- Kimi K3 models have built-in prices for `ai_estimate_cost()`, `use_builtin_model_prices` and `tenant_budget_usd`. A tenant budget was an error with these models. [#241](https://github.com/leonardovida/duckdb-ai/pull/241)
- Cached tokens of Kimi K3 models count at 10% of the input price, and at 5% for `kimi-k3.1-pro-highspeed`, as Moonshot bills them. They counted at 50%. [#241](https://github.com/leonardovida/duckdb-ai/pull/241)
- With `on_error := 'null'`, a text that the embedding model rejects, such as one that is too long, no longer makes every text of its request NULL. A request has up to 512 texts, and `ai_enrich()` gave up on them after 3 runs. The current error messages of OpenAI, Mistral, Ollama, llama.cpp and others were not recognized. [#242](https://github.com/leonardovida/duckdb-ai/pull/242)
- `ai_classify()`, `ai_classify_labels()`, `ai_filter()`, `ai_score()` and similar functions read a long reply quickly. A reply of 200 KB with many quotes or separators blocked a query for up to 11 seconds. Records with deeply nested objects bind at once. The time doubled with each level, and 28 levels took 35 seconds. [#243](https://github.com/leonardovida/duckdb-ai/pull/243)
- After a rate limit, a call waits as long as Gemini and OpenRouter ask for in the error. It was sent again after 1 and 2 seconds, and then failed. [#244](https://github.com/leonardovida/duckdb-ai/pull/244)
- The limits per second and per minute of Alibaba's DashScope are retried. They were taken for an empty account, because both have the name `insufficient_quota`. [#244](https://github.com/leonardovida/duckdb-ai/pull/244)
- A call fails at once when waiting does not help: the provider asks for more than 2 minutes, the account is empty, or a spend limit or the limit of a day is used up. With `Retry-After: 900`, each row waited for 2 minutes and then failed. [#244](https://github.com/leonardovida/duckdb-ai/pull/244)
- Errors that arrive with HTTP 200 and only have a name, such as `server_is_overloaded`, or a code as text, are retried like other outages. This includes an error as the first event of a stream, as Mistral, LiteLLM and OpenAI send it. [#244](https://github.com/leonardovida/duckdb-ai/pull/244)
- `ai_embed()` shows the provider's reason when an error arrives with HTTP 200. It said "contained an empty embedding". [#244](https://github.com/leonardovida/duckdb-ai/pull/244)
- `ai_embed()` with an Ollama chat model fails at once and says to use an embedding model. It sent the request 3 times and repeated advice that only fits llama-server. [#246](https://github.com/leonardovida/duckdb-ai/pull/246)
- The hint for an `ai_decide()` text that is too long for Ollama fits decisions. It named an option of `ai_complete()`. [#246](https://github.com/leonardovida/duckdb-ai/pull/246)
- On Windows, provider calls work behind a company proxy that inspects traffic. They failed with `The revocation function was unable to check revocation for the certificate`, because the certificates of such proxies often do not say where to look that up. [#247](https://github.com/leonardovida/duckdb-ai/pull/247)
- `SSL_CERT_FILE` and `CURL_CA_BUNDLE` also apply to a proxy that uses TLS itself, such as `HTTPS_PROXY=https://proxy.internal`. The error said to set them, but they had no effect. [#247](https://github.com/leonardovida/duckdb-ai/pull/247)
- Environment variables with letters such as `ü` work on Windows, for example in `DUCKDB_AI_LOG_TAGS`. With such a tag, `ai_usage()` failed with `Invalid unicode`. [#247](https://github.com/leonardovida/duckdb-ai/pull/247)
- `ai_rerank()` reads the score in a sentence with one number, such as `I would rate the relevance as 0.8.` Small models such as `llama3.2:1b` often reply like that, and the call failed. A scale in parentheses works too, as in `The relevance is 0.8 (out of 1).` [#249](https://github.com/leonardovida/duckdb-ai/pull/249) [#285](https://github.com/leonardovida/duckdb-ai/pull/285)
- `ai_filter()` works with small local models. `llama3.2`, the default model, answered `false` for most texts that match: it found 10 of 51 in a test, and now finds all 51. The prompt puts the question after the text and asks for yes or no in English. `ai_enrich()` keeps the answers that it saved. Change `version` to get new ones. [#250](https://github.com/leonardovida/duckdb-ai/pull/250)
- The search on the documentation website finds error messages, settings and names anywhere in the text and in the examples. It only knew the first 480 characters of each section. [#248](https://github.com/leonardovida/duckdb-ai/pull/248)
- `ai_agg()` and `ai_summarize_agg()` finish more often when small local models read a large group with a `max_context_chars` of up to 12,000. The notes on each part were often as long as the text, and the call failed with `made no progress`. The prompt now asks for a length, and the error says to raise `max_context_chars`. [#252](https://github.com/leonardovida/duckdb-ai/pull/252)
- When a prompt does not fit the context of Ollama, the error names a context that is large enough. It always named 16384 tokens. For `ai_agg()` it also says to use `max_context_chars`. [#252](https://github.com/leonardovida/duckdb-ai/pull/252)

## 0.13.1 - 2026-12-24

### Highlights

- The extension works with MotherDuck again, because it builds against DuckDB 2.0.1. [#164](https://github.com/leonardovida/duckdb-ai/pull/164)
- A `WHERE` clause that combines `ai_filter()` with other conditions calls the model only for the rows that pass those conditions. Some queries sent a request for every row. [#167](https://github.com/leonardovida/duckdb-ai/pull/167)
- The read-only check rejects functions that write to an attached database, such as `postgres_execute()` and `md_delete_flight()`. [#166](https://github.com/leonardovida/duckdb-ai/pull/166)

### Upgrading from 0.13.0

The SQL API is unchanged. Some answers that were accepted before are now errors, which follow `on_error` and `return_result`: answers that a provider stopped halfway, replies that only start with a label, rerank scores such as `1 out of 10`, and JSON that breaks an `if` or `dependentSchemas` rule. Refresh stored chunks and vectors of documents with Windows line endings.

### Compatibility

- The extension builds against DuckDB 2.0.1. MotherDuck does not accept connections from DuckDB 2.0.0 clients, so use DuckDB 2.0.1 when you combine `ai` with MotherDuck. [#164](https://github.com/leonardovida/duckdb-ai/pull/164)

### Fixed

- `ai_classify_labels()` returns every label of a reply such as `billing, technical`. It kept only the first label of a comma-separated, line-separated or `*` list and reported an error for a numbered list. [#165](https://github.com/leonardovida/duckdb-ai/pull/165)
- `ai_is_read_only_sql()` and the SQL functions reject `postgres_execute()`, `mysql_execute()`, `mssql_execute()`, MotherDuck and DuckLake functions that change something, such as `md_delete_flight()`, and functions that change grammar extensions or external models. They passed as read-only. [#166](https://github.com/leonardovida/duckdb-ai/pull/166)
- `WHERE a % 10 = 0 AND ai_filter(...)` calls the model only for the rows that pass the other conditions. DuckDB could run the model function first and send every row. [#167](https://github.com/leonardovida/duckdb-ai/pull/167)
- Answers that a provider stopped halfway are errors. The finish reasons `error` (OpenRouter, Mistral), `insufficient_system_resource` and `aborted` (DeepSeek), `network_error` and `sensitive` (Z.AI) and `model_length` (Mistral) returned the partial text as a complete answer. [#168](https://github.com/leonardovida/duckdb-ai/pull/168)
- `ai_enrich()` keeps the attempts of rows that a tenant budget, HTTP 402 or 408, a deadline or a cancelled request held back. Such rows counted as failed and were given up after `max_attempts`. [#169](https://github.com/leonardovida/duckdb-ai/pull/169)
- JSON Schema checks accept `123456.78` as a multiple of `0.01`, support tuples (`prefixItems`, or `items` with a list) and resolve percent-encoded `$ref` paths. Valid answers were rejected. [#170](https://github.com/leonardovida/duckdb-ai/pull/170)
- JSON Schema checks apply `if`, `then`, `else` and `dependentSchemas`. They were ignored, so an answer that broke them passed. [#171](https://github.com/leonardovida/duckdb-ai/pull/171)
- JSON functions accept a reply with a sentence after the JSON, and skip brackets in the text before it. `Here is [1]: {"a": 1}` returned `[1]`. [#172](https://github.com/leonardovida/duckdb-ai/pull/172)
- `ai_rerank()` reads `0,85` as 0.85 and rejects replies such as `1 out of 10`, `1 %` and `0.5 to 0.7`. They returned 0, 1, 1 and 0.5. [#173](https://github.com/leonardovida/duckdb-ai/pull/173)
- `ai_build_classifier()` accepts labels such as `**Billing**.`, as `ai_classify()` does, and stores the embedding model that it used. Without a configured embedding model it stored the chat model, and `ai_classify_optimized()` then failed. [#174](https://github.com/leonardovida/duckdb-ai/pull/174)
- `ai_classify()` no longer reads `C++` as the label `C`, or `café` as `caf`. A reply outside the label set is an error. [#175](https://github.com/leonardovida/duckdb-ai/pull/175)
- Generated SQL with a semicolon in a dollar-quoted string, such as `$$a;b$$`, is no longer cut off at that semicolon. [#177](https://github.com/leonardovida/duckdb-ai/pull/177)
- `ai_generate_chunks()` and `ai_prep_search()` end a paragraph at an empty line with Windows line endings, and `# comment` in a fenced code block is no longer used as the heading. Refresh stored chunks of documents with Windows line endings. [#178](https://github.com/leonardovida/duckdb-ai/pull/178)
- `ai_classify_labels()` splits a reply at Chinese, Japanese and Arabic commas. It returned only the first label for `技术、账单`. [#180](https://github.com/leonardovida/duckdb-ai/pull/180)

## 0.13.0 - 2026-12-23

### Highlights

- A crash during parallel model calls is fixed. It affects 0.12.0 and earlier versions, so an upgrade is recommended for every user. [#156](https://github.com/leonardovida/duckdb-ai/pull/156)
- `ai_enrich()` runs any row function over a table and saves the results. Later runs call the model only for new, changed or failed rows. [#157](https://github.com/leonardovida/duckdb-ai/pull/157)
- Customer-facing applications can answer conversations with `ai_chat()`, stream answers with `ai_chat_stream()`, and set a deadline, fallback models and limits for each customer. [#162](https://github.com/leonardovida/duckdb-ai/pull/162)

### Upgrading from 0.12

This release is a minor version because it changes default behavior and adds a column to `ai_usage()`.

1. Install the release with `FORCE INSTALL ai FROM community` after it reaches the community catalog, or build it from source.
2. Add the new column to tables that store `SELECT * FROM ai_usage()`, for example with `ALTER TABLE ai_usage_events ADD COLUMN tags VARCHAR;`.
3. Set `duckdb_ai_retry_count = 0` where a failure must be reported immediately or a repeated request is not acceptable.
4. Set `duckdb_ai_max_concurrent_requests` for local model servers and providers with a low rate limit.
5. Review queries that must continue after a declined or cut-off answer, and add `on_error := 'null'` or `return_result := true`.

The Compatibility section lists every behavior change.

### Features

- `ai_chat()` accepts a list of messages with the fields `role` and `content`: [#162](https://github.com/leonardovida/duckdb-ai/pull/162)
  - Text that a user writes cannot appear as a turn of the assistant, and system messages are accepted only before the first turn.
  - Providers can reuse earlier turns from their prompt cache. `prompt_cache := true` adds the cache marker that Anthropic requires.
- `ai_chat_stream()` returns one row for each piece of text. An application that runs DuckDB in its own process can display the first words before the answer is complete. The DuckDB shell and Quack servers return all rows at the end. [#162](https://github.com/leonardovida/duckdb-ai/pull/162)
- `deadline_ms` limits one model call in milliseconds, including waiting, retries and fallback models. Unlike `max_execution_time`, it follows `on_error` and `return_result`. [#162](https://github.com/leonardovida/duckdb-ai/pull/162)
- `fallback` names external models or secrets to use when a model is unavailable, too slow or declines to answer. A model that fails three times in a row is tried last, with one new attempt every 30 seconds. [#162](https://github.com/leonardovida/duckdb-ai/pull/162)
- `tenant` gives each customer separate request slots, cached answers and usage tags. `tenant_budget_usd` and `tenant_max_concurrent_requests` set the limits, and `ai_tenants()` reports requests, cost and rejections. [#162](https://github.com/leonardovida/duckdb-ai/pull/162)
- A guide describes a customer chatbot with conversation history, search with sources, limits for each customer and streamed answers. [#162](https://github.com/leonardovida/duckdb-ai/pull/162)
- `ai_enrich()` supports 20 tasks, from `classify` to `embed`: [#157](https://github.com/leonardovida/duckdb-ai/pull/157)
  - `dry_run` reports the number of calls without sending anything, and `max_calls` stops a run that would exceed it.
  - Identical texts are sent once. Results are saved during the run, so an interrupted run continues where it stopped.
  - A changed prompt, model, endpoint or option requires `refresh := true`, so that saved rows are not sent again by accident.
- HTTP 429 and 5xx responses and dropped connections are retried up to two times when `retry_count` is not set. Refused connections, timeouts, an exhausted OpenAI balance, `ai_provider_call`, endpoint provisioning and usage logs are not retried by default. [#157](https://github.com/leonardovida/duckdb-ai/pull/157)
- `ai_usage()` returns a `tags` column with the `log_tags` value of each call. `SET SESSION duckdb_ai_log_tags` applies to one connection. [#157](https://github.com/leonardovida/duckdb-ai/pull/157)
- `include_tables` accepts views, so that the SQL assistant can work with a curated layer. Views are described only when they are named, without their definition. [#159](https://github.com/leonardovida/duckdb-ai/pull/159)
- `request_options := '{"options":{"num_ctx":16384}}'` sets Ollama model options in `ai_complete()`. [#159](https://github.com/leonardovida/duckdb-ai/pull/159)
- A setup guide gives recommended settings and SQL for pipelines, applications, dashboards and hosted MotherDuck. [#157](https://github.com/leonardovida/duckdb-ai/pull/157)
- `cache := true` keeps up to 100,000 answers instead of 1,024, within the same limit of 64 MiB. Previously, running a query again over more than 1,024 different texts found no saved answer and sent every request again. [#160](https://github.com/leonardovida/duckdb-ai/pull/160)
- Row functions send up to eight requests at the same time on every machine. Previously, a machine with two CPU cores sent only two. [#160](https://github.com/leonardovida/duckdb-ai/pull/160)
- `ai_agg()` and `ai_summarize_agg()` with `GROUP BY` send the requests of several groups at the same time, up to `max_concurrent_requests` or eight for each DuckDB thread. Previously, the groups of a small result were processed one at a time. [#159](https://github.com/leonardovida/duckdb-ai/pull/159)
- `ai_query_data()` reuses its generated SQL while a table grows, because the schema text contains a rounded row count. Previously, every insert caused a new request. [#159](https://github.com/leonardovida/duckdb-ai/pull/159)
- Provider responses can be compressed in transit, which mainly shortens the download of embeddings. [#158](https://github.com/leonardovida/duckdb-ai/pull/158)

### Bug Fixes

- Parallel requests could crash the process, because threads shared network connections in a way that libcurl does not support. Each worker thread now keeps its own connections. [#156](https://github.com/leonardovida/duckdb-ai/pull/156)
- Most parallel requests opened a new connection. Requests now reuse connections, which avoids a new TLS handshake for each call. [#156](https://github.com/leonardovida/duckdb-ai/pull/156)
- An answer that a provider declined, filtered, cut off at the context window or marked as not matching the schema was returned as a normal result, for example half a sentence or an empty string. These calls now report an error, and `ai_usage()` keeps their token counts. [#158](https://github.com/leonardovida/duckdb-ai/pull/158)
- `ai_embed()` failed on more than 10 rows with DashScope, 96 with Cohere, and 100 with Gemini or Cloudflare, because requests held up to 512 texts. Requests now respect these limits. A request that another provider rejects for its number of texts is split. [#158](https://github.com/leonardovida/duckdb-ai/pull/158)
- `temperature` was sent to Claude Opus 4.7, 4.8, 5 and 5.6, Sonnet 5.6 and Fable 5, which reject it with HTTP 400. It is now omitted for Claude 4.7 and later, whichever provider serves the model. [#158](https://github.com/leonardovida/duckdb-ai/pull/158)
- Eleven current Claude models, Gemini Helium and dated model names such as `claude-haiku-4-5-20251001` had no built-in price. Their calls showed no estimated cost, and `duckdb_ai_budget_usd` rejected them. [#158](https://github.com/leonardovida/duckdb-ai/pull/158)
- Requests larger than 1 MB could wait an additional second before the body was sent. [#158](https://github.com/leonardovida/duckdb-ai/pull/158)
- `ai_sql()`, `ai_query_data()`, `ai_fix_sql()` and `ai_is_read_only_sql()` accepted statements that write through a `WITH` clause or a function. `ai_query_data()` could run an `ai_enrich()` call that a model had written. The complete statement is now checked. [#159](https://github.com/leonardovida/duckdb-ai/pull/159)
- A misspelled name in `include_tables` was ignored, and the model received an empty schema. The call now fails before a request is sent and suggests similar names. [#159](https://github.com/leonardovida/duckdb-ai/pull/159)
- Ollama removed the beginning of a prompt that did not fit its context and answered the rest. Such a call now fails and explains how to raise the context. [#159](https://github.com/leonardovida/duckdb-ai/pull/159)
- Rejected answers of `ai_fix_sql()` were recorded in `ai_usage()` as successful. [#159](https://github.com/leonardovida/duckdb-ai/pull/159)
- An error page that is not valid UTF-8, for example from a proxy, stopped the query even with `on_error := 'null'` and made `ai_usage()` fail for the rest of the session. Invalid bytes are now shown as `?`. [#160](https://github.com/leonardovida/duckdb-ai/pull/160)
- HTTP 408 is retried like other brief failures, and the `retry-after-ms` header of OpenAI and Azure is respected. [#160](https://github.com/leonardovida/duckdb-ai/pull/160)

### Compatibility

- Calls that previously returned a declined or cut-off answer now fail. Use `on_error := 'null'` or `return_result := true` where one row must not stop a query. [#158](https://github.com/leonardovida/duckdb-ai/pull/158)
- The default output limit for Claude 4.7 and later is 16,000 tokens instead of 4,096, because thinking counts towards it. Set `max_tokens` to keep the previous limit. [#158](https://github.com/leonardovida/duckdb-ai/pull/158)
- `ai_is_read_only_sql()` and `ai_validate_read_only_sql()` reject functions with side effects, such as `nextval()`, `query()`, `ai_enrich()` and `ai_clear_cache()`. [#159](https://github.com/leonardovida/duckdb-ai/pull/159)
- `ai_schema_prompt()` reports `estimated_rows` rounded to one significant digit. [#159](https://github.com/leonardovida/duckdb-ai/pull/159)
- Set `duckdb_ai_max_concurrent_requests` for a local model server or a provider with a low rate limit if eight parallel requests are too many. [#160](https://github.com/leonardovida/duckdb-ai/pull/160)
- A failing call can take several seconds longer and can use up to three requests. A provider may charge for a failed request. An explicit `retry_count`, `duckdb_ai_retry_count` or `DUCKDB_AI_RETRY_COUNT` keeps its previous meaning. [#157](https://github.com/leonardovida/duckdb-ai/pull/157)
- `ai_usage()` has one additional column, in the last position. An `INSERT` from `SELECT *` into an existing table fails until the column is added. [#157](https://github.com/leonardovida/duckdb-ai/pull/157)

### Maintenance

- The documentation website uses patched versions of `semver`, `http-cache-semantics` and `parse5` 8. The extension does not contain these packages. [#161](https://github.com/leonardovida/duckdb-ai/pull/161)

## 0.12.0 - 2026-12-22

### Highlights

- `ai_config()` shows the provider, model, endpoint and key source that each kind of call uses, and what is missing, without contacting a provider. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- Error messages state how to continue. They suggest the closest option or provider name, show how to supply a missing key, and explain connection failures. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)

### Upgrading from 0.11

This release is a minor version because it changes the behavior of some existing configurations and error values.

1. Install the release with `FORCE INSTALL ai FROM community` after it reaches the community catalog, or build it from source.
2. Review environments that set both a generic variable, such as `DUCKDB_AI_API_KEY`, and a provider variable, such as `HF_TOKEN`. The provider variable now always takes precedence.
3. Review pipelines that parse the `error` field of `ai_try_complete` or `ai_classify_result` as JSON. The field now contains plain text.
4. Run `SELECT * FROM ai_config();` to confirm the resulting configuration.

The Compatibility section lists every behavior change.

### Features

- `ai_config()` accepts `provider`, `model`, `secret`, `profile` and `base_url` to check a specific call. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- `<PROVIDER>_EMBEDDING_MODEL` and `DUCKDB_AI_EMBEDDING_MODEL` set the embedding model separately from the chat model. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- `OLLAMA_HOST` accepts the same forms as Ollama, including a host without a scheme or port. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- Provider names accept hyphens in place of underscores, and the documented `deepinfra_ai` alias is available. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- Request preparation takes less time per row for completions, embeddings and cached calls. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)

### Bug Fixes

- A positional model or provider was ignored when `profile` was also set in `ai_complete_record`, `ai_query_data` and the aggregate functions. The explicit argument now takes precedence. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- `ai_try_complete` and `ai_classify_result` returned a serialized exception in `error`. They now return the message, as `return_result := true` does. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- `max_context_chars` counted bytes, so aggregates over non-ASCII text were split early or failed. It now counts Unicode characters, as documented. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- Usage logs reported `prompt_chars` in bytes. They now match `ai_usage()`. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- A NULL value for `label_descriptions`, `instructions` or `examples` raised an error. It is now treated as unset, like other options. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- A blocked host was not recorded in `ai_usage()` for embedding calls. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- An error could include an entire provider response of several megabytes. Long provider messages are now truncated. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)

### Compatibility

- Provider variables take precedence over generic `DUCKDB_AI_*` variables for every provider. Previously the generic value could override `HF_TOKEN`, `CLAUDE_API_KEY`, `DATABRICKS_TOKEN`, `SNOWFLAKE_PAT` and `SNOWFLAKE_TOKEN`. Remove the provider variable to keep using the generic one. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- The `error` field of `ai_try_complete` and `ai_classify_result` contains plain text. Update any query that extracts `exception_message` from it. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- Groups of non-ASCII text can hold more input per aggregate request, because `max_context_chars` counts characters. Lower the value to keep the previous request size. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- Settings such as `duckdb_ai_retry_count` and `duckdb_ai_log_sample_rate` reject values below -1. Previously such values were ignored. Use -1 to restore the default. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- `ai_provision_endpoint` rejects NULL options. Omit `dry_run` to keep the default of `true`. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)

### Maintenance

- The provider catalog, model prices, JSON handling and function descriptions have their own source files. `make smoke` runs its suites in parallel. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)
- A troubleshooting guide lists common errors with their causes and fixes. `AGENTS.md` maps each kind of change to its source file. [#155](https://github.com/leonardovida/duckdb-ai/pull/155)

**Full diff:** https://github.com/leonardovida/duckdb-ai/compare/v0.11.0...v0.12.0

## 0.11.0 - 2026-12-13

### Highlights

- Choose a model using your own examples. `ai_eval` reuses successful predictions, compares eligible models by estimated cost and checks the finalist on a separate holdout. Serve with `ai_auto` or pin a qualified run for a controlled rollout. [#150](https://github.com/leonardovida/duckdb-ai/pull/150) [#152](https://github.com/leonardovida/duckdb-ai/pull/152)
- Turn OpenTelemetry exports into reviewed test cases in DuckDB, DuckLake or an attached Iceberg catalog. Sample frequent questions or failures locally and optionally ask a reference model for drafts. Only approved answers enter the case set. [#151](https://github.com/leonardovida/duckdb-ai/pull/151)

### Features

- Grade saved agent outcomes without a model call, inspect failures by slice and trial, and request a separate rubric judgment when needed. [#150](https://github.com/leonardovida/duckdb-ai/pull/150)
- Preview decision batches with `ai_decision_plan`, use Gemini Decision 1 and opt into multi-row requests with `pack_rows := true`. Measure binary predictions and compare candidate thresholds and prices with `ai_evaluate_binary` and `ai_select_model`. [#142](https://github.com/leonardovida/duckdb-ai/pull/142) [#143](https://github.com/leonardovida/duckdb-ai/pull/143)
- Set per-query request limits, stop new calls after repeated failures and reserve estimated spend across connections with a shared USD budget. Inspect reservations and overruns with `ai_budget()`. [#142](https://github.com/leonardovida/duckdb-ai/pull/142) [#144](https://github.com/leonardovida/duckdb-ai/pull/144)
- Submit OpenAI chat and embedding Batch jobs, resume after a restart and retry only failed rows. Results retain the original input IDs. [#147](https://github.com/leonardovida/duckdb-ai/pull/147)
- Store prompt, model and dataset revisions with `PRAGMA ai_init_registry`. Scope SQL generation and schema previews to dbt semantic models. [#145](https://github.com/leonardovida/duckdb-ai/pull/145) [#146](https://github.com/leonardovida/duckdb-ai/pull/146)
- Inspect response reuse with `ai_cache_stats()`, isolate cached responses with `cache_namespace` and preview resumable enrichment before dispatch. [#142](https://github.com/leonardovida/duckdb-ai/pull/142)

### Bug Fixes

- Repeated decisions and embeddings share work when caching is enabled. Concurrent embedding requests share cache misses, and clearing the cache prevents in-flight responses from refilling it with stale answers. [#142](https://github.com/leonardovida/duckdb-ai/pull/142)
- Decision requests and Jev classification and filtering reserve only input tokens, avoiding false rejections near a context limit. [#142](https://github.com/leonardovida/duckdb-ai/pull/142) [#148](https://github.com/leonardovida/duckdb-ai/pull/148)
- Simple dbt metrics retain their resolved input measures in SQL assistant context. [#149](https://github.com/leonardovida/duckdb-ai/pull/149)

### Maintenance

- Evaluation previews count cached keys without reading answer bodies. Refreshes stream saved predictions for the active candidate and split. [#152](https://github.com/leonardovida/duckdb-ai/pull/152)

### Tooling and Release

- The offline Python adapter converts closed OTLP JSON exports to normalized JSONL. The mock-provider suite exercises the trace and model-selection cookbooks. [#150](https://github.com/leonardovida/duckdb-ai/pull/150) [#151](https://github.com/leonardovida/duckdb-ai/pull/151)

### Compatibility

- Existing model defaults and SQL result types are preserved. Multi-row packing shares context between rows and remains opt-in outside Jev's existing batching behavior. [#142](https://github.com/leonardovida/duckdb-ai/pull/142)
- This release targets DuckDB 2.0. Evaluation and review tables retain plaintext data. Use separate storage and permissions across trust boundaries. Serialize writers to lakehouse trace tables. [#150](https://github.com/leonardovida/duckdb-ai/pull/150) [#151](https://github.com/leonardovida/duckdb-ai/pull/151)
- Automatic refresh can make calls when examples change. A pinned run skips refresh and remains active until you switch or withdraw it. [#152](https://github.com/leonardovida/duckdb-ai/pull/152)

### Verification

- All 13 SQL suites passed locally on DuckDB 2.0.0 and 2.0.1. Mock-provider tests covered restart, selective retry, held-out qualification and pinned rollback. [#151](https://github.com/leonardovida/duckdb-ai/pull/151) [#152](https://github.com/leonardovida/duckdb-ai/pull/152)
- Local DuckLake and Apache Iceberg REST fixture checks covered trace import, replay, conflict rejection and sampling. No live model inference or production data was used. [#151](https://github.com/leonardovida/duckdb-ai/pull/151)

**Full diff:** https://github.com/leonardovida/duckdb-ai/compare/v0.10.0...v0.11.0

## 0.10.0 - 2026-12-12

### SQL and models

- Pass `return_result := true` to row functions to get a typed `value`,
  plain `error`, `provider` and `model`. NULL inputs still skip inference.
  Existing calls keep their return types.
- Discover built-in routes and pricing with `ai_model_catalog()`. Preview a
  decision locally with `ai_decision_request_json()`. Ask a yes/no question
  as a string in `ai_decide`, or set `include_probabilities := true` for
  choice and score maps.
- Use OpenAI Decisions with GPT-6 Luna. New catalog entries include Jev
  1.14, Clef 2 and Omni, Perplexity Decider and Flash v1.3, and local
  Ollama decision models. Native decision requests support OpenAI,
  Perplexity and Cloudflare, including Clairic fields.
- Updated model coverage includes GPT-6.3 Astra, GPT-6.2 Astra and Sol,
  GPT-6.1 Terra, Claude Fable 5.2, Gemini 4, Mistral Large 4, DeepSeek V4
  Pro, MiniMax M4, GLM-5.4 and recent OpenRouter routes. Defaults are
  unchanged. Check the catalog's source links for pricing and access.
- Built-in estimates distinguish GPT-6 Luna chat and decision rates,
  account for long GPT-6 and GPT-5.6 inputs and update Clef Flash pricing.

### Runtime fixes and compatibility

- `ai_embed` batches interleaved model and provider arguments by their full
  configuration. In NULL mode, successful requests, cache hits and successful
  halves of a split request survive independent failures. `ai_similarity`
  and `ai_classify_optimized` isolate the affected pairs and fallbacks.
- Standard embedding responses now reject invalid vectors, extra results
  and invalid scalar indexes. When dimensions change, each incompatible
  cached entry produces a diagnostic and is evicted.
- Chunking materializes text as DuckDB consumes it. Recursive chunking skips
  chunks that repeat only the previous overlap. Documents affected by that
  correction receive new chunk IDs. Generated hashes now use exactly 16
  hex digits across platforms. Rebuild stored chunks and vectors together
  if affected by duplicate chunks, sign-extended 32-digit hashes or a
  locale-specific decimal separator in the old IDs. Empty documents skip
  enrichment.
- The resumable enrichment example skips usage snapshots on no-op reruns.
- Local builds on a DuckDB release tag now use its version for extension
  downloads, so the Quack smoke test can find matching binaries.
- Updated the documentation site's dependencies. Building the site requires
  Node.js 20.19 or later.

## 0.9.3 - 2026-11-17

This release preserves the 0.9.2 SQL API. It fixes two process crashes, a case
where a lateral `ai_prep_search` call sent a provider key to another provider,
and several per-row error handling defects. It targets DuckDB 2.0.0.

### Performance

- `ai_classify_optimized` parses each distinct classifier artifact once per
  chunk instead of once per row. With a 10-label, 3072-dimension artifact,
  4000 rows took 12.8 seconds and 680 MB before and take 1.4 seconds and 53 MB
  now.

### Fixed

- NULL rows returned by `ai_try_complete`, `ai_extract_record`,
  `ai_classify_result` and `ai_classify_optimized` are NULL in every field.
  Previously the struct was NULL while its fields held uninitialized values, so
  `count(r.response)` counted NULL rows and reading a field could crash the
  process.
- `ai_complete_record` and `ai_extract_record` accept a response schema with a
  recursive `$ref`. The recursive property is returned as JSON text.
  Previously binding such a schema crashed the process. A schema whose shared
  references expand to more than 10000 properties now fails with an error
  instead of binding for minutes.
- A lateral `ai_prep_search` call resolves credentials per row, after the
  row's `provider`, `secret` and `profile` options are applied. Previously the
  secret was resolved once at bind, so a per-row `secret` was ignored and the
  key of the session provider's secret could be sent to the provider a row
  named.
- An empty input no longer fails the other rows of an `ai_embed` or
  `ai_similarity` batch under `on_error := 'null'`. Previously every row that
  shared the request returned NULL and no request was sent.
- A response cut at the token limit that contains only reasoning and no text
  reports that `max_tokens` was reached and keeps its token counts in
  `ai_usage()`. Previously it failed as an unreadable response without token
  counts.
- Response bodies quoted in errors are limited to 4096 bytes, and the provider
  key is redacted from an unreadable completion or embedding response.
  Previously such a response was quoted whole and unredacted, up to the
  response size limit, in the error and in `ai_usage()`.
- Identical cached requests from different threads or connections that wait
  on one provider call report its error text as the caller that sent it does.
  Previously the waiting callers received the error wrapped a second time as
  JSON.
- `ai_schema_prompt` and `ai_sql` with `sample_rows` truncate long sample
  values on a character boundary. Previously a long multibyte value failed
  with an invalid Unicode error.
- `ai_agg` with a `max_context_chars` smaller than one multibyte character no
  longer splits that character into invalid UTF-8.
- A batched embedding response that contains an empty vector is rejected, as
  it already was for a single input.
- Token totals for Anthropic, Ollama and decision responses, and the totals in
  `ai_usage_summary()`, no longer overflow when counts near the BIGINT limit
  are added.
- `ai_decide` with `provider := 'cloudflare'` rejects a model name that
  contains `?`, `#`, `%`, `..` or whitespace, since the model becomes part of
  the request URL.
- A malformed `DUCKDB_AI_CONNECT_TIMEOUT_SECONDS` no longer leaks the request
  header list, and allocation failures while reading a response are reported
  as request failures.

### Maintenance

- `test/smoke/repository_pass3_smoke.py` covers these fixes against a mock
  provider and runs as part of `make smoke`.

## 0.9.2 - 2026-11-02

This release preserves the 0.9.1 SQL API. It keeps provider credentials and
network access under the server owner's control when a DuckDB instance serves AI
functions to remote clients over Quack. It targets DuckDB 2.0.0.

Setups that send an API key from the environment or from a `TYPE duckdb_ai`
secret to a `base_url` set in the session, such as a gateway, need a
configuration change before upgrading. The first item under Changed describes
it.

### Added

- A guide for serving AI functions to remote DuckDB clients over Quack, DuckDB
  2.0's client-server protocol: loading the extension on the server, keeping
  provider credentials there, and what clients share.

### Changed

- API keys are only sent to the origin (scheme, host and port) they are
  configured for. A key from a `TYPE duckdb_ai` secret goes to that secret's
  `BASE_URL`, otherwise to the provider's built-in endpoint or its base URL
  environment variable, plus any host in `DUCKDB_AI_ALLOWED_HOSTS`. Previously
  a query-level `base_url`, `duckdb_ai_base_url` or external model `location`
  could send the key to any host, which let remote clients of a shared server
  send its key elsewhere. Setups that pair an environment or secret key with a
  session `base_url`, for example a gateway, now fail with an error that names
  the fix: store `BASE_URL` in the secret, set the provider's base URL
  environment variable, or list the host in `DUCKDB_AI_ALLOWED_HOSTS`.
- The `DUCKDB_AI_ALLOWED_HOSTS` environment variable now applies to every
  request. Previously it was only the default for `duckdb_ai_allowed_hosts`, so
  a session could replace it with a wider list. Sessions can still narrow it.
- With `enable_external_access = false`, provider and usage-log requests to an
  endpoint that DuckDB's `allowed_directories` or `allowed_paths` permit are
  sent. In 0.9.1 every provider request failed once external access was
  disabled, so a locked-down server could not reach its provider.

### Maintenance

- `test/sql/server_guards.test` and `test/smoke/quack_server_smoke.py` cover
  credential binding, the environment allowlist and a real Quack server.
  `make smoke` runs the Quack smoke test.

## 0.9.1 - 2026-11-02

This release preserves the 0.9.0 SQL API. It makes embedding and similarity
workloads faster and enforces `enable_external_access` for provider requests.
It targets DuckDB 2.0.0.

### Performance

- Independent embedding batches for `ai_embed`, `ai_similarity` and the
  classifiers are sent concurrently on the provider executor instead of one
  after another, within the `max_concurrent_requests` limit. Batches can
  therefore reach the provider in any order, and when one batch fails, batches
  already in flight complete before the error is raised.
- `ai_similarity` no longer serializes threads behind the query cache lock while
  an embedding request is in flight, and scores rows without copying vectors.
- Embedding response cache entries, `ai_embed` result lists,
  `ai_count_tokens`, `ai_generate_chunks` and `ai_prep_search` use less CPU.
  Results are unchanged.

### Changed

- Provider and usage-log requests honor `SET enable_external_access = false`
  and fail with a `Permission Error`, including requests to a local model
  server. Previously the extension's own HTTP client ignored the setting.
  Functions that only build requests, such as `ai_completion_request_json`,
  keep working.
- Retry waits requested by a provider `Retry-After` header are capped at 60
  seconds, like computed backoff. Previously a header could pause a query for
  up to an hour before each retry.

### Fixed

- JSON numbers in provider responses, `ai_rerank` and `ai_score` replies, and
  `DUCKDB_AI_LOG_SAMPLE_RATE` are parsed independently of the process locale.
  Previously a host process that set a comma-decimal `LC_NUMERIC` locale read
  `0.85` as `0`. Classifier artifacts, classifier metadata, schema context and
  SQL cache keys are also written with the classic locale.
- `DUCKDB_AI_TIMEOUT_SECONDS`, `DUCKDB_AI_CONNECT_TIMEOUT_SECONDS`,
  `DUCKDB_AI_RETRY_COUNT` and `DUCKDB_AI_RETRY_BACKOFF_MS` are validated the
  same way on every request path. Previously some paths accepted trailing text
  such as `30s` and silently replaced a zero or negative timeout with 120.
- `ai_fix_sql(mode := 'line')` no longer fails with an internal conversion
  error when an error message contains an implausibly long line number.
- `ai_generate_chunks` called laterally no longer resolves AI provider secrets
  it never uses, so a misconfigured profile cannot break plain text chunking.

### Maintenance

- `make smoke` runs the deterministic smoke suites that CI runs, and CI,
  `CONTRIBUTING.md`, `AGENTS.md` and the agent guide use it. The reliability
  smoke picks the shared-library suffix for macOS or Linux.
- Smoke tests and benchmarks set `DUCKDB_AGENT_MODE=0`, so they pass when a
  coding agent runs them. DuckDB 2.0's CLI otherwise switches to Markdown
  output under agents.
- New `test/sql/external_access.test` covers the external-access behavior.
- Removed committed `__pycache__` files and ignored them everywhere.
- Moved the 0.6.x sweep reports next to their benchmark evidence in
  `test/benchmarks/`, removed the completed provider rollout plan, and made
  `CLAUDE.md` import `AGENTS.md` instead of duplicating it.

## 0.9.0 - 2026-10-26

This release moves the extension to DuckDB 2.0.0. It loads only in DuckDB
2.0; 0.8.4 remains the DuckDB 1.5.6 release.

### Changed

- Build, test and distribute against DuckDB 2.0.0 and extension CI tooling
  `v2.0-cyanoptera`, including the sanitizer host and platform builds.
- Named options are real keyword arguments. Scalar and aggregate functions take
  their inputs by position, positional model/provider values after them, and
  `name := value` options last, so DuckDB itself matches them:
  - A misspelled option name is an error. Previously a misspelled option with a
    text value, such as `modle := 'gpt-x'`, was silently used as the positional
    model.
  - An argument passed by position stays positional whatever its column is
    called; a column named `temperature` is no longer read as that option.
  - A positional argument after a named option is rejected.
- `ai_agg`, `ai_summarize_agg` and `ai_build_classifier` are single overloads
  with positional and named options instead of fixed-arity overload lists.

### Added

- AI calls honor DuckDB 2.0's `max_execution_time`. Waits on cached responses,
  retry backoff and requests in flight stop at the deadline with DuckDB's own
  timeout error.

### Fixed

- A cancelled or timed-out query now fails in every `on_error` mode. Previously
  `on_error := 'null'`, `ai_try_complete` and the capturing classifiers turned
  the interruption into NULL or error rows and returned a result.
- `ai_sql` and `ai_schema_prompt` qualify tables in nested schemas (new in
  DuckDB 2.0) with their full schema path. A qualified `include_tables` or
  `exclude_tables` entry must name that whole path, so `reports.q3` does not
  match `finance.reports.q3`.

## 0.8.4 - 2026-10-23

### Fixed

- Preserve existing record projection types for schema references whose paths
  traverse arrays while enforcing their constraints locally. The 0.8.3 build
  candidate unintentionally changed these projections from `VARCHAR` to the
  referenced type. It was held before GitHub release publication; its tag is
  retained unchanged.
- Includes the schema-reference validation, retry-attribution and maintenance
  changes listed below.

## 0.8.3 - 2026-10-23 (unpublished build candidate)

### Fixed

- JSON responses now enforce constraints behind local `$ref` definitions in
  `ai_complete_json`, `ai_complete_record`, and `ai_extract_record`. Previously,
  record binding followed those references but local response validation
  silently skipped them, accepting values that violated referenced types,
  bounds, or required fields. Reference siblings also apply. Encountered
  unresolved, unsupported, cyclic, or excessively nested references fail
  validation instead of being accepted.
- Failed provider transports retain their actual retry count in `ai_usage()`,
  including packed embeddings and redaction. Cache waiters still report zero
  retries and token/cost accounting is unchanged.

### Maintenance

- Share checked JSON integer conversion across provider response readers while
  preserving overflow rejection and lookup precedence.

## 0.8.2 - 2026-10-16

### Fixed

- TypeSafe decision replies with an explicit JSON `null` confidence now retain
  their answers in `ai_jev` and `ai_decide`, with SQL NULL confidence fields.
  Previously, the provider validator rejected an otherwise valid response,
  failing every row in the affected batch. Invalid non-null confidence values
  still fail validation.

## 0.8.1 - 2026-10-09

### Fixed

- Very large positive `max_tokens` values no longer overflow the estimated
  input-plus-output token count. Declared context windows reject oversized
  requests before HTTP, and token pacing reserves the configured window instead
  of treating an overflowed estimate as zero. Without a declared context window,
  large positive output limits remain valid and are sent unchanged.

## 0.8.0 - 2026-10-08

This release refreshes default models and built-in prices for current provider
catalogs. SQL functions, options and result shapes are unchanged. Calls that
rely on a provider's default model now use a different model; pass
`model := ...` or set `MODEL` in a secret to keep the previous one.

### Added

- Built-in pricing and request compatibility for Claude Haiku 5.5
  (`claude-haiku-5-5`), Gemini 3.8 Flash (`gemini-3.8-flash`, with Google's
  introductory rate through 2026-12-31), DeepSeek V4.1 Flash (`deepseek-flash`),
  Grok 4.7, Cloudflare Clef-flash, Perplexity `pplx-decider-v1.1-27b` and
  OpenRouter `anthropic/claude-haiku-5.5`.

### Changed

- New default models:
  - `anthropic`: `claude-haiku-5-5` (was `claude-haiku-4-5`). It costs a tenth
    as much, uses adaptive thinking by default and counts about 30% more tokens
    for the same text.
  - `gemini`: `gemini-3.8-flash` (was `gemini-3.7-flash`), at the same price.
  - `vertex`: `google/gemini-3.8-flash` (was `google/gemini-2.5-flash`, which
    Vertex retires in October 2026).
  - `deepseek`: `deepseek-flash` (was `deepseek-v4-flash`, retired by DeepSeek
    and temporarily routed to `deepseek-flash`).
  - `azure`: `gpt-5.6-luna` (was `gpt-4o`, which Azure no longer offers to new
    deployments).
  - `fireworks`: `accounts/fireworks/models/gpt-oss-120b` (was `gpt-oss-20b`,
    removed from Fireworks serverless).
  - `nebius`: `Qwen/Qwen3-30B-A3B-Instruct-2507` (was
    `meta-llama/Meta-Llama-3.1-70B-Instruct`, no longer served).
  - `mimo`: `mimo-v2.6-flash` (was `mimo-v2.5-pro`, which retires on 2026-10-21).
  - `qianfan`: `ernie-5.1` (was `ernie-4.5-turbo-128k`, which retires on
    2026-10-29).
  - `ai_decide` with `perplexity`: `pplx-decider-v1.1-27b` (was
    `pplx-decider-v1-27b`).

### Fixed

- Built-in cost estimates use current rates: DeepSeek Flash at $0.30/$1.20 per
  million tokens (was $0.44/$1.32), Perplexity decision models at $0.02 per
  million input tokens (was $0.04), and Claude Sonnet 5.5 cache reads at 5% of
  the input rate (was 10%).
- `temperature` is omitted for models that reject non-default sampling
  parameters: Claude Haiku 5.5, Gemini 3.8 Flash, Gemini 3.x models on Vertex,
  and Claude 5.5-generation and Fable 5.1 endpoints on Databricks. Previously
  these requests could fail when `temperature` was set.

### Documentation

- Provider guides list the new defaults and note that Together no longer serves
  embeddings serverlessly, so its default embedding model needs a dedicated
  endpoint.

## 0.7.0 - 2026-10-06

### Added

- `ai_decide(state, questions, provider := ...)` answers typed questions with
  any supported decision model and returns the same typed `STRUCT` as `ai_jev`.
  It supports TypeSafe Jev, Cloudflare Clef and Clef-flash on Workers AI,
  Perplexity `pplx-decider-v1-27b`, local Ollama decision models such as
  `nimble` and `tev1`, and any `/v1/systemone` endpoint through the new
  `systemone` provider. Questions can carry their own `instructions`.
  `ai_jev` is unchanged and remains available as the TypeSafe-only form.

### Documentation

- New [chain AI steps](docs/cookbooks/chain-ai-steps.md) cookbook and agent
  guide section. They cover calling each model function once per row,
  skipping failed and NULL rows downstream, branching with `CASE`, and
  checkpointing each step so reruns only retry missing rows. A new smoke test
  pins these call counts and runs the cookbook SQL.
- Reworked docs for readers and agents: one documented order for how call
  options, profiles, session settings and secrets combine; `ai_decide` model
  resolution; missing providers (TypeSafe, systemone, Xiaomi MiMo) and aliases
  in the provider tables; and fixes to examples that failed as written.
- New cookbooks for routing rows by decision confidence and for evaluating a
  prompt or model on a labeled sample before a batch run.
- Function and setting descriptions shown by `duckdb_functions()`,
  `duckdb_settings()` and the community extension page now say what each one
  does and use consistent examples.

### Maintenance

- Build and test against DuckDB 1.5.6 and matching extension CI tooling. This
  includes the upstream fix for LIMIT/OFFSET pushdown across volatile
  projections, preserving evaluation order for model-backed SQL expressions.
  The sanitizer host and platform/distribution builds use the same version.
  OFFSET can evaluate model calls for skipped rows; paginate in an input
  subquery when pagination should happen before inference.

### Fixed

- Functions accept DuckDB native types and the usual ways of passing values:
  - Text inputs accept any type (numbers, dates, UUIDs, lists, structs, whole
    rows), sent as their text form.
  - A column or macro parameter in a positional slot is read as the per-row
    model, provider or instruction instead of being rejected as an unknown
    named option.
  - Prepared-statement parameters and macro parameters work for named options,
    JSON Schemas, `ai_decide` questions and classifier labels.
  - Labels accept fixed-size arrays, JSON-array strings and a `MAP` of label to
    description. Previously these were split into wrong labels.
  - `ai_decide` criteria accept any key, value or level type that casts to text,
    such as `MAP {true: ..., false: ...}` or `VARCHAR[3]` levels.
  - JSON options (`response_schema`, `request_options`, `metadata`,
    `label_descriptions`, `examples`) accept a `STRUCT`, `MAP` or list.
  - `include_tables` and `exclude_tables` accept a single table name.
  - A NULL named option keeps the default instead of raising an error.
- `ai_generate_chunks` and `ai_prep_search` can chunk a column with a lateral
  join (`FROM docs d, ai_generate_chunks(d.body)`).
- `ai_agg(..., instruction := ...)` and `task := ...` no longer fail with
  "requires a constant instruction argument".
- An empty label list, a NULL label or duplicate labels now raise an error
  (or follow `on_error`) before any request is sent, instead of returning NULL
  or paying for a request.
- `ai_extract_record` and `ai_complete_record` reject JSON Schemas whose
  property names are empty or differ only in case, instead of building a
  `STRUCT` that cannot be stored.
- `ai_decide` no longer sends the chat model stored in an Ollama, Cloudflare or
  Perplexity secret to the decision endpoint, and TypeSafe decisions no longer
  pick up a chat model from `DUCKDB_AI_MODEL`. `TYPESAFE_DECISION_MODEL` is
  accepted alongside `TYPESAFE_MODEL`.
- Model replies are read the way small and local models actually write them:
  - `ai_classify`, `ai_classify_labels` and `ai_classify_result` accept a label
    wrapped in markdown or quotes, after a `Label:` prefix, with trailing
    punctuation or followed by an explanation. Multi-label replies may be
    unquoted (`[billing, other]`), a bare label or a bullet list, and repeated
    labels are de-duplicated instead of failing.
  - `ai_filter` accepts `True.`, `**Yes**`, `"false"` and an answer followed by
    a reason. `ai_rerank` accepts `Score: 0.8`, `0.8 - relevant` and
    `{"score": 0.8}`, and no longer reads hex such as `0x1p-1` as a score.
  - `ai_complete_json`, `ai_extract_record` and `ai_complete_record` find the
    JSON inside a code fence or after a sentence. `ai_extract` drops a code
    fence, and text outputs no longer keep leading or trailing whitespace.
  - A leading `<think>` reasoning block is removed. A reply cut off by
    `max_tokens`, or one that contains only reasoning, now raises an error (or
    follows `on_error`) instead of returning partial text.
  - `ai_sql`, `ai_query_data` and `ai_fix_sql` find the query after prose,
    inside a one-line fence or after a `SQL:` label, and ignore text after it.
  - `ai_decide` matches a choice that differs only in case or surrounding
    spaces, and returns NULL for `"confidence": null`.
- JSON Schemas map to the expected column types: local `$ref`/`$defs` (as
  generated by pydantic), `anyOf`/`oneOf` with one non-null branch
  (`Optional[int]` becomes `BIGINT`), and `["integer", "number"]` becomes
  `DOUBLE`. Properties with several types become `VARCHAR` instead of failing
  on valid values.
- Deeply nested JSON replies (more than 512 levels) return an error instead of
  crashing the process.
- Usage rows keep the provider's token counts when a reply fails validation,
  record the reason when `ai_query_data(..., on_error := 'null')` swallows an
  error, store plain error messages, and report Ollama's cached prompt tokens.
- `ai_fix_sql` in line mode rejects an error that points past the last line of
  the query instead of accepting any reply. Errors name the function that
  failed (`ai_extract_record`, not `ai_complete_record`).
- Classifier centroid accumulation avoids overflowing finite embeddings. Labels
  preserve commas, escaped characters, literal quotes, whitespace, and fences
  through training and fallback; ambiguous duplicate labels fail early.
- Generated SQL cache keys include resolved credentials and model profiles, so
  credential rotation and profile replacement invalidate earlier entries.
- Completion token reservations and input limits include system prompts and
  response schemas.
- Release signing uses private temporary staging with failure cleanup. Unsigned
  reruns reset signatures; unsupported signature sizes fail explicitly, and
  WebAssembly compression and upload headers agree for every wasm target.

### Changed

- `ai_usage()` returns NULL instead of `-1` for counts the provider did not
  report (tokens, cached tokens, character counts, dimensions) and for
  `http_status` when no HTTP call was made, so `sum()` and `avg()` are correct.
  `ai_usage_summary()` returns NULL `total_tokens` and `estimated_cost_usd` when
  no call in the group reported them. Replace `col < 0` checks with
  `col IS NULL`.
- Character counts in `ai_usage()` count Unicode characters instead of bytes.
- `ai_sentiment` always returns `positive`, `neutral` or `negative`. Other
  replies raise an error or follow `on_error`.
- `STRUCT` fields from `ai_extract_record` and columns from
  `ai_complete_record` follow the order of the JSON Schema properties instead
  of alphabetical order. Select fields by name rather than position.

### Performance

- Generated SQL cache recency updates take constant time. Retained key and SQL
  text is bounded by 64 MiB as well as the existing 1,024-entry limit.

### Diagnostics and validation

- Added `ai_query_cache_stats()` and `ai_usage_totals()` without changing existing
  result schemas. Resumable enrichment persists batch counters with its results.
- Classifier sampling now selects distinct texts across the entire relation using
  stable bottom-k priorities, with identical texts isolated from holdout leakage.
- Model profiles support conservative `token_estimate_multiplier` margins.
  `context_size` reserves output as well as input; `max_input_tokens` remains an
  independent input-only limit.
- Accuracy thresholds and required-label gates are available in the labeled
  evaluator, with independent multilingual synthetic fixtures in CI.
- CI now exercises owned C++ ASan/UBSan, deterministic schema/chunk fuzz cases,
  shared-connection stress, and macOS/Windows extension checks on every change.

### Evaluation

- The labeled Jev evaluator reports per-class precision, recall, F1, support,
  macro F1, answer coverage, and a confusion matrix including failed predictions.

## 0.6.1 - 2026-10-01

### Fixed

- Typed completion validation now runs before success accounting and evicts
  rejected cached responses. Record projection preserves exact 64-bit integers
  and respects `fail_on_error` for projection failures.
- JSON Schema validation now enforces union types and nested boolean schemas,
  counts Unicode code points, compares decimal lexemes exactly, and validates
  integer divisibility without narrowing large values to 64 bits.
- Cosine similarity handles extreme finite embedding magnitudes, and cached
  embeddings retain double precision.
- Classifier holdouts retain training examples for each observed class; artifacts
  without validation examples are marked unusable.
- Batch-size recommendations reject results outside the BIGINT range.

### Performance

- Chunk metadata advances through the document instead of rescanning every
  prefix. Usage-buffer eviction now takes constant time, and per-request model
  pricing avoids copying the complete price catalog.

### Maintenance

- CI now analyzes extension sources directly under `src/` with clang-tidy.
- Added deterministic regressions and updated three documentation dependencies
  to versions without currently reported npm audit vulnerabilities.

## 0.6.0 - 2026-09-30

### Added

- `ai_jev(text, questions)` returns named choices, rubric scores, probabilities
  and confidence as typed SQL fields. It batches up to 32 rows per request,
  preserves row identity, and keeps existing Jev entry points unchanged.
  [#101](https://github.com/leonardovida/duckdb-ai/pull/101)

- A labeled-data Jev batch evaluation example compares batch sizes 1, 8, 16 and
  32 with row-level predictions, accuracy, agreement coverage, request
  operations and token usage. [#104](https://github.com/leonardovida/duckdb-ai/pull/104)

- Built-in pricing and request compatibility now cover GPT-6 Astra, GPT-6.1
  Sol, GPT-6 Sol, GPT-6 Luna, Claude Fable 5.1, Claude Opus 5.5 and Claude
  Sonnet 5.5. [#112](https://github.com/leonardovida/duckdb-ai/pull/112)

### Fixed

- Numeric `DUCKDB_AI_*` environment settings now reject valid prefixes followed
  by trailing text, so values such as `0junk` cannot silently change retry,
  cache, concurrency, token-limit or logging behavior.
  [#106](https://github.com/leonardovida/duckdb-ai/pull/106)

- Provider cache reads and writes now contribute to token totals and cost
  estimates using model-specific rates. Unsupported sampling parameters are
  omitted for the new reasoning models while GPT-6 Sol and Luna retain their
  temperature behavior with reasoning disabled.
  [#112](https://github.com/leonardovida/duckdb-ai/pull/112)

### Changed

- Added shared provider response-format validation for no-schema requests while
  preserving provider-specific JSON and schema-first behavior.
  [#99](https://github.com/leonardovida/duckdb-ai/pull/99)

- Consolidated usage snapshots, usage statistics, usage clearing and response
  cache clearing around shared database-scoped runtime state operations.
  [#100](https://github.com/leonardovida/duckdb-ai/pull/100)

- Reused successful `patternProperties` matches when validating
  `additionalProperties`, keeping validation order and SQL behavior stable.
  [#110](https://github.com/leonardovida/duckdb-ai/pull/110)

- Shared scalar and cached batch embedding validation and rejected-response
  cleanup while preserving diagnostics, cache identity and bulk-request
  behavior. [#111](https://github.com/leonardovida/duckdb-ai/pull/111)

### Maintenance

- CI now runs code, test, example, build, documentation and website checks only
  for the paths they cover, while retaining manual and scheduled runs.
  [#105](https://github.com/leonardovida/duckdb-ai/pull/105)

- Patched the documentation dependency versions for vulnerable `colord` and
  `image-size` releases through the existing npm overrides.
  [#107](https://github.com/leonardovida/duckdb-ai/pull/107)

## 0.5.2 - 2026-09-26

### Fixed

- Preserve every Anthropic Messages text block in completion results, including
  responses with interleaved thinking blocks. [#108](https://github.com/leonardovida/duckdb-ai/pull/108)

## 0.5.1 - 2026-09-24

### Fixed

- Accept CR-only line endings in native provider SSE responses, alongside LF
  and CRLF framing. [#102](https://github.com/leonardovida/duckdb-ai/pull/102)

## 0.5.0 - 2026-09-18

### Added

- TypeSafe Jev evaluation provider with native multi-question requests,
  `ai_classify` and `ai_filter` adapters, model pricing, and examples for ticket
  triage, reranking, entity matching, and model routing. [#97](https://github.com/leonardovida/duckdb-ai/pull/97)
- Native JSON provider calls for reasoning and tool-state exchange, buffered SSE,
  embeddings, and reranking through explicit service endpoints. Added guarded
  provider-native completion options and MiMo/Xiaomi credentials and defaults.
  [#94](https://github.com/leonardovida/duckdb-ai/pull/94)
- Resumable local enrichment with durable checkpoints, selective retries, and
  prompt/configuration invalidation. [#95](https://github.com/leonardovida/duckdb-ai/pull/95)

### Fixed

- Escape multiline text and control characters in JSON requests and reject
  malformed Jev decisions and unsupported generation options.
  [#97](https://github.com/leonardovida/duckdb-ai/pull/97)

### Changed

- Share embedding-job preparation without changing SQL behavior.
  [#90](https://github.com/leonardovida/duckdb-ai/pull/90)
- Clarify agent-first setup, document native text API coverage, and use Qwen3.8
  27B in local examples. [#91](https://github.com/leonardovida/duckdb-ai/pull/91)
  [#94](https://github.com/leonardovida/duckdb-ai/pull/94)
- Patch documentation dependencies for SVGO, SWC HTML, YAML merge-budget, and
  Joi prototype-handling advisories. [#92](https://github.com/leonardovida/duckdb-ai/pull/92)
  [#93](https://github.com/leonardovida/duckdb-ai/pull/93)
  [#96](https://github.com/leonardovida/duckdb-ai/pull/96)

No breaking SQL API changes are expected. Jev is a decision model and does not
support generated text or embeddings. Native tool calls are never executed by the
extension. Jev latency and prediction quality have not been measured live.

## 0.4.25 - 2026-09-04

### Fixed

- Updated DeepSeek V4 Flash built-in token estimates to the current peak-hour
  cache-miss rates, while documenting that off-peak billing is 50% lower.
- Replaced NVIDIA NIM's deprecated free-endpoint default with the supported
  `nvidia/nemotron-3-super-120b-a12b` model.

## 0.4.24 - 2026-09-04

### Fixed

- Accepted Databricks reasoning-model responses with typed text content blocks
  and omitted unsupported sampling temperature for Claude Sonnet 5 and Opus 5
  model services, fixing the completion failures reported in #85.
- Updated the documentation lockfile to patched `browserslist`, `fast-uri`, and
  `qs` releases, resolving their memory-growth, crash, URL-confusion, SSRF, and
  query-parser advisories.

## 0.4.23 - 2026-08-28

### Changed

- Updated the xAI / SpaceXAI completion default to `grok-4.6`, while retaining
  explicit `grok-4.5` selection and pricing metadata.

### Fixed

- Kept Claude Sonnet 5 built-in cost estimates at Anthropic's permanent
  $2/M input and $10/M output rates instead of applying the canceled September
  price increase.

## 0.4.22 - 2026-08-28

### Fixed and performance

- Honored embedding response indexes when mapping batched provider results back
  to inputs, preventing out-of-order OpenAI-compatible responses from silently
  assigning vectors to the wrong rows. Malformed indexes now fail explicitly,
  while gateways that omit indexes remain compatible.
- Replaced quadratic JSON Schema `uniqueItems` validation with hash-bucketed
  structural comparison, while preserving exact numeric, array, and object
  equality checks.

## 0.4.21 - 2026-08-26

### Fixed

- Corrected GPT-5.6 Sol built-in token prices and applied the same rates to the
  `gpt-5.6` alias so opt-in usage-cost estimates match current OpenAI billing.

## 0.4.20 - 2026-08-21

### Fixed

- Corrected Anthropic's built-in standard API prices after discounted Batch API
  rates were applied to opt-in usage-cost estimates by mistake.

## 0.4.19 - 2026-08-21

### Changed

- Updated Gemini's completion default to stable `gemini-3.7-flash` and omitted
  sampling parameters that Google no longer accepts for this model.

### Fixed

- Applied Google's introductory Gemini 3.7/3.6 Flash prices through December
  31, 2026, with an automatic rollover to the published standard rate.
- Updated the documentation lockfile to NanoID 3.3.18, resolving its
  zero-length custom-generator denial-of-service advisory.

## 0.4.18 - 2026-08-18

### Fixed

- Corrected the built-in Anthropic prices for Claude Haiku 4.5, Sonnet 4.5,
  and Sonnet 5 so opt-in usage-cost estimates match current Claude API rates.
- Updated built-in GPT-5.6 Terra and Luna token prices after OpenAI reduced
  their API prices.

### Removed

- Removed GitHub Models provider defaults, aliases, credentials, and docs
  because GitHub fully retired the inference API on July 30, 2026.

## 0.4.17 - 2026-08-09

### Fixed

- Replaced Fireworks AI's non-serverless completion default with the supported
  `accounts/fireworks/models/gpt-oss-20b` serverless model.
- Updated the documentation lockfile to patched `fast-uri`, `js-yaml`, `nanoid`,
  and `postcss` releases, resolving all dependency advisories with published
  fixes.

### Changed

- Updated the OpenAI completion default from `gpt-4o-mini` to
  `gpt-5.6-luna` for stronger quality at a cost-efficient GPT-5.6 tier. Explicit
  per-call, secret, environment, and session model overrides remain unchanged.

## 0.4.16 - 2026-07-31

### Fixed

- Replaced Together AI's retired default embedding model with the current
  `intfloat/multilingual-e5-large-instruct` serverless model.
- Rejected structured-output options for Poe Chat Completions instead of
  sending a `response_format` field that Poe ignores.
- Marked stable OpenAI GPT-5.6 system-message prefixes with explicit prompt
  cache breakpoints, preventing changing row prompts from causing unnecessary
  billable cache writes.
- Updated the documentation lockfile to `brace-expansion` 5.0.9 and
  `@types/react` 19.2.18, resolving the remaining dependency audit advisory.

## 0.4.15 - 2026-07-30

### Changed

- Updated the local DuckDB and extension CI tooling to the 1.5.5 bugfix,
  performance, and security patch release.
- Updated Gemini's completion default and built-in pricing to stable
  `gemini-3.6-flash`, omitting sampling parameters that the model deprecates.
- Updated Kimi's default completion model to `kimi-k3`.
- Stopped injecting a generic sampling temperature when callers omit it, so
  model-specific provider defaults remain valid across Kimi, Fireworks, and
  other OpenAI-compatible catalogs.

### Fixed

- Sent JSON Schema completion requests to Anthropic through the current
  `output_config.format` structured-output shape instead of rejecting them.
- Corrected the Amazon Bedrock Mantle default model ID for OpenAI-compatible
  Chat Completions requests.
- Restored StepFun's direct API default to the documented `step-3.5-flash`
  model and canonical `https://api.stepfun.com/v1` endpoint.
- Refreshed the documentation lockfile to resolve the `body-parser` size-limit
  advisory without changing direct package ranges.
- Updated the documentation lockfile to React 19.2.8 and patched `fast-uri`
  3.1.4, resolving its URI validation denial-of-service advisory.

## 0.4.14 - 2026-07-21

### Fixed

- Discovered portable system CA bundle paths for HTTPS provider requests and
  honored standard certificate environment overrides, fixing provider access
  from slim Linux containers.

## 0.4.13 - 2026-07-17

### Fixed

- Replaced Gemini's retired `gemini-embedding-001` default with the supported
  `gemini-embedding-2` model and refreshed its built-in text-input pricing.

## 0.4.12 - 2026-07-17

### Fixed

- Applied schema include/exclude filters before collecting table metadata and
  sample rows, avoiding unnecessary scans of tables omitted from AI prompts.

## 0.4.11 - 2026-07-15

### Fixed

- Corrected Amazon Bedrock's GPT OSS 120B default model id and replaced
  DeepInfra's retiring Llama 3.1 8B Instruct default with its Turbo successor.

### Changed

- Added built-in cost metadata for OpenAI GPT-5.6 Sol, Terra, and Luna and
  Anthropic Claude Sonnet 5.

## 0.4.10 - 2026-07-14

### Fixed

- Qualified provider executor queue accesses so MSVC resolves the member
  instead of DuckDB's `queue` template inside the worker lambda.

## 0.4.9 - 2026-07-14

### Fixed

- Used brace initialization for the provider executor's worker lock so MSVC
  does not parse the declaration as a function and fail Windows builds.
- Hardened AI SQL execution with bounded caches and concurrency, encoded
  request-limit enforcement, aggregate convergence checks, accurate recursive
  embedding-split accounting, and stricter model, classification, and result
  validation.
- Replaced Databricks' retired Llama 4 Maverick default with its documented
  OpenAI GPT OSS 120B replacement endpoint.
- Emitted llama.cpp's direct JSON Schema response-format shape instead of the
  nested OpenAI envelope.

## 0.4.8 - 2026-07-14

### Fixed

- Updated Amazon Bedrock, Cohere, and MiniMax defaults to current models from
  their public OpenAI-compatible APIs.
- Sent MiniMax and Moonshot/Kimi completion limits through the preferred
  `max_completion_tokens` field while preserving the SQL `max_tokens` option.
- Emitted Cohere's documented `json_object` plus `schema` request shape for
  structured completion output.

### Changed

- Updated the Docusaurus documentation packages from 3.10.1 to 3.10.2.

## 0.4.7 - 2026-07-10

### Fixed

- Updated Cloudflare Workers AI, Tencent TokenHub / Hunyuan, and Baidu Qianfan
  defaults to current supported endpoints and models while retaining legacy
  Hunyuan environment-variable aliases for existing configurations.
- Sent completion limits through `max_completion_tokens` for OpenAI,
  Cloudflare Workers AI, and Snowflake Cortex requests, matching their current
  public APIs while preserving the SQL `max_tokens` option.
- Removed retired Claude 3.5 Haiku built-in pricing metadata.

## 0.4.6 - 2026-07-09

### Fixed

- Updated the xAI / SpaceXAI provider default to `grok-4.5`, added built-in
  `grok-4.5` pricing metadata, and sent `prompt_cache := true` hints through
  the documented `x-grok-conv-id` chat-completions header.

## 0.4.5 - 2026-07-08

### Added

- Added first-class provider defaults, aliases, and environment-variable
  handling for Amazon Bedrock, Google Vertex AI, Groq, Together AI, Fireworks
  AI, DeepInfra, Cerebras, Cohere, GitHub Models, Hugging Face, NVIDIA NIM,
  Perplexity, xAI, Cloudflare Workers AI, Alibaba Cloud Model Studio /
  DashScope, Nebius Token Factory, SambaNova Cloud, SiliconFlow, Vercel AI
  Gateway, Moonshot AI / Kimi, Baidu Qianfan, Tencent Hunyuan, StepFun,
  MiniMax, Poe, and Volcengine Ark.
- Added provider request-shape coverage and smoke metadata checks for the
  expanded OpenAI-compatible provider catalog.
- Added cookbook docs for production batch enrichment, messy document intake,
  source database enrichment, audited lakehouse outputs, and AI usage-cost
  observability.

### Changed

- Centralized provider defaults in one provider catalog so aliases, base URLs,
  default models, embedding defaults, and required credentials stay aligned
  across SQL helpers, request builders, docs, and tests.

## 0.4.3 - 2026-07-08

### Fixed

- Updated Gemini completion defaults and built-in pricing metadata to use the
  current `gemini-3.5-flash` model from Google's OpenAI-compatible API docs.

## 0.4.2 - 2026-07-07

### Fixed

- Updated provider defaults and built-in pricing metadata for current public
  provider docs: Gemini text embeddings now default to `gemini-embedding-001`,
  DeepSeek completion calls default to `deepseek-v4-flash`, and Z.ai calls use
  `https://api.z.ai/api/paas/v4` with `glm-4.7-flash`.

## 0.4.1 - 2026-07-07

### Fixed

- Rejected non-finite `temperature` and `log_sample_rate` values from per-call
  options, DuckDB settings, and `DUCKDB_AI_LOG_SAMPLE_RATE` instead of emitting
  invalid provider request JSON or silently disabling usage-log sampling.

### Changed

- Refreshed Docusaurus transitive lockfile dependencies within existing package
  ranges.

## 0.4.0 - 2026-07-06

### Added

- Exposed function descriptions and examples through `duckdb_functions()`
  catalog metadata for every `ai_*` function.
- Added a llama.cpp server provider (`llamacpp` / `llama.cpp`) for
  OpenAI-compatible chat and embeddings against `llama-server`.
- Added bind-verified SQL self-correction (`fix_attempts := N`) across the
  SQL assistant functions (`ai_sql`, `ai_query_data`, `ai_fix_sql`), plus
  optional catalog bind checks in `ai_is_read_only_sql` and
  `ai_validate_read_only_sql`.
- Added `scripts/preview_community_docs.sh` to preview the generated
  duckdb.org community extension page locally, with a committed snapshot
  (`test/community_docs_snapshot/`) and `--check`/`--update` modes.
- Added `RELEASING.md` documenting the release and community-extensions
  publication flow.

### Changed

- Tightened the first line of the SQL assistant function descriptions and
  added second usage examples for `ai_complete`, `ai_classify`, `ai_sql`,
  `ai_query_data`, and `ai_fix_sql`.
- Documentation now leads with `INSTALL ai FROM community` now that the
  extension is published as a DuckDB community extension.

## 0.3.2 - 2026-07-03

### Fixed

- Allowed embedding functions to use the documented `cache_ttl_seconds`,
  `cache_max_entries`, and `connect_timeout_seconds` per-call options.

## 0.3.1 - 2026-07-02

### Fixed

- Defined `NOMINMAX` for Windows builds so the `windows_amd64` MSVC build
  compiles: `windows.h` (included via curl) defines `min`/`max` macros that
  broke `std::min`/`std::max` and `std::numeric_limits<T>::max()`.

## 0.3.0 - 2026-07-02

### SQL API changes

- Renamed the extension from `duckdb_ai` to `ai` ahead of the community
  extension submission: use `INSTALL ai FROM community; LOAD ai;`. Function
  names, `TYPE duckdb_ai` secrets, `duckdb_ai_*` settings, and `DUCKDB_AI_*`
  environment variables are unchanged.

## 0.2.0 - 2026-07-02

### SQL API changes

- Renamed `ai_request_json` to `ai_completion_request_json` and `ai_models` to
  `ai_model_prices`.
- Merged `ai_fix_sql_line` into `ai_fix_sql` behind `mode := 'line'`; passing
  `error := ...` also selects line mode.
- Renamed the `duckdb_ai_sql_model` setting to `duckdb_ai_sql_assistant_model`.
- The canonical Anthropic provider name is now `anthropic`; `claude` remains an
  accepted alias. The Anthropic default model is now `claude-haiku-4-5`.
- `response_schema` now raises an explicit error on the Anthropic protocol
  instead of being silently ignored.

### Added

- `ai_extract_record(text, response_schema)` scalar function returning typed
  per-row `STRUCT` values.
- `ai_rerank(query, candidate)` and `ai_classify_labels(text, labels)`
  (multi-label classification returning `VARCHAR[]`); `ai_classify` also
  accepts a `VARCHAR[]` label list.
- `on_error := 'fail' | 'null' | 'capture'` across function families,
  subsuming `fail_on_error` (kept as a compatibility alias).
- Provider-side prompt caching hints behind `prompt_cache := true` /
  `duckdb_ai_prompt_cache`: `prompt_cache_key` for OpenAI and
  `cache_control` breakpoints for Anthropic, with cached token counts parsed
  into usage and cost estimation.
- Batched embedding requests: `ai_embed` sends chunk inputs in batched provider
  requests (up to 512 inputs per request), including when the response cache is
  enabled.
- Response-cache TTL (`cache_ttl_seconds` / `duckdb_ai_cache_ttl_seconds`),
  LRU eviction, and in-flight coalescing of identical requests.
- Failed provider calls are recorded in `ai_usage()` with new `function_name`,
  `query_id`, `cached_prompt_tokens`, `cache_creation_prompt_tokens`,
  `retries`, `cache_hit`, `status`, and `error` columns.
- Task-wrapper, JSON, and SQL-assistant instructions moved into provider
  system prompts to form stable cacheable prefixes.
- Connect timeouts (`DUCKDB_AI_CONNECT_TIMEOUT_SECONDS`), a `User-Agent`
  header, and truncation detection that raises when responses stop at
  `max_tokens`.

### Fixed and performance

- Structural response parsing per provider protocol (single JSON parse per
  response) instead of recursive first-match field scans.
- Shared libcurl connection, DNS, and TLS-session caches across worker threads
  with per-lock-class mutexes.
- Response-cache LRU updates are O(1); entries whose responses fail parsing
  (for example truncated output) are evicted instead of poisoning later hits.
- Coalesced duplicate requests are interruptible and no longer double-count
  tokens and cost in usage events.
- Queued best-effort usage logs are posted from a background worker and dropped
  on shutdown instead of blocking database close.
- Retry backoff no longer holds a concurrency slot while sleeping; secrets and
  environment configuration are resolved once per chunk/bind instead of per
  row; query interrupts are no longer recorded as provider errors.

### Runtime hardening (shipped after the 0.1.0 tag)

- Added per-database runtime state for usage events, response caching, and rate
  limiting.
- Added opt-in response caching through `cache := true`, `duckdb_ai_cache`, and
  `ai_clear_cache()`.
- Added provider/log egress allowlisting through `allowed_hosts := ...` and
  `duckdb_ai_allowed_hosts`.
- Added bounded intra-chunk provider fan-out for row-wise scalar provider
  functions while preserving DuckDB-thread result vector writes.
- Hardened provider HTTP behavior with one-time libcurl initialization,
  per-thread easy-handle reuse, `CURLOPT_NOSIGNAL`, redirect disabling,
  cancellation checks, and `Retry-After` aware exponential backoff with jitter.
- Replaced provider response and JSON Schema parsing paths with DuckDB's
  vendored `yyjson` parser.
- Documented provider-backed scalar and aggregate functions as volatile and
  verified their catalog stability metadata.
- Added security/data-flow documentation and a root security policy.
- Updated CI so pull requests run release build, SQLLogic tests, and the
  deterministic mock-provider smoke test.

## 0.1.0 - 2026-07-01

- Initial release: completion, task, embedding, aggregate, and SQL-assistant
  functions across Ollama, OpenAI, Azure, Anthropic, Gemini, Mistral,
  DeepSeek, OpenRouter, Databricks, Snowflake, Z.ai, Privacy Filter, and
  OpenAI-compatible providers, with DuckDB secrets, request-preview functions,
  usage tracking, and batch rate controls.
