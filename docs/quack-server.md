---
sidebar_position: 7
title: "Run on a Quack server"
sidebar_label: "Run on a Quack server"
description: "Serve DuckDB AI functions to remote DuckDB clients over Quack: load the extension on the server, keep provider credentials there, and lock down what clients can reach."
keywords: ["DuckDB Quack", "DuckDB remote server", "DuckDB AI server", "DuckDB 2.0", "CONNECT", "LLM credentials"]
---

# Run on a Quack server

DuckDB 2.0 ships [Quack](https://duckdb.org/docs/current/quack/overview), a
client-server protocol that lets one DuckDB instance serve others over HTTP. When a
client routes its session to the server with `CONNECT`, every query runs on the
server. The `ai` extension, its provider credentials and its outbound requests then
all live on the server, and clients need neither the extension nor any API key.

## Start the server

Community extensions are not autoloaded, so the server has to load `ai` itself.
Put the setup in an init file:

```sql
-- ai-server.sql
INSTALL ai FROM community;
LOAD ai;
SET GLOBAL duckdb_ai_provider = 'openai';
```

Then start the server with the provider key in its environment:

```sh
OPENAI_API_KEY=... duckdb analytics.duckdb -init ai-server.sql -serve
```

`-serve` starts Quack on `localhost:9494` and stores its token in a persistent
`quack` secret, so `duckdb -connect` on the same machine works without further
setup. To serve other machines, call `quack_serve` with `allow_other_hostname`
and put a TLS-terminating reverse proxy in front, as described in the
[Quack security guide](https://duckdb.org/docs/current/quack/security).

Instead of an environment variable, the key can live in a persistent secret on the
server, which survives restarts:

```sql
CREATE PERSISTENT SECRET openai_server (
    TYPE duckdb_ai, AI_PROVIDER 'openai', API_KEY '...'
);
```

## Call AI functions from a client

Attach the server and route the session to it:

```sql
CREATE SECRET (TYPE quack, TOKEN '⟨server token⟩', SCOPE 'quack:ai-server.example:443');
ATTACH 'quack:ai-server.example:443' AS srv;
CONNECT srv;

SELECT ticket_id, ai_classify(body, ['billing', 'outage', 'other']) AS category
FROM support_tickets;

DISCONNECT;
```

While connected, every statement runs on the server, including `SET duckdb_ai_*`
and `CREATE SECRET`. A client can therefore pick models for its session. A secret
belongs to the whole server: calls of other clients can use it too, so do not let
clients bring their own keys.

Where the call runs depends on how the client reaches the server:

| Client SQL | Where `ai_*` runs | Who needs the extension and a key |
| --- | --- | --- |
| `CONNECT srv; SELECT ai_classify(body, ...) FROM t` | Server | Server |
| `FROM srv.query('SELECT ai_classify(body, ...) FROM t')` | Server | Server |
| `SELECT ai_classify(body, ...) FROM srv.t` without `CONNECT` | Server | Server |
| The same query, joined with a table of the client | Client | Client |
| `FROM ai_enrich('srv.t', ...)` without `CONNECT` | Client | Client |

The third row is DuckDB sending the whole query to the server. The settings of the
client, such as `SET duckdb_ai_model`, then have no effect. To keep such calls on
the client, run `SET disabled_optimizers = 'remote_pushdown'` there.

Without `CONNECT`, `EXPLAIN` or `CREATE VIEW` over `srv.query('...')` already runs
the query, and with it the calls to the model.

**A client that disconnects or presses Ctrl+C does not stop its query.** The server
finishes it and pays for the calls. A client can stop it with `quack_cancel`. On the
server, limit each query with `SET GLOBAL max_execution_time`, in milliseconds.

## Run long jobs in the background

A client does not have to stay connected while the server labels a large table. With
`background := true`, `ai_enrich` returns a job at once and the server sends the
calls. Available in the release after 0.13.1.

```sql
CONNECT srv;
FROM ai_enrich('tickets', key := 'id', input := 'message',
               task := 'classify', labels := ['billing', 'support'],
               target := 'ticket_labels', background := true);
```

Any client can look at the progress later, and stop the job:

```sql
SELECT job_id, status, finished_calls, calls, error FROM ai_enrich_jobs();
CALL ai_enrich_cancel('⟨job_id⟩');
```

The job saves its answers every few seconds, so clients can already use the first
labels. `max_execution_time` does not stop a job. Before you stop the server, cancel
the jobs that still run. Otherwise the answers of the last seconds are lost. After a
restart, run the same `ai_enrich` statement to continue. See
[`ai_enrich_jobs()`](functions.md#ai_enrich_jobs).

## Show an answer while it is written

Quack sends the rows of `ai_chat_stream` together at the end. Start the answer with
`ai_chat_start` instead, and read it with one statement after the other. Available in
the release after 0.13.1.

```sql
FROM srv.query($$ FROM ai_chat_start([{role: 'user', content: 'Where is my order?'}]) $$);
FROM srv.query($$ FROM ai_chat_read('⟨chat_id⟩', position := 0) $$);
```

Each read waits for new text, so the client needs no pause between two reads. In
Python:

```python
import json
import duckdb

db = duckdb.connect()
db.execute("ATTACH 'quack:ai-server.example:443' AS srv")

def on_server(sql):
    return db.execute("FROM srv.query($sql)", {"sql": sql}).fetchone()

messages = json.dumps([{"role": "user", "content": "Where's my order?"}])
quoted = messages.replace("'", "''")
chat_id = on_server(f"FROM ai_chat_start('{quoted}')")[0]
position, finished = 0, False
while not finished:
    text, position, finished = on_server(
        f"SELECT text, position, finished FROM ai_chat_read('{chat_id}', position := {position})"
    )
    print(text, end="", flush=True)
```

The messages are JSON text inside the SQL, with every `'` doubled. Quack does not pass
query parameters such as `$messages` on to the server (tested with DuckDB 2.0.1).

When the client goes away, the server stops the answer after 60 seconds without a
read. A stop button can call [`ai_chat_cancel`](functions.md#ai_chat_cancelchat_id).

## What clients share

Each `CONNECT`ed client gets its own server session, but the extension's state is
per database instance:

- `ai_usage()` lists the usage events of every client, and `ai_clear_usage()` or
  `ai_clear_cache()` from one client clears them for all. With a [token for each
  team](#give-each-team-its-own-token), a team sees only its own events.
- The response cache, rate limits and token budgets are shared. All clients
  spend from the same provider account when they use the server's key.
- Queries of different clients take turns at the provider, so a bulk job does not
  hold up a short question. Without a limit, each query sends up to 8 requests at
  the same time. Set `SET GLOBAL duckdb_ai_max_concurrent_requests` to cap the
  total. See [queries that run at the same time](runtime-behavior.md#queries-that-run-at-the-same-time).
- `duckdb_ai_tenant` gives each customer their own limits and cached answers. A
  client that can run any SQL can change it, unless the server sets it from the
  token of the client.
- Every request that is open uses up to 3 open files, and up to 256 chats can be
  open at once. For many users, raise the limit of the server process before you
  start it, for example with `ulimit -n 4096`.
- `ai_chat_stream` returns its pieces together at the end. [Read the answer in
  parts](#show-an-answer-while-it-is-written) instead.

## Give each team its own token

By default every client has the same token, so the server cannot tell who made a
call. The two hooks below give each team a token of its own. The server then knows
the tenant of every connection, and SQL cannot change it. Available in the release
after 0.13.1.

```sql
-- ai-server-teams.sql
INSTALL ai FROM community;
LOAD ai;
INSTALL quack;
LOAD quack;
SET GLOBAL duckdb_ai_provider = 'openai';

-- One token for each team, and one for you.
CALL ai_set_tenant_token('team-a', getenv('TEAM_A_TOKEN'));
CALL ai_set_tenant_token('team-b', getenv('TEAM_B_TOKEN'));
CALL ai_set_tenant_token(NULL, getenv('OWNER_TOKEN'));

-- Limits for each team.
SET GLOBAL duckdb_ai_tenant_budget_usd = 20;
SET GLOBAL duckdb_ai_tenant_max_concurrent_requests = 8;

SET GLOBAL quack_authentication_function = 'system.main.ai_quack_login';
SET GLOBAL quack_authorization_function = 'system.main.ai_quack_query';
CALL quack_serve();
SET GLOBAL lock_configuration = true;
```

Keep these points in mind:

- **`lock_configuration` is required.** Without it, a client can switch off the hooks
  or raise the limits. With it, clients cannot use `SET` at all, so pass options such
  as `model := ...` with each call.
- **The token that `quack_serve` prints no longer opens the server.** Use the token of
  the `NULL` tenant, whose connections have no locked tenant and can call
  `ai_set_tenant_token()`.
- **Write `system.main.` in both settings.** A client could otherwise create a macro
  with the same name.

`ai_usage()` and `ai_tenants()` show each team its own calls, and show you all of
them:

```sql
SELECT tenant, count(*) AS calls, sum(estimated_cost_usd) AS estimated_usd
FROM ai_usage() GROUP BY tenant ORDER BY estimated_usd DESC NULLS LAST;
```

To move a team to a new token, call `ai_set_tenant_token()` again. Its open sessions
fail with their next query and have to connect again. `NULL` as the token ends the
access of a team. See [locked tenants](functions.md#pragma-ai_lock_tenant) for what a
team can and cannot do.

**This separates the budgets and reports of teams that trust each other. It does not
separate their data.** Clients of one server share its tables and secrets, and
`quack_active_connections()` shows them the queries and connection IDs of all others.
Run one server per customer when they must not see each other. To decide which
statements a client may run, write a [hook of your
own](https://duckdb.org/docs/current/quack/security) that ends with a call of
`system.main.ai_quack_query(session_id, query)`.

## Keep credentials and egress on the server

Remote clients can run any SQL the server allows, so the extension does not let a
session decide where the server's keys or requests go:

- **Keys stay with their origin.** An API key from a `TYPE duckdb_ai` secret is
  only sent to the scheme, host and port of the `BASE_URL` stored in that
  secret. Without one, the key, like a key from an environment variable, is only
  sent to the provider's endpoint: its built-in URL or the base URL environment
  variable (for example `OPENAI_BASE_URL`). A client that passes `base_url := ...`, sets
  `duckdb_ai_base_url`, or creates an external model whose `location` points
  elsewhere gets an error, and no request is sent.
- **The environment allowlist is a ceiling.** When the server process has
  `DUCKDB_AI_ALLOWED_HOSTS` set, every provider and usage-log request must match
  it. A session can narrow it with `duckdb_ai_allowed_hosts` but not widen it.
  Hosts in this variable may also receive the server's keys.
- **`enable_external_access = false` applies.** With external access disabled, the
  extension only sends requests to endpoints listed in `allowed_directories` or
  `allowed_paths`.

A locked-down server starts Quack in its init file before it disables external
access, because Quack and persistent secrets are read from the home directory:

```sql
-- ai-server-locked.sql
INSTALL ai FROM community;
LOAD ai;
SET GLOBAL duckdb_ai_provider = 'openai';
CALL quack_serve();
SET allowed_directories = ['https://api.openai.com/'];
SET enable_external_access = false;
```

```sh
DUCKDB_AI_ALLOWED_HOSTS=api.openai.com OPENAI_API_KEY=... duckdb analytics.duckdb -init ai-server-locked.sql
```

`enable_external_access` cannot be turned back on for the running instance.

To send a key through a gateway, store the gateway URL in the secret, set the
provider's base URL environment variable, or list the gateway host in
`DUCKDB_AI_ALLOWED_HOSTS`:

```sql
CREATE PERSISTENT SECRET gateway (
    TYPE duckdb_ai, AI_PROVIDER 'openai', API_KEY '...', BASE_URL 'https://ai-gateway.internal/v1'
);
```

See [security and data flow](security-data-flow.md) for the full list of egress
controls.
