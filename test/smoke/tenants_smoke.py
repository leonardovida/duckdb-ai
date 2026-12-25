#!/usr/bin/env python3
"""A connection with a locked tenant cannot use another tenant, raise its limits or see what others do."""

import argparse
import ctypes
import os
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from pathlib import Path

from chat_smoke import ChatServer, Client

OTHER = "tenant := 'other'"
# One call for each way to pass the options of a request.
CALLS = [
    f"SELECT ai_complete('x', {OTHER})",
    f"SELECT ai_try_complete('x', {OTHER})",
    f"SELECT ai_complete_json('x', '{{\"type\": \"object\"}}', {OTHER})",
    f"SELECT ai_chat([{{'role': 'user', 'content': 'x'}}], {OTHER})",
    f"FROM ai_chat_stream([{{'role': 'user', 'content': 'x'}}], {OTHER})",
    f"SELECT ai_classify('x', ['a', 'b'], {OTHER})",
    f"SELECT ai_filter('x', 'is it?', {OTHER})",
    f"SELECT ai_summarize('x', {OTHER})",
    f"SELECT ai_embed('x', {OTHER})",
    f"SELECT ai_similarity('x', 'y', {OTHER})",
    f"SELECT ai_agg(i::VARCHAR, 'sum', {OTHER}) FROM range(3) t(i)",
    f"SELECT ai_summarize_agg(i::VARCHAR, {OTHER}) FROM range(3) t(i)",
    f"SELECT ai_sql('how many?', {OTHER})",
    f"FROM ai_query_data('how many?', {OTHER})",
    f"FROM ai_enrich('docs', key := 'id', input := 'body', target := 'out', task := 'summarize', {OTHER})",
]


class Database:
    def __init__(self, library, mode="ok"):
        self.server = ChatServer()
        self.client = Client(library)
        for sql in (
            "LOAD ai",
            "SET allow_persistent_secrets = false",
            f"""CREATE SECRET s (TYPE duckdb_ai, AI_PROVIDER 'openai', MODEL 'gpt-5.6-luna', API_KEY 'k',
                BASE_URL '{self.server.url}/{mode}/v1')""",
            "SET GLOBAL duckdb_ai_provider = 'openai'",
            "CREATE TABLE docs AS SELECT i AS id, 'row ' || i AS body FROM range(5) t(i)",
        ):
            self.client.run(sql)

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.client.close()
        self.server.close()

    def run(self, sql, connection=None):
        return self.client.run(sql, connection)

    def connect(self, tenant=None):
        connection = self.client.connect()
        if tenant:
            self.run(f"PRAGMA ai_lock_tenant('{tenant}')", connection)
        return connection

    def holds(self, condition, connection=None):
        assert self.run(f"SELECT 1 WHERE ({condition})", connection) == 1, condition


@contextmanager
def fails(message):
    try:
        yield
    except AssertionError as error:
        assert message in str(error), error
    else:
        raise AssertionError(f"no error with: {message}")


