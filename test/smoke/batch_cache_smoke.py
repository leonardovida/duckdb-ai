#!/usr/bin/env python3
"""Check exact request counts, row mapping, cache boundaries and concurrent ownership on loopback."""

import argparse
import ctypes
import json
import os
import re
import subprocess
import threading
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class Mock:
    def __init__(self):
        self.requests = []
        self.arrived = threading.Event()
        self.release = threading.Event()
        self.shared = 0
        self.lock = threading.Lock()
        owner = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def do_POST(self):
                raw = self.rfile.read(int(self.headers["Content-Length"]))
                body = json.loads(raw)
                with owner.lock:
                    owner.requests.append((body, len(raw)))
                status = 200
                if self.path.endswith("/embeddings"):
                    items = body["input"]
                    items = items if isinstance(items, list) else [items]
                    version = 0
                    if "blocked" in items:
                        with owner.lock:
                            owner.shared += 1
                            version = owner.shared
                        if version == 1:
                            owner.arrived.set()
                            owner.release.wait(timeout=12)
                    if "split" in items and len(items) > 1:
                        status = 413
                        payload = {"error": {"message": "request too large"}}
                    elif "reject" in items:
                        status = 400
                        payload = {"error": {"message": "rejected input"}}
                    else:
                        payload = {
                            "data": [
                                {"index": i, "embedding": [len(item), version]}
                                for i, item in reversed(list(enumerate(items)))
                            ],
                            "usage": {"prompt_tokens": len(items), "total_tokens": len(items)},
                        }
                elif "questions" in body:
                    openai = isinstance(body["questions"], list)
                    jev = body.get("state") == ""
                    supplied = body.get("input", body.get("state"))
                    packed = not jev and supplied.startswith("{")
                    state = json.loads(supplied) if packed else None
                    questions = body["questions"]
                    pairs = [(q["name"], q) for q in questions] if openai else list(questions.items())
                    answers = [] if openai else {}
                    for key, question in reversed(pairs):
                        slot = key.split("q")[0]
                        if jev:
                            text = question["instructions"]["record"]
                        elif packed:
                            assert "only record " + slot + " " in question["instructions"], question
                            text = state[slot]
                        else:
                            text = supplied
                        if text == "missing":
                            continue
                        value = 0.9 if text.startswith("yes") else 0.1
                        if openai:
                            answers.append({"name": key, "type": "predicate", "probability": value})
                        else:
                            answers[key] = {"type": "noul", "noul": value}
                    payload = {
                        "model": body["model"],
                        "answers": answers,
                        "usage": {"input_tokens": 10, "output_tokens": 0},
                    }
                    if "/ai/run/" in self.path:
                        payload = {"result": payload, "success": True}
                else:
                    prompt = body["messages"][-1]["content"]
                    if prompt == "wait for expiry":
                        threading.Event().wait(1.1)
                    if "question" in prompt:
                        prompt = "SELECT 42 AS answer"
                    if prompt.startswith("outage"):
                        status = 503
                        payload = {"error": {"message": "provider unavailable"}}
                    else:
                        payload = {"choices": [{"message": {"content": prompt}}]}
                encoded = json.dumps(payload).encode()
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(encoded)))
                self.end_headers()
                self.wfile.write(encoded)

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.url = f"http://127.0.0.1:{self.server.server_port}"

    def close(self):
        self.release.set()
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)


