---
title: "Troubleshoot DuckDB AI"
sidebar_label: "Troubleshooting"
description: "Check the active provider, model and key source in SQL, then fix common connection, credential, model, option and output errors."
---

# Troubleshoot DuckDB AI

## Start with `ai_config()`

This query shows what each kind of call would use. It makes no provider
request and never prints a key. It needs 0.12.0 or later. On an
older version, start with [the error message](#find-the-error-message).

```sql
SELECT family, ready, provider, model, base_url, api_key, problem
FROM ai_config();
```

| What you see | What it means |
| --- | --- |
| `ready = false` | Something is missing. `problem` says what to set. |
| An unexpected `provider` | With no configuration, calls go to a local Ollama server. Pass `provider := ...` or `SET duckdb_ai_provider`. |
| An unexpected `model` | A session setting can override a secret. See [how settings combine](functions.md#how-provider-and-model-settings-combine). |
| `api_key = 'missing'` | The provider needs a key and none was found. |
| `ready = true` and the call still fails | The server, the key or the model name is the likely cause. Find the message below. |

To check one call, pass the same options to `ai_config`:

```sql
SELECT ready, problem
FROM ai_config(provider := 'openai', model := 'gpt-5.6-luna')
WHERE family = 'completion';
```

## Find the error message

| Message contains | Cause | Fix |
| --- | --- | --- |
| `requires an API key` | No key in the environment or a secret | Set the variable named in the message **before starting DuckDB**, or [create a secret](functions.md#named-secrets). |
| `requires a base URL` | The provider has no fixed address | Pass `base_url := 'http://localhost:8000/v1'` or set the variable in the message. |
| `Could not connect to server` or `Couldn't connect to server` | Nothing answers at the URL in the message | For Ollama, start it and run `ollama pull llama3.2`. Otherwise check `base_url`. |
| `too many open files` | The process reached its limit of open files. On macOS this is often 256, and each request uses up to 3. | Raise the limit before you start DuckDB, for example with `ulimit -n 4096`, or lower `max_concurrent_requests`. |
| `cannot use a connection while the process has 1024 open files` | libcurl before version 8.11 has this limit on macOS, whatever `ulimit -n` says. A build from source uses Apple's libcurl, which can be older. | Use the published extension, or run fewer requests at the same time. |
| `the proxy returned HTTP` | The proxy of your network refused the connection | Ask whoever manages it to allow the host. See [proxy and TLS](best-practices.md#corporate-proxy-and-tls). |
| `certificate` | This machine does not trust the server's certificate, often because a proxy inspects traffic | Set `SSL_CERT_FILE` to a PEM file with the certificate authority. See [proxy and TLS](best-practices.md#corporate-proxy-and-tls). |
| `did not return JSON`, `returned an empty reply` or `It redirects to` | The URL leads to a web page or another address, not to the API | Check `base_url`: the scheme (`https`), the host and the path (often `/v1`). |
| `HTTP 401` or `HTTP 403` | The provider rejected the key | Check that the key belongs to this provider and account. |
| `HTTP 404` | The model name or the URL path is wrong | Look up the model in the provider's console. For Ollama, run `ollama pull` with that model. |
| `does not support embeddings` | `ai_embed` got a chat model | Use an embedding model. For Ollama, run `ollama pull nomic-embed-text`. |
| `HTTP 429` | Rate limit or exhausted credit | After a brief rate limit the call was already retried twice: lower `max_concurrent_requests`, or raise `retry_count`. For credit or the limit of a day, check your account at the provider. See [retries](runtime-behavior.md#cancellation-and-retries). |
| `Timeout was reached` | The model took longer than 120 seconds | Raise `timeout_seconds`, or send shorter input. |
| `reached deadline_ms` | Waiting, retries and fallback models took longer than `deadline_ms` | Raise `deadline_ms`, lower `max_tokens`, or use a faster model. |
| `Query interrupted`, long after Ctrl+C | Python notices Ctrl+C only when a piece of the query is done, often all of it | [Run the query in a thread](runtime-behavior.md#stop-a-query-in-python-or-a-notebook). |
| `No model answered` | The model and every `fallback` failed | Each line of the message names one model and its error. Fix the first one. |
| `Unsupported AI provider` or `Unsupported AI option` | A misspelled or unsupported name | Use the suggestion or the list in the message. |
| `does not have a configured embedding endpoint` | The provider has no embedding API here | Set another provider for `ai_embed`, for example `openai` or `ollama`. |
| `is not allowed by duckdb_ai_allowed_hosts` | An egress allowlist blocks the host | Ask whoever manages the allowlist. See [provider egress](best-practices.md#restrict-provider-egress). |
| `Function with name ai_... does not exist` | The extension is not loaded or is too old | Run `LOAD ai;`, then [check the version](installation.md#check-the-installed-api). |

## A batch stops at the first bad row

By default, one failed call fails the query. To keep the good rows, return the
error next to the value and save the result, so nothing is paid for twice:

```sql
CREATE TABLE results AS
SELECT id, ai_classify(message, ['billing', 'support'], return_result := true) AS r
FROM tickets;

SELECT id, r.error FROM results WHERE r.error IS NOT NULL;
```

Then [retry only the failed rows](cookbooks/resumable-enrichment.md).

## The answer is empty or cut off

Reasoning models can spend the whole `max_tokens` budget before they write any
text. Raise the limit or lower the reasoning effort in the
[provider guide](provider-guides.md). A NULL input returns NULL without a call.

## A query makes more calls than expected

Model functions run once per input row, and once for each place they appear in
the query. Put `LIMIT`, joins and groups in a subquery below the model call, and
save results in a table before reading several fields. See
[which rows cost a call](runtime-behavior.md#rows-that-cost-a-call).
`SELECT * FROM ai_usage_summary();` shows the calls and estimated cost.
[Batch planning](cookbooks/batch-planning.md) estimates them in advance.

## Report a problem

Include the DuckDB and extension versions, the full error message and the
output of `ai_config()`. Remove private host names and prompt text first.
[Open an issue](https://github.com/leonardovida/duckdb-ai/issues).
