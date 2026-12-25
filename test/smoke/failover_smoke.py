#!/usr/bin/env python3
"""deadline_ms bounds a whole call, fallback answers from the next model, and tenants have their own limits."""

import argparse
import json
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from chat_smoke import ANSWER, ROOT, ChatServer, Client, shell

ASK = "SELECT ai_complete('Hi'{});"


def model(server, name, mode, extra=""):
    """A profile whose requests go to one behavior of the mock."""
    return f"""CREATE SECRET {name} (TYPE duckdb_ai, AI_PROVIDER 'openai', MODEL '{name}-model', API_KEY 'k-{name}',
        BASE_URL '{server.url}/{mode}/v1'{extra});"""


FIRST = "SET duckdb_ai_provider = 'anthropic'; SET duckdb_ai_model = 'claude-haiku-5-5';"


def modes(server, start=0):
    return [call[0] for call in server.calls[start:]]


def deadline(duckdb):
    server = ChatServer()
    try:
        # Retries, a stalled provider and a slow one all stop at the deadline. timeout_seconds alone allows 6 seconds.
        for mode, options in (
            ("stall", ", timeout_seconds := 2, retry_count := 2"),
            ("503", ", retry_count := 20, retry_backoff_ms := 200"),
        ):
            started = time.monotonic()
            error = shell(duckdb, server, ASK.format(options + ", deadline_ms := 500"), mode=mode, fails=True)
            elapsed = time.monotonic() - started
            assert elapsed < 2 and (mode != "stall" or elapsed > 0.4), (mode, elapsed)
            assert mode != "stall" or "deadline_ms (500)" in error, error
        # on_error applies, unlike to max_execution_time, and the setting covers every function.
        sql = "SET duckdb_ai_deadline_ms = 300; SELECT ai_classify('x', ['a', 'b'], on_error := 'null'); "
        sql += "SELECT status, http_status FROM ai_usage();"
        assert shell(duckdb, server, sql, mode="stall")[0] == [[None]]
        assert shell(duckdb, server, ASK.format(", deadline_ms := 5000")) == [[[ANSWER]]]
        sql = "SELECT ai_embed('x', deadline_ms := 300, on_error := 'null'); SELECT error FROM ai_usage();"
        rows = shell(duckdb, server, sql, mode="stall")
        assert rows[0] == [[None]] and "deadline_ms (300)" in rows[1][0][0], rows
        # The deadline is for one call, not for a query with many rows.
        sql = "SET duckdb_ai_max_concurrent_requests = 1; "
        sql += "SELECT count(ai_complete('q' || i, deadline_ms := 1000)) FROM range(5) t(i);"
        assert shell(duckdb, server, sql, mode="slow") == [[[5]]]
    finally:
        server.close()