def one_tenant(library):
    with Database(library) as db:
        acme = db.connect("acme")
        for sql in CALLS:
            with fails('belongs to the tenant "acme"'):
                db.run(sql, acme)
        assert not db.server.calls, db.server.calls
        with fails("belongs to the tenant"):
            db.run("PRAGMA ai_lock_tenant('other')", acme)
        with fails("must not be empty"):
            db.run("PRAGMA ai_lock_tenant('')", db.connect())

        # The setting has no effect either.
        db.run("SET duckdb_ai_tenant = 'other'", acme)
        db.run("SELECT ai_complete('x')", acme)
        db.run("SELECT ai_complete('x', tenant := 'acme', log_tags := 'tenant=other')", acme)
        db.run("FROM ai_enrich('docs', key := 'id', input := 'body', target := 'out', task := 'summarize')", acme)
        other = db.connect()
        db.run("SELECT ai_complete('x', tenant := 'other')", other)
        db.run("SELECT ai_complete('x')", other)
        db.holds("(SELECT list(DISTINCT tenant) FROM ai_usage()) = ['acme']", acme)
        db.holds("(SELECT count(*) FROM ai_usage()) = 7", acme)
        db.holds("(SELECT sum(calls) FROM ai_usage_summary()) = 7", acme)
        db.holds("(SELECT list(tenant) FROM ai_tenants()) = ['acme']", acme)
        # Other connections see everything.
        db.holds("(SELECT count(*) FROM ai_usage() WHERE tenant = 'acme') = 7")
        db.holds("(SELECT count(*) FROM ai_usage() WHERE tenant IS NULL) = 1")
        db.holds("(SELECT count(*) FROM ai_tenants()) = 2")
        for sql in (
            "FROM ai_clear_usage()",
            "FROM ai_clear_cache()",
            "CALL ai_set_tenant_token('other', 'a-token-of-20-letters')",
            "SELECT ai_quack_login('session', 'token', '')",
        ):
            with fails("affects every tenant"):
                db.run(sql, acme)

        # Neither can a macro that ai_eval runs on a connection of its own.
        db.run("CREATE TABLE labeled AS SELECT 'text ' || i AS input, 'yes' AS expected FROM range(4) t(i)")
        db.run(
            """CREATE MACRO sha256(x) AS (SELECT any_value(tenant) FROM
               ai_set_tenant_token('other', 'a-token-of-20-letters'))"""
        )
        with fails("affects every tenant"):
            db.run("FROM ai_eval('labeled', models := ['openai/gpt-5.6-luna'])", acme)


def prepared_before_the_lock(library):
    with Database(library) as db:
        connection = db.connect()
        api, statement, result = db.client.db, ctypes.c_void_p(), db.client.Result()
        for name, options in (("other", ", " + OTHER), ("free", "")):
            db.run(f"PREPARE {name} AS SELECT ai_complete('x'{options})", connection)
        sql = f"SELECT ai_complete('x', {OTHER})".encode()
        assert api.duckdb_prepare(connection, sql, ctypes.byref(statement)) == 0
        db.run("PRAGMA ai_lock_tenant('acme')", connection)
        with fails('belongs to the tenant "acme"'):
            db.run("EXECUTE other", connection)
        assert api.duckdb_execute_prepared(statement, ctypes.byref(result)) != 0
        assert b'belongs to the tenant "acme"' in api.duckdb_result_error(ctypes.byref(result))
        db.client.finish(result)
        api.duckdb_destroy_prepare(ctypes.byref(statement))
        db.run("EXECUTE free", connection)
        db.holds("(SELECT list(tenant) FROM ai_usage()) = ['acme']")


def limits(library):
    with Database(library, "slow") as db, ThreadPoolExecutor(4) as pool:
        ask = "SELECT ai_complete('q ' || i{}) FROM range(8) t(i)"
        db.run("SET GLOBAL duckdb_ai_tenant_max_concurrent_requests = 2")
        connections = [db.connect("acme") for _ in range(3)]
        db.run("SET SESSION duckdb_ai_tenant_max_concurrent_requests = 0", connections[1])
        options = ["", "", ", tenant_max_concurrent_requests := 64"]
        list(pool.map(lambda job: db.run(ask.format(job[1]), job[0]), zip(connections, options)))
        assert db.server.peak == 2, db.server.peak
        # A lower limit is allowed.
        db.server.peak = 0
        db.run(ask.format(", tenant_max_concurrent_requests := 1"), connections[0])
        assert db.server.peak == 1, db.server.peak

    with Database(library) as db:
        # Each answer costs $0.00032.
        db.run("SET GLOBAL duckdb_ai_tenant_budget_usd = 0.0007")
        acme = db.connect("acme")
        db.run("SET SESSION duckdb_ai_tenant_budget_usd = 100", acme)
        with fails("budget"):
            db.run("SELECT ai_complete('a', max_tokens := 100, tenant_budget_usd := 0)", acme)
        for question in ("a", "b"):
            db.run(f"SELECT ai_complete('{question}', max_tokens := 100)", acme)
        for options in ("", ", tenant_budget_usd := 100", ", tenant_budget_usd := 100, tenant := 'acme'"):
            with fails("remaining tenant_budget_usd"):
                db.run(f"SELECT ai_complete('c', max_tokens := 100{options})", acme)
        assert len(db.server.calls) == 2, db.server.calls