def run(duckdb):
    mock = Mock()
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith(
            ("DUCKDB_AI_", "GEMINI_", "OPENAI_", "TYPESAFE_", "OLLAMA_", "SYSTEMONE_", "PERPLEXITY_", "CLOUDFLARE_")
        )
    }
    env.update(DUCKDB_AGENT_MODE="0", DUCKDB_AI_ALLOWED_HOSTS="127.0.0.1")
    for prefix in ("GEMINI", "OPENAI", "TYPESAFE", "PERPLEXITY", "CLOUDFLARE", "OLLAMA", "SYSTEMONE"):
        env[prefix + "_BASE_URL"] = mock.url
        env[prefix + "_API_KEY"] = "mock"

    def query(sql):
        mock.requests.clear()
        result = subprocess.run(
            [str(duckdb), "-batch", "-bail", "-json", "-init", os.devnull],
            input="SET threads=1; SET duckdb_ai_provider='openai';" + sql,
            text=True,
            env=env,
            capture_output=True,
            timeout=30,
        )
        assert result.returncode == 0, result.stderr
        output = result.stdout.strip()
        datasets = []
        while output:
            rows, offset = json.JSONDecoder().raw_decode(output)
            datasets.append(rows)
            output = output[offset:].lstrip()
        return datasets

    def stats(dataset, **expected):
        for name, value in expected.items():
            assert int(dataset[0][name]) == value, (name, value, dataset)

    try:
        # Execute the entire cookbook. Planning, reviewing and scoring should never make calls.
        cookbook = (ROOT / "docs/cookbooks/batch-planning.md").read_text()
        blocks = re.findall(r"```sql\n(.*?)```", cookbook, flags=re.S)
        assert len(blocks) == 5
        plans = query("\n".join(blocks[:2]))
        assert not mock.requests
        assert [int(r["requests"]) for r in plans[0]] == [4, 1], plans
        query("\n".join(blocks))
        assert len(mock.requests) == 5, mock.requests

        # Limits span expressions and chunks, including retries, and reset for each execution.
        capped = query(
            """
            SET duckdb_ai_max_requests_per_query = 3;
            SET duckdb_ai_max_concurrent_requests = 8;
            PREPARE run AS SELECT count(r.value) AS ok,
                     countif(r.error LIKE '%max_requests_per_query%') AS stopped
                FROM (SELECT ai_decide(i, {u:'Urgent?'}, return_result := true) r FROM range(2050) t(i));
            EXECUTE run;
            SET duckdb_ai_max_requests_per_query = 1;
            EXECUTE run;
            SELECT ai_complete('a', return_result := true).error AS e1,
                   ai_embed('b', return_result := true).error AS e2;
            SELECT * FROM ai_usage_totals();
            """
        )
        stats(capped[0], ok=3, stopped=2047)
        stats(capped[1], ok=1, stopped=2049)
        assert sum(e is None for e in capped[2][0].values()) == 1, capped
        stats(capped[-1], request_attempts=5)
        assert len(mock.requests) == 5
        blocked = query(
            """
            SELECT ai_complete('cached', cache := true);
            SET duckdb_ai_max_requests_per_query = 0;
            SELECT ai_complete('cached', cache := true) v,
                   ai_complete('new', cache := true, return_result := true).error e;
            SELECT * FROM ai_cache_stats();
            SET duckdb_ai_max_requests_per_query = 2;
            SELECT ai_complete('outage', retry_count := 3, retry_backoff_ms := 0, return_result := true).error e;
            SELECT * FROM ai_usage_totals();
            """
        )
        assert blocked[1][0]["v"] == "cached" and "max_requests_per_query" in blocked[1][0]["e"], blocked
        stats(blocked[2], hits=1, entries=1, in_flight=0)
        assert "max_requests_per_query" in blocked[3][0]["e"]
        stats(blocked[-1], request_attempts=3)
        assert len(mock.requests) == 3
        # A recoverable size rejection and its two child requests consume three attempts.
        split = query(
            """
            SET duckdb_ai_max_requests_per_query = 2;
            SET duckdb_ai_stop_after_failures = 1;
            SELECT ai_embed(t, cache := true, return_result := true) r FROM (VALUES ('split'),('next')) s(t);
            SELECT * FROM ai_cache_stats();
            SELECT * FROM ai_usage_totals();
            """
        )
        assert split[0][0]["r"]["value"] == [5, 0] and "max_requests_per_query" in split[0][1]["r"]["error"], split
        stats(split[1], entries=1, in_flight=0)
        stats(split[-1], request_attempts=2)
        assert len(mock.requests) == 2

        stopped = query(
            """
            SET duckdb_ai_stop_after_failures = 2;
            SET duckdb_ai_max_concurrent_requests = 1;
            SELECT ai_complete(t, retry_count := 1, retry_backoff_ms := 0, return_result := true) r
            FROM (VALUES ('outage1'), ('healthy'), ('outage2'), ('outage3'), ('never sent')) s(t);
            SELECT ai_complete('healthy again') AS v;
            SELECT * FROM ai_usage_totals();
            """
        )
        assert stopped[0][1]["r"]["value"] == "healthy" and stopped[1][0]["v"] == "healthy again"
        assert "stop_after_failures" in stopped[0][-1]["r"]["error"], stopped
        assert all("unavailable" in stopped[0][i]["r"]["error"] for i in [0, 2, 3])
        stats(stopped[-1], request_attempts=8)
        assert len(mock.requests) == 8

        # Cached and uncached execution must agree, including duplicates, interleaved model IDs and NULLs.
        statement = """
            CREATE TEMP TABLE {table} AS
            SELECT i, ai_embed(t, m, cache := {cache}) AS v
            FROM (VALUES (1,'hello','a'), (2,'x','a'), (3,'hello','a'), (4,'x','b'), (5,NULL,'a')) s(i,t,m);
            SELECT v FROM {table} ORDER BY i;
        """
        cold = query(statement.format(table="a", cache="false"))
        assert sum(len(b["input"]) if isinstance(b["input"], list) else 1 for b, _ in mock.requests) == 4
        result = query(
            statement.format(table="a", cache="true")
            + statement.format(table="b", cache="true")
            + "SELECT * FROM ai_cache_stats(); SELECT * FROM ai_usage_totals();"
        )
        assert cold[0] == result[0] == result[1], result
        assert sorted((b["model"], b["input"]) for b, _ in mock.requests) == [
            ("a", ["hello", "x"]),
            ("b", "x"),
        ], mock.requests
        stats(result[2], entries=3, misses=3, hits=3, deduplicated_inputs=2, in_flight=0)
        stats(result[3], provider_events=8, cache_hits=5, request_attempts=2)
        assert 0 < int(result[2][0]["bytes"]) < int(result[2][0]["max_bytes"])
        # A failed owner leaves neither a cached body nor an in-flight entry.
        failed = query(
            """
            SELECT ai_embed('reject',cache := true,return_result := true) r FROM range(4);
            SELECT ai_embed('reject',cache := true,return_result := true) r;
            SELECT * FROM ai_cache_stats();
        """
        )
        assert len(mock.requests) == 2 and all(
            "rejected input" in r["r"]["error"] for r in failed[0] + failed[1]
        ), failed
        stats(failed[2], entries=0, in_flight=0, misses=2, deduplicated_inputs=3)
        cache = query(
            """
            SELECT ai_complete('a',cache:=true,cache_max_entries:=1);
            SELECT ai_complete('b',cache:=true,cache_max_entries:=1);
            SELECT ai_complete('b',cache:=true,cache_max_entries:=1);
            SELECT ai_complete('c',cache:=true,cache_max_entries:=0);
            SELECT ai_complete_json('not json',cache:=true,on_error:='null');
            SELECT * FROM ai_cache_stats();
            SELECT * FROM ai_clear_cache(); SELECT * FROM ai_cache_stats();
        """
        )
        stats(cache[-3], hits=1, misses=4, entries=1, evictions=1, invalidations=1, storage_skips=1)
        assert not any(int(v) for k, v in cache[-1][0].items() if k != "max_bytes"), cache[-1]

        # A rerun over more rows than one DuckDB vector finds every answer.
        mock.requests.clear()
        rerun = "SELECT count(ai_complete('row ' || i, cache := true)) AS n FROM range(3000) t(i);"
        result = query(rerun + rerun + "SELECT * FROM ai_cache_stats();")
        assert len(mock.requests) == 3000, len(mock.requests)
        stats(result[2], entries=3000, hits=3000, misses=3000, evictions=0)

        # Namespaces are local partitions, never provider metadata. Line breaks must stay unambiguous.
        result = query(
            """
            SELECT ai_complete('same', cache := true, cache_namespace := 'v1');
            SELECT ai_complete('same', cache := true, cache_namespace := 'v2');
            SELECT ai_complete('same', cache := true, cache_namespace := 'v1');
            SELECT ai_embed('same', cache := true, cache_namespace := 'v1');
            SELECT ai_embed('same', cache := true, cache_namespace := 'v2');
            SELECT ai_embed('same', cache := true, cache_namespace := 'v1');
            SELECT * FROM ai_cache_stats();
        """
        )
        stats(result[-1], entries=4, misses=4, hits=2)
        assert len(mock.requests) == 4 and not any("cache_namespace" in b for b, _ in mock.requests)

        sql_cache = query(
            """
            SELECT * FROM ai_query_data('question',schema_context:='SELECT 1',cache_namespace:='one');
            SELECT * FROM ai_query_data('question',schema_context:='SELECT 1',cache_namespace:='two');
            SELECT * FROM ai_query_data('question',schema_context:='SELECT 1',cache_namespace:='one');
            SELECT * FROM ai_query_cache_stats();
        """
        )
        stats(sql_cache[-1], entries=2, hits=1, misses=2)
        assert len(mock.requests) == 2

        # A response which expires must be refetched without affecting other entries.
        expired = query(
            """
            SELECT ai_complete('expires', cache := true, cache_ttl_seconds := 1);
            SELECT ai_complete('wait for expiry', cache := false);
            SELECT ai_complete('expires', cache := true, cache_ttl_seconds := 1);
            SELECT * FROM ai_cache_stats();
        """
        )
        stats(expired[-1], entries=1, hits=0, misses=2, expirations=1)
        assert len(mock.requests) == 3

        # A large duplicate group spanning chunks still creates one HTTP request and one retained vector.
        result = query(
            """
            SELECT count(v) AS n, sum(v[1]) AS total FROM (
              SELECT ai_embed('same', cache := true) AS v FROM range(10000));
            SELECT * FROM ai_cache_stats();
            SELECT * FROM ai_usage_totals();
        """
        )
        assert result[0] == [{"n": 10000, "total": 40000.0}], result
        stats(result[-1], request_attempts=1, provider_events=10000, cache_hits=9999)
        stats(result[1], entries=1, misses=1)
        assert int(result[1][0]["hits"]) + int(result[1][0]["deduplicated_inputs"]) == 9999
        assert len(mock.requests) == 1 and mock.requests[0][0]["input"] == "same"

        # Verify the question cap also splits otherwise small requests.
        questions = "{" + ",".join(f"q{i}:'Urgent?'" for i in range(5)) + "}"
        rows = query(
            f"""SELECT count(ai_decide('yes-' || i, {questions}, provider := 'cloudflare',
                     pack_rows := true, batch_size := 32)) n FROM range(25) s(i);"""
        )
        assert rows[-1] == [{"n": 25}] and sorted(len(b["questions"]) for b, _ in mock.requests) == [5, 60, 60]

        questions = "{" + ",".join(f"q{i}:'Urgent?'" for i in range(40)) + "}"
        rows = query(
            f"""SELECT count(ai_decide('yes-' || i, {questions}, provider := 'gemini',
                     pack_rows := true, batch_size := 32, max_request_bytes := 500000)) n FROM range(26) s(i);"""
        )
        assert rows[-1] == [{"n": 26}] and sorted(len(b["questions"]) for b, _ in mock.requests) == [40, 1000]

        for provider in ("gemini", "typesafe", "openai", "ollama", "cloudflare", "perplexity", "systemone"):
            options = f"provider := '{provider}', pack_rows := true, batch_size := 3, cache := true, max_request_bytes := 1024"
            if provider == "systemone":
                options += ", model := 'mock'"
            args = "t, {urgent: 'Is the message urgent?'}, " + options
            # The last partial batch must be reusable with different absolute SQL row indexes.
            result = query(
                f"""
                CREATE TEMP TABLE items AS SELECT * FROM (VALUES (1,'yes'),(2,'no'),(3,NULL),(4,'yes'),(5,'no2'),(6,'yes2')) t(i,t);
                CREATE TEMP TABLE plan AS SELECT ai_decision_plan({args}) p FROM items;
                SELECT countif(p.starts_request) AS requests, sum(p.request_bytes) AS bytes,
                       sum(p.request_rows) AS records, countif(p.duplicate) AS duplicates FROM plan;
                CREATE TEMP TABLE decisions AS SELECT i, ai_decide({args}) d FROM items;
                SELECT d.urgent AS p FROM decisions ORDER BY i;
                SELECT ai_decide({args}).urgent AS p FROM (VALUES (NULL), ('yes2')) t(t);
                SELECT * FROM ai_cache_stats();
            """
            )
            stats(result[0], requests=2, bytes=sum(size for _, size in mock.requests), records=4, duplicates=1)
            assert [r["p"] for r in result[1]] == [0.9, 0.1, None, 0.9, 0.1, 0.9], result
            assert result[2] == [{"p": None}, {"p": 0.9}] and len(mock.requests) == 2, (provider, result, mock.requests)
            stats(result[3], hits=1, misses=2, deduplicated_inputs=1)
            result = query(
                f"""
                CREATE TEMP TABLE items AS SELECT i, IF(i%2=0,'yes','no') || i || repeat(chr(34) || chr(10) || 'é', 24) AS t FROM range(8) s(i);
                CREATE TEMP TABLE plan AS SELECT ai_decision_plan({args}) p FROM items;
                SELECT countif(p.starts_request) AS requests, sum(p.request_bytes) AS bytes FROM plan;
                SELECT ai_decide({args}).urgent AS p FROM items ORDER BY i;
            """
            )
            assert len(mock.requests) >= 3 and all(size <= 1024 for _, size in mock.requests)
            stats(result[0], requests=len(mock.requests), bytes=sum(size for _, size in mock.requests))
            assert [r["p"] for r in result[1]] == [0.9, 0.1] * 4, result

        rows = query(
            """
            SELECT ai_decide(t, {urgent:'Is this urgent?'}, provider:='openai', pack_rows:=true,
                             batch_size:=2, cache:=true,return_result:=true) AS r
            FROM (VALUES ('missing'),('no'),('yes'),('no')) s(t);
        """
        )[0]
        assert [r["r"]["error"] is not None for r in rows] == [True, True, False, True], rows
        assert len(mock.requests) == 2
    finally:
        mock.close()
    print("Batch and cache smoke passed")