def fallback(duckdb):
    server = ChatServer()
    try:
        # The first choice is another provider, set for the session.
        setup = FIRST + model(server, "backup", "ok") + model(server, "broken", "503")
        result = "SELECT r.value, r.model, r.error FROM (SELECT ai_complete('Hi', return_result := true{}) AS r);"
        backup = ", fallback := 'backup'"

        # An outage, a stall, a rejected key and a refusal go to the next model, without retries on the first one.
        for mode, options in (
            ("503", ""),
            ("401", ""),
            ("429", ""),
            ("refuse", ""),
            ("stall", ", deadline_ms := 1000"),
        ):
            count = len(server.calls)
            rows = shell(duckdb, server, setup + result.format(backup + options), mode=mode)
            assert rows[-1] == [[ANSWER, "backup-model", None]], (mode, rows)
            assert modes(server, count) == [mode, "ok"], (mode, modes(server, count))
        assert server.calls[-1][2]["model"] == "backup-model"
        label = ANSWER.rstrip(".")
        sql = f"SELECT r.value, r.metadata FROM (SELECT ai_classify_result('Hi', ['{label}', 'late']{backup}) AS r);"
        value, metadata = shell(duckdb, server, setup + sql, mode="503")[-1][0]
        assert value == [label] and json.loads(metadata)["model"] == "backup-model", (value, metadata)

        # A cut-off answer, a limit and a budget are not outages.
        for sql, mode, expected in (
            (ASK.format(backup), "length", "max_tokens"),
            ("SET duckdb_ai_max_requests_per_query = 0;" + ASK.format(backup), "ok", "max_requests_per_query"),
            ("SET GLOBAL duckdb_ai_budget_usd = 0;" + ASK.format(backup), "ok", "duckdb_ai_budget_usd"),
        ):
            count = len(server.calls)
            assert expected in shell(duckdb, server, setup + sql, mode=mode, fails=True)
            assert "ok" not in modes(server, count), (expected, modes(server, count))

        # A first model without a key is a wrong setup, not an outage.
        count = len(server.calls)
        assert "requires an API key" in shell(
            duckdb, server, setup + ASK.format(backup), fails=True, ANTHROPIC_API_KEY=""
        )
        assert len(server.calls) == count

        # When nothing answers, the error names every model and no key.
        error = shell(duckdb, server, setup + ASK.format(", fallback := ['broken']"), mode="401", fails=True)
        assert "No model answered" in error and "HTTP 401" in error and "broken-model" in error, error
        assert "k-broken" not in error and "mock-key" not in error

        # Three outages in a row move the model to the end, so later calls do not wait for it. Its failures are logged.
        count = len(server.calls)
        ask = "SELECT ai_complete('Hi ' || {0}{1});"
        calls = "".join(ask.format(i, backup) for i in range(6))
        usage = "SELECT model, status, count(*) FROM ai_usage() GROUP BY ALL ORDER BY ALL;"
        rows = shell(duckdb, server, setup + calls + usage, mode="503")[-1]
        assert rows == [["backup-model", "ok", 6], ["claude-haiku-5-5", "error", 3]], rows
        assert modes(server, count) == ["503", "ok"] * 3 + ["ok"] * 3, modes(server, count)

        # Only outages in a row count. An answer that is cut off ends them, because the provider is there again.
        ask = "SELECT ai_complete('Hi ' || {0}, secret := 'first'{1}, on_error := 'null', retry_count := 0);"
        count = len(server.calls)
        models = model(server, "backup", "ok") + model(server, "first", "503,503,length,503,ok")
        shell(duckdb, server, models + "".join(ask.format(i, backup) for i in range(5)))
        assert modes(server, count) == ["503", "ok", "503", "ok", "length", "503", "ok", "ok"], modes(server, count)
        assert server.calls[-1][2]["model"] == "first-model"
        # A cached answer does not end them, because the provider can still be down.
        count = len(server.calls)
        models = model(server, "backup", "ok") + model(server, "first", "ok,503")
        calls = "".join(ask.format(i, backup + ", cache := true") for i in (0, 1, 0, 2, 0, 3, 4, 5))
        shell(duckdb, server, models + calls)
        assert modes(server, count) == ["ok"] + ["503", "ok"] * 3 + ["ok"] * 2, modes(server, count)

        # The setting covers task functions and conversations, and a session can turn it off.
        sql = "SET duckdb_ai_fallback = 'broken, backup'; SELECT ai_summarize('Long text'); "
        sql += "SELECT ai_chat([{role: 'user', content: 'Hi'}]); SET duckdb_ai_fallback = '';" + ASK.format(
            ", on_error := 'null', retry_count := 0"
        )
        assert shell(duckdb, server, setup + sql, mode="503")[2:] == [[[ANSWER]], [[ANSWER]], [[None]]]
        # A stream changes the model only before its first piece.
        sql = "SELECT string_agg(delta, ''), min(model), max(error) FROM ai_chat_stream("
        sql += "[{role: 'user', content: 'Hi'}], fallback := 'backup', on_error := 'capture');"
        assert shell(duckdb, server, setup + sql, mode="503")[-1] == [[ANSWER, "backup-model", None]]
        count = len(server.calls)
        rows = shell(duckdb, server, setup + sql, mode="cut")[-1]
        assert rows[0][0] == "Your " and rows[0][2] and modes(server, count) == ["cut"], rows

        assert "missing" in shell(duckdb, server, ASK.format(", fallback := 'missing'"), fails=True)
    finally:
        server.close()


