#!/usr/bin/env python3
"""SQL assistant safety and cost: generated writes, unknown tables, views, the SQL cache, and grouped aggregates."""

import argparse
import json
import os
import re
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def main(duckdb):
    state = {"answer": "", "delay": 0.0, "running": 0, "peak": 0}
    requests = []
    lock = threading.Lock()

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            with lock:
                requests.append(body)
                state["running"] += 1
                state["peak"] = max(state["peak"], state["running"])
            time.sleep(state["delay"])
            text = body["messages"][-1]["content"]
            answer = state["answer"]
            if isinstance(answer, list):
                answer = answer[min(len(requests), len(answer)) - 1]
            status, payload = 200, {"choices": [{"message": {"content": answer or text}}]}
            if "reject this group" in text:
                status, payload = 400, {"error": {"message": "rejected"}}
            with lock:
                state["running"] -= 1
            data = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    env = {k: v for k, v in os.environ.items() if not k.startswith("DUCKDB_AI_")}
    env.update(DUCKDB_AGENT_MODE="0")
    setup = f"""
        SET duckdb_ai_provider = 'openai_compatible'; SET duckdb_ai_model = 'mock';
        SET duckdb_ai_base_url = 'http://127.0.0.1:{server.server_port}/v1';
        CREATE TABLE orders AS SELECT i AS id FROM range(20) t(i);
        CREATE VIEW order_ids AS SELECT id AS public_id FROM orders;
    """

    def run(sql, answer="", error=None):
        requests.clear()
        state.update(answer=answer, peak=0)
        result = subprocess.run(
            [str(duckdb), "-init", os.devnull, "-batch", "-bail", "-jsonlines"],
            input=setup + sql,
            env=env,
            text=True,
            capture_output=True,
            timeout=60,
            check=False,
        )
        if error:
            assert result.returncode and error in result.stderr, (sql, result.stderr)
            return []
        assert result.returncode == 0, (sql, result.stderr)
        return [json.loads(line) for line in result.stdout.splitlines() if line.startswith("{")]

    # A model reply that writes must not run, whichever way the write is written.
    for answer, reason in [
        ("WITH gone AS (DELETE FROM orders RETURNING *) SELECT * FROM gone", "changes data in a WITH clause"),
        (
            "FROM ai_enrich('orders', key := 'id', input := 'id::VARCHAR', task := 'summarize', target := 'x')",
            "function ai_enrich() is not read-only",
        ),
        ("SELECT * FROM query('DROP TABLE orders')", "function query() is not read-only"),
    ]:
        for call in ("SELECT ai_sql('q')", "FROM ai_query_data('q')", "FROM ai_fix_sql('SELECT')"):
            run(call + ";", answer, error=reason)
            assert len(requests) == 1, requests
        run("FROM ai_query_data('q', on_error := 'null');", answer)
    rows = run(
        "CREATE TABLE r AS FROM ai_fix_sql('SELECT', on_error := 'null'); SELECT error FROM ai_usage();", "DROP TABLE x"
    )
    assert "not a single read-only SELECT" in rows[0]["error"], rows

    # A misspelled table stops before a request is paid for, and the error suggests the right one.
    for call in (
        "SELECT ai_sql('q', include_tables := ['order'])",
        "FROM ai_query_data('q', include_tables := 'order')",
    ):
        run(call + ";", "SELECT 1", error='matches include_tables entry "order"')
        assert not requests, requests

    # A view takes part when it is named. Its definition stays private.
    run("SELECT ai_sql('q', include_tables := ['order_ids']);", "SELECT 1")
    prompt = json.dumps(requests)
    assert "public_id" in prompt and "FROM orders" not in prompt, prompt
    run("SELECT ai_sql('q');", "SELECT 1")
    assert "public_id" not in json.dumps(requests), requests

    # A growing table keeps the cached query.
    query = "FROM ai_query_data('how many orders');"
    rows = run(query + "INSERT INTO orders VALUES (20); " + query, "SELECT count(*) AS n FROM orders")
    assert rows == [{"n": 20}, {"n": 21}] and len(requests) == 1, (rows, len(requests))

    # SQL that does not bind is not cached, so the next run asks the model again. The error shows the SQL.
    broken, right = "SELECT order_id FROM orders", "SELECT max(id) AS n FROM orders"
    run("FROM ai_query_data('q');", broken, error=f"Generated SQL: {broken}")
    rows = run(
        "SELECT count(*) AS n FROM ai_query_data('q', on_error := 'null');"
        "FROM ai_query_data('q'); FROM ai_query_data('q');"
        "SELECT error AS n FROM ai_usage() WHERE event = 'ai_query_data_bind_error';",
        [broken, right],
    )
    assert [row["n"] for row in rows[:3]] == [0, 19, 19] and len(requests) == 2, (rows, len(requests))
    assert "order_id" in rows[3]["n"], rows

    # Neither is SQL that no longer binds. The schema context of the call did not change.
    query = "FROM ai_query_data('q', 'CREATE TABLE lines(a INTEGER)');"
    rows = run(
        f"CREATE TABLE lines AS SELECT 1 AS a; {query} ALTER TABLE lines RENAME a TO b; {query} {query}",
        ["SELECT a AS n FROM lines", "SELECT b AS n FROM lines"],
    )
    assert rows == [{"n": 1}] * 3 and len(requests) == 2, (rows, len(requests))

    # Generated SQL can use the CTEs of the surrounding query, also when it is checked first.
    for attempts in (0, 1):
        query = f"FROM ai_query_data('q', 'CREATE TABLE recent(n INTEGER)', fix_attempts := {attempts});"
        rows = run("WITH recent AS (SELECT 42 AS n) " + query, "SELECT n FROM recent")
        assert rows == [{"n": 42}] and len(requests) == 1, (rows, len(requests))

    # Table functions of DuckDB's own extensions that are named after a change are not read-only. A new one belongs in
    # FunctionHasSideEffects(), or in this set when it only reads.
    header = ROOT / "duckdb/src/include/duckdb/main/extension_entries.hpp"
    names = re.findall(r'"(\w+)", "\w+", CatalogType::TABLE_FUNCTION_ENTRY', header.read_text())
    changes = "add alter attach cancel cleanup clear close commit configure copy create delete destroy drop execute expire flush"
    changes += " generate insert load merge pause remove rename repair replace resume rewrite rollback serve set start stop update"
    changing = [name for name in names if set(changes.split()) & set(name.split("_"))]
    calls = ", ".join(f"('{name}')" for name in changing)
    rows = run(f"SELECT name FROM (VALUES {calls}) t(name) WHERE ai_is_read_only_sql('FROM ' || name || '()');")
    assert len(changing) > 50 and [row["name"] for row in rows] == ["iceberg_load_table_response"], (changing, rows)

    # Groups of one aggregate run at the same time, up to the configured limit, and keep their own values. Without a
    # configured limit, each DuckDB thread runs up to eight.
    state["delay"] = 0.05
    groups = "SELECT g, ai_agg('value ' || g, 'x'{}) AS v FROM range(48) t(i), (SELECT 1), LATERAL (SELECT i % 24 AS g) GROUP BY g"
    rows = run(
        f"SET threads = 1; SELECT count(*) AS n FROM ({groups.format('')}) WHERE v LIKE '%value ' || g || '%value ' || g || '%';"
        "SELECT calls::INT AS calls, batch_count::INT AS batches FROM ai_usage_summary();"
    )
    assert rows == [{"n": 24}, {"calls": 24, "batches": 24}], rows
    assert len(requests) == 24 and 2 <= state["peak"] <= 8, state
    run(f"SET threads = 4; SELECT count(v) AS n FROM ({groups.format(', max_concurrent_requests := 1')});")
    assert state["peak"] == 1, state
    failing = """SELECT list(ai_v IS NULL ORDER BY g) AS failed FROM (
        SELECT g, ai_agg(CASE WHEN g = 1 THEN 'reject this group' WHEN g = 2 THEN NULL ELSE 'ok' END, 'x'{}) AS ai_v
        FROM range(4) t(g) GROUP BY g);"""
    assert run(failing.format(", on_error := 'null'")) == [{"failed": [False, True, True, False]}]
    run(failing.format(""), error="rejected")
    server.shutdown()
    print("SQL assistant smoke passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    main(parser.parse_args().duckdb)