def check_concurrent(library):
    # Three connections, one database. Hold the original request until a waiter has joined,
    # then clear the cache and send a replacement with an observably different response.
    mock = Mock()
    api = ctypes.CDLL(str(library.resolve()))
    ptr = ctypes.c_void_p
    api.duckdb_open.argtypes = [ctypes.c_char_p, ctypes.POINTER(ptr)]
    api.duckdb_connect.argtypes = [ptr, ctypes.POINTER(ptr)]
    api.duckdb_query.argtypes = [ptr, ctypes.c_char_p, ptr]
    api.duckdb_interrupt.argtypes = [ptr]
    api.duckdb_disconnect.argtypes = [ctypes.POINTER(ptr)]
    api.duckdb_close.argtypes = [ctypes.POINTER(ptr)]
    handle = ptr()
    connections = []

    def sql(index, statement):
        return api.duckdb_query(connections[index], statement.encode(), None)

    def verify(expected, reverse=False, rows=2, options=""):
        items = ["('blocked')", "('second')"][:rows]
        return f"""
            SELECT CASE WHEN count(*) = {rows} AND bool_and(v[2] = {expected} AND v[1] = length(t))
                        THEN 1 ELSE error('unexpected vector') END
            FROM (SELECT t, ai_embed(t, secret := 'cache_smoke', cache := true{options}) AS v
                  FROM (VALUES {",".join(reversed(items) if reverse else items)}) s(t));
        """

    def wait_for(condition):
        for _ in range(200):
            if sql(2, f"SELECT IF({condition}, 1, error('not yet')) FROM ai_cache_stats();") == 0:
                return
            threading.Event().wait(0.01)
        raise AssertionError("cache statistics never reached " + condition)

    try:
        assert api.duckdb_open(None, ctypes.byref(handle)) == 0
        for _ in range(3):
            connection = ptr()
            assert api.duckdb_connect(handle, ctypes.byref(connection)) == 0
            connections.append(connection)
        assert (
            sql(
                0,
                f"LOAD ai; CREATE SECRET cache_smoke (TYPE duckdb_ai, AI_PROVIDER 'openai', MODEL 'shared', BASE_URL '{mock.url}', API_KEY 'dummy');",
            )
            == 0
        )
        with ThreadPoolExecutor(max_workers=2) as pool:
            try:
                owner = pool.submit(sql, 0, verify(1))
                assert mock.arrived.wait(5)
                waiter = pool.submit(sql, 1, verify(1, True))
                wait_for("coalesced = 2 AND in_flight = 2")
                assert len(mock.requests) == 1
                assert sql(2, "SELECT * FROM ai_clear_cache();") == 0
                assert sql(2, verify(2)) == 0
            finally:
                mock.release.set()
            assert owner.result(timeout=10) == 0 and waiter.result(timeout=10) == 0
        assert sql(2, verify(2, True)) == 0
        assert (
            sql(
                2,
                "SELECT IF(hits=2 AND entries=2 AND misses=2 AND in_flight=0, 1, error('bad stats')) FROM ai_cache_stats();",
            )
            == 0
        )
        assert len(mock.requests) == 2, mock.requests

        # A profile with the wrong dimensions must not fail another connection's valid request.
        mock.shared = 0
        mock.arrived.clear()
        mock.release.clear()
        assert sql(0, "SELECT * FROM ai_clear_cache();") == 0
        assert (
            sql(
                0,
                """
            CREATE EXTERNAL MODEL wrong_dimensions WITH (
                provider = 'openai', model = 'shared', credential = 'cache_smoke',
                model_type = 'embedding', options = '{"embedding_dimensions":3}'
            );
        """,
            )
            == 0
        )
        with ThreadPoolExecutor(max_workers=1) as pool:
            try:
                invalid = pool.submit(
                    sql, 0, verify(1).replace("secret := 'cache_smoke'", "profile := 'wrong_dimensions'")
                )
                assert mock.arrived.wait(5)
                assert sql(1, verify(2)) == 0
            finally:
                mock.release.set()
            assert invalid.result(timeout=10) != 0
        assert sql(2, verify(2)) == 0
        assert len(mock.requests) == 4, mock.requests

        # A query that is cancelled or reaches a limit of its own must not fail the queries that wait for its request.
        for rows, options in ((1, ""), (2, ""), (1, ", timeout_seconds := 1"), (2, ", deadline_ms := 1000")):
            mock.shared = 0
            mock.arrived.clear()
            mock.release.clear()
            mock.requests.clear()
            assert sql(2, "SELECT * FROM ai_clear_cache();") == 0
            with ThreadPoolExecutor(max_workers=2) as pool:
                try:
                    owner = pool.submit(sql, 0, verify(1, rows=rows, options=options))
                    assert mock.arrived.wait(5)
                    waiter = pool.submit(sql, 1, verify(2, rows=rows))
                    wait_for(f"coalesced = {rows}")
                    if not options:
                        api.duckdb_interrupt(connections[0])
                    assert owner.result(timeout=10) != 0
                    assert waiter.result(timeout=10) == 0, (rows, options)
                finally:
                    mock.release.set()
            assert len(mock.requests) == 2, mock.requests
    finally:
        for connection in connections:
            api.duckdb_disconnect(ctypes.byref(connection))
        if handle:
            api.duckdb_close(ctypes.byref(handle))
        mock.close()
    print("Concurrent embedding and cache clear smoke passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    parser.add_argument("--library", type=Path)
    args = parser.parse_args()
    run(args.duckdb)
    if args.library:
        check_concurrent(args.library)