def tenants(duckdb):
    server = ChatServer()
    try:
        # The mock reports 1,000 input and 100 output tokens, 0.00032 dollars at the built-in price of the model.
        sql = f"""CREATE TABLE answers (customer VARCHAR, r STRUCT("value" VARCHAR, error VARCHAR));"""
        for customer in ("acme", "acme", "acme", "globex"):
            sql += f"""INSERT INTO answers SELECT '{customer}', {{'value': r.value, 'error': r.error}} FROM (SELECT
                ai_complete('Hi {customer}', tenant := '{customer}', tenant_budget_usd := 0.0007,
                    max_tokens := 100, return_result := true) AS r);"""
        sql += "SELECT customer, count(r.value), max(r.error) FROM answers GROUP BY ALL ORDER BY ALL;"
        sql += """SELECT tenant, requests, in_flight, round(spent_usd, 5), reserved_usd, rejected FROM ai_tenants();
            SELECT DISTINCT tags FROM ai_usage() ORDER BY ALL;"""
        rows, stats, tags = shell(duckdb, server, sql)
        assert rows[0][1] == 2 and "tenant_budget_usd of tenant" in rows[0][2] and "acme" in rows[0][2], rows
        assert rows[1] == ["globex", 1, None], rows
        assert stats[0] == ["acme", "2", "0", 0.00064, 0.0, "1"], stats
        assert stats[1] == ["globex", "1", "0", 0.00032, 0.0, "0"], stats
        assert {json.dumps(tag) for tag in tags} == {'["tenant=acme"]', '["tenant=globex"]'}, tags

        # One tenant never receives an answer that was cached for another.
        count = len(server.calls)
        sql = "".join(ASK.format(f", cache := true, tenant := '{name}'") for name in ("a", "a", "b"))
        assert shell(duckdb, server, sql) == [[[ANSWER]]] * 3 and len(server.calls) == count + 2
    finally:
        server.close()


def busy_tenant(library):
    """A tenant with a long job uses its own slots, and another tenant does not wait."""
    server = ChatServer()
    client = Client(library)
    try:
        client.run("LOAD ai;")
        client.run("SET allow_persistent_secrets = false;")
        client.run("SET GLOBAL duckdb_ai_provider = 'openai';")
        client.run("SET GLOBAL duckdb_ai_tenant_max_concurrent_requests = 2;")
        client.run(model(server, "s", "slow"))
        busy, quiet = client.connect(), client.connect()
        client.run("SET duckdb_ai_tenant = 'busy';", busy)
        client.run("SET duckdb_ai_tenant = 'quiet';", quiet)
        with ThreadPoolExecutor(1) as pool:
            job = pool.submit(client.run, "SELECT ai_complete('job ' || i) FROM range(16) t(i);", busy)
            time.sleep(0.4)
            started = time.monotonic()
            client.run("SELECT ai_complete('question');", quiet)
            elapsed = time.monotonic() - started
            assert not job.done(), "the job ended before the other tenant asked"
            assert job.result(timeout=30) == 16
            # A batch that waits for the same texts of another connection keeps its own deadline.
            embed = "SELECT ai_embed('text ' || i, secret_name := 'stuck', cache := true, tenant := 'same', {}) "
            embed += "FROM range(2) t(i);"
            client.run(model(server, "stuck", "stall"))
            job = pool.submit(client.run, embed.format("deadline_ms := 3000, on_error := 'null'"), busy)
            time.sleep(0.3)
            started = time.monotonic()
            try:
                client.run(embed.format("deadline_ms := 300"), quiet)
                raise SystemExit("the batch ignored its deadline")
            except AssertionError as error:
                assert "identical request" in str(error), error
            assert time.monotonic() - started < 1.5
            assert job.result(timeout=30) == 2
            # Waiting for a slot that another connection holds counts towards the deadline.
            client.run("SET GLOBAL duckdb_ai_max_concurrent_requests = 1;")
            job = pool.submit(client.run, "SELECT ai_complete('more ' || i) FROM range(4) t(i);", busy)
            time.sleep(0.1)
            started = time.monotonic()
            try:
                client.run("SELECT ai_complete('late', deadline_ms := 100, retry_count := 0);", quiet)
                raise SystemExit("the call ignored its deadline")
            except AssertionError as error:
                assert "free request slot" in str(error), error
            assert time.monotonic() - started < 0.3
            job.result(timeout=30)
        assert elapsed < 0.9, elapsed
        assert server.peak <= 3, server.peak
    finally:
        client.close()
        server.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    parser.add_argument("--library", type=Path)
    args = parser.parse_args()
    deadline(args.duckdb.resolve())
    fallback(args.duckdb.resolve())
    tenants(args.duckdb.resolve())
    if args.library:
        busy_tenant(args.library)
    print("failover smoke passed")
