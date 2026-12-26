---
title: "Install and upgrade DuckDB AI"
sidebar_label: "Installation and upgrades"
description: "Install the ai extension in the CLI or Python, build a release from source and resolve missing functions or version errors."
---

# Install and upgrade DuckDB AI

The repository is called `duckdb-ai`. The extension name in DuckDB is
**`ai`**. For DuckDB 2.0, use extension releases from 0.9.0 onward.
The 0.8.x releases target DuckDB 1.5.6.

Use the [community package](https://duckdb.org/community_extensions/extensions/ai)
for a signed binary. Use a [source build](#build-a-pinned-release-from-source)
when you need a release that hasn't reached the catalog.

## Install from the community catalog

### DuckDB CLI

Open [DuckDB](https://duckdb.org/install/) and run the following SQL.
Install once per DuckDB version and platform. Load in a new session before
calling any functions.

```sql
INSTALL ai FROM community;
LOAD ai;
```

### Python

Install the [DuckDB Python client](https://duckdb.org/docs/stable/clients/python/overview)
in the environment where your application runs. Execute the same SQL on its connection.

```python
import duckdb

con = duckdb.connect()
con.execute("INSTALL ai FROM community")
con.execute("LOAD ai")
print(con.sql("""
    SELECT version() AS duckdb, extension_version AS ai, loaded
    FROM duckdb_extensions() WHERE extension_name = 'ai'
""").fetchall())
```

In Python and in notebooks, Ctrl+C does not stop a running AI query. See
[how to stop one](runtime-behavior.md#stop-a-query-in-python-or-a-notebook).

## Check the installed API

Run these checks in the client that will execute the query. They make no
model calls. Expect one row with `loaded = true`, followed by the available
function names. Overloads can have multiple signatures.

```sql
SELECT version() AS duckdb, extension_version AS ai, loaded
FROM duckdb_extensions() WHERE extension_name = 'ai';

SELECT DISTINCT function_name, function_type
FROM duckdb_functions()
WHERE starts_with(function_name, 'ai_')
ORDER BY function_name;
```

| Feature | First release |
| --- | --- |
| [Typed pipeline results](functions.md#pipeline-results) and `ai_model_catalog()` | 0.10.0 |
| [Automatic model selection](cookbooks/automatic-evals.md), [trace workflows](cookbooks/trace-evaluations.md) and [decision planning](cookbooks/batch-planning.md) | 0.11.0 |
| [`ai_config()`](functions.md#ai_config) and suggestions in error messages | 0.12.0 |
| [`ai_enrich()`](functions.md#ai_enrichsource-), [`ai_chat()`](functions.md#ai_chatmessages-model-provider), [`fallback`](runtime-behavior.md#fallback-models) and [limits per customer](functions.md#ai_tenants) | 0.13.0 |
| [`ai_chat_start()`](functions.md#ai_chat_startmessages-), [background jobs](functions.md#ai_enrich_jobs) and [a token for each team on a Quack server](quack-server.md#give-each-team-its-own-token) | 0.14.0 |

## Upgrade the community package

Close clients using the old package. In a fresh session, before loading
`ai`, replace the cached package with the latest one available for that
DuckDB version and platform.

```sql
FORCE INSTALL ai FROM community;
LOAD ai;
SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'ai';
```

A new GitHub release does not immediately update the catalog. If the
version stays the same, check [the release notes](https://github.com/leonardovida/duckdb-ai/releases)
and the [community descriptor](https://github.com/duckdb/community-extensions/blob/main/extensions/ai/description.yml).
Reinstalling cannot fetch a release that hasn't been published there.

## Build a pinned release from source

You need Git, a C++ toolchain, Make, CMake, Ninja, Python 3 and libcurl
development headers. This builds a separate DuckDB CLI with `ai` linked in.
It leaves your system CLI and Python package unchanged.

```sh
git clone --branch v0.14.0 --recurse-submodules \
  https://github.com/leonardovida/duckdb-ai.git duckdb-ai-v0.14.0
cd duckdb-ai-v0.14.0
GEN=ninja make release
./build/release/duckdb
```

Use the release shell directly. Skip `INSTALL` in this shell.

```sql
LOAD ai;
SELECT version() AS duckdb, extension_version AS ai
FROM duckdb_extensions() WHERE extension_name = 'ai';
```

The [v0.14.0 source](https://github.com/leonardovida/duckdb-ai/releases/tag/v0.14.0)
pins DuckDB 2.0.1. Expect `v2.0.1` and `0.14.0`. Keep both submodules at
the revisions recorded in the release. For development checks, see
[Contributing](https://github.com/leonardovida/duckdb-ai/blob/main/CONTRIBUTING.md).

### Load a trusted local build from Python

The loadable artifact requires the same DuckDB version and platform as
the Python client. An unsigned build also requires a development connection
that explicitly allows unsigned code. Only do this for a binary you built
and trust. Keep signature checks enabled for community installs.

```python
import duckdb

con = duckdb.connect(config={"allow_unsigned_extensions": "true"})
con.execute("LOAD '/absolute/path/to/build/release/extension/ai/ai.duckdb_extension'")
print(con.sql("SELECT extension_version FROM duckdb_extensions() WHERE extension_name = 'ai'").fetchall())
```

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| DuckDB can't find `ai` | Run `INSTALL ai FROM community` in the same client, then `LOAD ai`. Check network access to the community catalog. |
| A function or named option is missing | [Check the extension version](#check-the-installed-api). If you need a newer API now, [build the matching release](#build-a-pinned-release-from-source). |
| The CLI works but Python fails | Compare `SELECT version()` and `duckdb_extensions()` in both clients. They may use different engine versions, platforms or extension directories. |
| A binary targets another version | Reinstall with the target client or rebuild against its exact DuckDB version. Avoid copying binaries between versions. |
| An unsigned binary is rejected | Prefer the signed community package or use your own statically linked shell. Never disable checks for an unknown binary. |
| The function loads but the model fails | Try a [local preview](index.md#preview-a-request-without-a-model), then run `SELECT * FROM ai_config();` and see [troubleshooting](troubleshooting.md). |