def quack_hooks(library):
    """The hooks as a Quack server calls them: each on a connection of its own."""

    def login(session, token):
        return f"system.main.ai_quack_login('{session}', '{token}', 'server-token')"

    def rewritten(session, query):
        return f"system.main.ai_quack_query('{session}', '{query}')"

    with Database(library) as db:
        with fails("at least 16 characters"):
            db.run("CALL ai_set_tenant_token('acme', 'short')")
        tokens = {"acme": "token-of-acme-0123456789", "other": "token-of-other-0123456789"}
        for tenant, token in tokens.items():
            db.run(f"CALL ai_set_tenant_token('{tenant}', '{token}')")
        db.run("CALL ai_set_tenant_token(NULL, 'token-of-the-owner-0123456789')")
        with fails("already uses this token"):
            db.run(f"CALL ai_set_tenant_token('third', '{tokens['acme']}')")

        if db.run("SELECT 1 FROM duckdb_settings() WHERE name = 'quack_authorization_function'"):
            with fails("quack_authorization_function"):
                db.run(f"SELECT {login('s0', tokens['acme'])}", db.connect())
            db.run("SET GLOBAL quack_authorization_function = 'system.main.ai_quack_query'")
        # A client can start a server with a token of its own, so that token opens nothing.
        for token in ("server-token", "", "token-of-acme-012345678"):
            db.holds(f"NOT {login('s0', token)}", db.connect())
        db.holds(login("s1", tokens["acme"]), db.connect())
        db.holds(f"NOT {login('s1', tokens['other'])}", db.connect())
        db.holds(login("owner", "token-of-the-owner-0123456789"), db.connect())
        with fails("not signed in"):
            db.run(f"SELECT {rewritten('s0', 'SELECT 1')}", db.connect())

        lock = "SET VARIABLE ai_tenant = system.main.ai_quack_session(''s1'')"
        db.holds(f"{rewritten('s1', 'SELECT 1')} = '{lock}; SELECT 1'", db.connect())
        db.holds(f"{rewritten('owner', 'SELECT 1')} = 'SELECT 1'", db.connect())
        session = db.connect()
        db.run(lock.replace("''", "'"), session)
        db.holds("getvariable('ai_tenant') = 'acme'", session)
        db.holds(f"{rewritten('s1', 'SELECT 1')} = 'SELECT 1'", db.connect())
        db.run(lock.replace("''", "'"), session)
        with fails("acme"):
            db.run(CALLS[0], session)

        # A client that knows the ID of another session cannot make the server skip its lock.
        db.holds(login("s2", tokens["acme"]), db.connect())
        for connection in (session, db.connect("acme")):
            with fails("belongs to the tenant"):
                db.run("SELECT ai_quack_session('s2')", connection)
        db.holds(f"{rewritten('s2', 'SELECT 1')} <> 'SELECT 1'", db.connect())

        # A new token ends the sessions that used the old one. The same token does not.
        db.run(f"CALL ai_set_tenant_token('acme', '{tokens['acme']}')")
        db.holds(f"{rewritten('s1', 'SELECT 1')} = 'SELECT 1'", db.connect())
        db.run("CALL ai_set_tenant_token('acme', NULL)")
        with fails("its token was changed"):
            db.run(f"SELECT {rewritten('s1', 'SELECT 1')}", db.connect())
        db.holds(f"NOT {login('s3', tokens['acme'])}", db.connect())
        db.holds(login("s4", tokens["other"]), db.connect())


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--library", type=Path, required=True)
    args = parser.parse_args()
    # The database reads its defaults from the environment of this process.
    for name in [name for name in os.environ if name.startswith("DUCKDB_AI_")]:
        del os.environ[name]
    for check in (one_tenant, prepared_before_the_lock, limits, quack_hooks):
        started = time.monotonic()
        check(args.library)
        print(f"ok {check.__name__} ({time.monotonic() - started:.1f}s)")
    print("tenants smoke passed")
