#!/usr/bin/env python3
"""Check embedding request boundaries, input order, cache reuse and failure isolation."""

import argparse
import json
import os
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


def run(duckdb):
    requests = []

    class Provider(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            status = 200
            if self.path == "/api/embed":
                texts = request["input"]
                texts = texts if isinstance(texts, list) else [texts]
                response = {"embeddings": [[len(text), 3] for text in texts], "prompt_eval_count": 4 * len(texts)}
            elif self.path.endswith("/embeddings"):
                texts = request["input"]
                texts = texts if isinstance(texts, list) else [texts]
                model = request["model"]
                requests.append((model, texts))
                too_long = next((text for text in texts if text.startswith("long:")), None)
                if too_long:
                    status = int(too_long.split(":")[1])
                    response = {"error": {"message": too_long.split(":", 2)[2]}}
                elif "split" in texts and len(texts) > 1:
                    status = 413
                    response = {"error": "payload too large"}
                elif "fail" in texts or model == "wrong":
                    status = 400
                    response = {"error": "invalid input"}
                else:
                    response = {
                        "data": [
                            {"index": i, "embedding": [len(text), 2 if model == "second" else 1]}
                            for i, text in reversed(list(enumerate(texts)))
                        ]
                    }
                    if model == "total":
                        response["usage"] = {"total_tokens": 4 * len(texts)}
            else:
                requests.append(("fallback", []))
                response = {"choices": [{"message": {"content": "short"}}]}
            body = json.dumps(response).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Provider)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    url = f"http://127.0.0.1:{server.server_port}"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_"))}
    env.update(DUCKDB_AGENT_MODE="0", DUCKDB_AI_ALLOWED_HOSTS="127.0.0.1", OPENAI_API_KEY="dummy", OPENAI_BASE_URL=url)
    env["OLLAMA_BASE_URL"] = url
    for provider in ("ZAI", "COHERE", "GEMINI", "DASHSCOPE"):
        env.update({f"{provider}_API_KEY": "dummy", f"{provider}_BASE_URL": url})
    setup = f"""
        SET threads = 1;
        SET duckdb_ai_provider = 'openai';
        SET duckdb_ai_embedding_model = 'first';
        SET duckdb_ai_task_model = 'mock';
        SET duckdb_ai_retry_count = 0;
        CREATE EXTERNAL MODEL small WITH (
            provider = 'openai', model = 'first', location = '{url}', model_type = 'embedding',
            options = '{{"max_batch_inputs":2,"max_input_tokens":3,"context_size":64}}'
        );
    """

    def execute(query, error=None):
        requests.clear()
        result = subprocess.run(
            [str(duckdb), "-batch", "-bail", "-json", "-init", os.devnull],
            input=setup + query,
            text=True,
            env=env,
            capture_output=True,
            timeout=30,
        )
        if error:
            assert result.returncode and error in result.stderr, result.stderr
            return
        assert result.returncode == 0, result.stderr
        # CREATE EXTERNAL MODEL emits a confirmation before the actual SELECT.
        _, offset = json.JSONDecoder().raw_decode(result.stdout)
        return json.loads(result.stdout[offset:])

    try:
        # A local rejection must not null valid inputs or send the rejected text to the provider.
        query = """
            CREATE TEMP TABLE results AS
            SELECT i, ai_embed(t, profile := 'small', on_error := 'null') AS v
            FROM (VALUES (1, 'a'), (2, repeat('x', 13)), (3, 'ccc')) s(i,t);
            SELECT (SELECT list(v ORDER BY i) FROM results) AS vectors, count(error) AS errors,
                   max(error) AS reason FROM ai_usage();
        """
        row = execute(query)[0]
        assert row["vectors"] == [[1, 1], None, [3, 1]] and row["errors"] == 1, row
        assert "context limit is 3" in row["reason"], row
        assert requests == [("first", ["a", "ccc"])], requests
        execute(query.replace(", on_error := 'null'", ""), error="context limit is 3")
        assert not requests, requests

        # Ollama and some gateways report one token count, which is also the input that has a price.
        for options in ("provider := 'ollama', model := 'mock'", "model := 'total'"):
            row = execute(
                f"""
                CREATE TEMP TABLE results AS
                SELECT ai_embed(t, {options}, cache := true, input_token_price_per_million := 1) AS v
                FROM (VALUES ('a'), ('bb'), ('ccc')) s(t);
                SELECT sum(prompt_tokens)::INT AS input, sum(total_tokens)::INT AS total,
                       round(sum(estimated_cost_usd) * 1e6)::INT AS cost FROM ai_usage();
            """
            )[0]
            assert row == {"input": 12, "total": 12, "cost": 12}, (options, row)

        # Providers reject a request with more texts than they document.
        for provider, limit in (("zai", 64), ("cohere", 96), ("gemini", 100), ("dashscope", 10)):
            execute(
                f"SELECT count(ai_embed(i::VARCHAR, provider := '{provider}', model := 'first')) FROM range(130) t(i);"
            )
            sizes = sorted((len(texts) for _, texts in requests), reverse=True)
            assert sizes == [limit] * (130 // limit) + [130 % limit] * (130 % limit > 0), (provider, sizes)

        # Interleaved model arguments must not turn a chunk into one HTTP request per row.
        rows = execute(
            """
            SELECT i, ai_embed(t, m) AS v
            FROM (VALUES (1,'a','first'), (2,'bb','second'), (3,NULL,'second'),
                         (4,'ccc','first'), (5,'ddd','second'), (6,'x',NULL)) s(i,t,m) ORDER BY i;
        """
        )
        assert [r["v"] for r in rows] == [[1, 1], [2, 2], None, [3, 1], [3, 2], None], rows
        assert sorted(requests) == [("first", ["a", "ccc"]), ("second", ["bb", "ddd"])], requests

        # A rejected text leaves the other texts of its request and other batches intact, regardless of parallelism.
        for workers in (1, 3):
            rows = execute(
                f"""
                SELECT i, ai_embed(t, profile := 'small', on_error := 'null',
                                   max_concurrent_requests := {workers}) AS v
                FROM (VALUES (1,'a'), (2,'bb'), (3,'fail'), (4,'ccc'), (5,'dddd')) s(i,t) ORDER BY i;
            """
            )
            assert [r["v"] for r in rows] == [[1, 1], [2, 1], None, [3, 1], [4, 1]], rows

        # The provider does not say why it rejects a request. If one text works, look for the texts that do not.
        for rejected, model, failed, sent in (([5], "first", 1, 8), ([1, 6], "first", 2, 10), ([], "wrong", 8, 4)):
            rows = execute(
                f"""
                CREATE TEMP TABLE results AS
                SELECT i, ai_embed(CASE WHEN i IN ({", ".join(map(str, rejected)) or "NULL"}) THEN 'fail'
                                        ELSE repeat('x', i::INT + 1) END, model := '{model}', on_error := 'null') AS v
                FROM range(8) t(i);
                SELECT count(*) FILTER (WHERE v IS NULL)::INT AS failed, bool_and(v[1] = i + 1) AS right,
                       (SELECT count(error)::INT FROM ai_usage()) AS errors FROM results;
            """
            )
            assert rows[0]["failed"] == rows[0]["errors"] == failed, (rejected, rows, requests)
            assert rows[0]["right"] is not False and len(requests) == sent, (rejected, rows, requests)
        # A query that stops at the first error does not look for the text.
        execute("SELECT ai_embed(t) FROM (VALUES ('a'), ('bb'), ('fail'), ('ccc')) s(t);", error="invalid input")
        assert len(requests) == 1, requests

        # A 413 split can end in a failing singleton. Its sibling and an earlier cache hit survive.
        rows = execute(
            """
            CREATE TEMP TABLE seed AS SELECT ai_embed('a', cache := true);
            CREATE TEMP TABLE results AS SELECT i, ai_embed(t, cache := true, on_error := 'null') AS v
            FROM (VALUES (1,'a'), (2,'fail'), (3,'split')) s(i,t);
            SELECT (SELECT list(v ORDER BY i) FROM results) AS vectors,
                   count(error) AS errors, count(*) FILTER (WHERE cache_hit) AS hits FROM ai_usage();
        """
        )
        assert rows == [{"vectors": [[1, 1], None, [5, 1]], "errors": 1, "hits": 1}], rows
        assert [r[1] for r in requests] == [["a"], ["fail", "split"], ["fail"], ["split"]], requests

        # A text that is too long for the model fails alone. Each provider words this error differently.
        for status, message in (
            (400, "Invalid 'input[3]': maximum input length is 8192 tokens."),
            (400, "This model's maximum context length is 8192 tokens, however you requested 10001 tokens"),
            (400, "Input is too long. Max length is 8192 got 8193"),
            (400, "Range of input length should be [1, 8192]"),
            (400, "The input (9000 tokens) is longer than the model's context length (8192 tokens)."),
            (400, "Unable to submit request because the input token count is 9000 but the model supports up to 2048."),
            (400, "request (10028 tokens) exceeds the available context size (2048 tokens), try increasing it"),
            (500, "the input length exceeds the context length"),
            (500, "input (10002 tokens) is too large to process. increase the physical batch size"),
            (500, "failed to encode response: json: unsupported value: NaN"),
        ):
            text = f"long:{status}:{message}".replace("'", "''")
            rows = execute(
                f"""
                RESET duckdb_ai_retry_count;
                CREATE TEMP TABLE results AS SELECT i, ai_embed(t, on_error := 'null') AS v
                FROM (VALUES (1,'a'), (2,'bb'), (3,'{text}'), (4,'dddd')) s(i,t);
                SELECT (SELECT list(v ORDER BY i) FROM results) AS vectors, count(error) AS errors,
                       max(error) AS reason FROM ai_usage();
            """
            )
            assert rows[0]["vectors"] == [[1, 1], [2, 1], None, [4, 1]] and rows[0]["errors"] == 1, (message, rows)
            hint = "Try another embedding model" if "NaN" in message else "ai_generate_chunks() splits long texts"
            assert message in rows[0]["reason"] and hint in rows[0]["reason"], (message, rows)
            # The whole request, its halves and the 2 texts of the second half. None is sent again.
            assert len(requests) == 5, (message, requests)

        rows = execute(
            """
            SELECT i, ai_similarity(a,b,profile := 'small',on_error := 'null') IS NULL AS failed
            FROM (VALUES (1,'a','bb'), (2,'a',repeat('x',13)), (3,'bb','a'),
                         (4,'fail','ccc'), (5,'dddd','a')) s(i,a,b) ORDER BY i;
        """
        )
        assert [r["failed"] for r in rows] == [False, True, False, True, False], rows
        # The request with the rejected text, and its 2 texts on their own.
        assert len(requests) == 5, requests

        # Keep a typed vector for success, a diagnostic for failure, and a NULL struct for skipped rows.
        rows = execute(
            """
            CREATE TEMP TABLE saved AS
            SELECT i, ai_embed(t, profile := 'small', return_result := true) AS r
            FROM (VALUES (1,'a'), (2,''), (3,NULL), (4,'bb'), (5,repeat('x', 13)), (6,'fail')) s(i,t);
            SELECT r IS NULL AS skipped, r.value AS v, r.error AS error, r.provider AS provider,
                   r.model AS model FROM saved ORDER BY i;
            """
        )
        assert [r["v"] for r in rows] == [[1, 1], None, None, [2, 1], None, None], rows
        assert rows[2]["skipped"] and rows[2]["error"] is None and rows[2]["model"] is None, rows
        assert rows[0]["provider"] == "openai" and rows[0]["model"] == "first", rows
        assert "empty" in rows[1]["error"] and "limit is 3" in rows[4]["error"] and "400" in rows[5]["error"], rows
        assert sorted(requests) == [("first", ["a", "bb"]), ("first", ["fail"])], requests
        rows = execute(
            """
            CREATE TEMP TABLE scores AS
            SELECT i, ai_similarity(a,b,profile := 'small',return_result := true) AS r
            FROM (VALUES (1,'abc','abc'), (2,'abc',repeat('x',13)), (3,'abc','abc')) s(i,a,b);
            SELECT r.value AS score, r.error AS error FROM scores ORDER BY i;
            """
        )
        assert abs(rows[0]["score"] - 1) < 1e-12 and rows[0] == rows[2], rows
        assert rows[1]["score"] is None and "limit is 3" in rows[1]["error"], rows
        assert requests == [("first", ["abc"])], requests

        # Only the invalid input should incur the cost of a generative fallback.
        artifact = {
            "version": 1,
            "optimization": "minimize_cost",
            "usable": True,
            "accuracy": 1,
            "confidence_margin": 0.05,
            "labels": ["long", "short"],
            "centroids": [[1, 0], [0, 1]],
            "embedding": {"provider": "openai", "model": "first", "base_url": url},
        }
        rows = execute(
            f"""
            CREATE TEMP TABLE results AS SELECT i, ai_classify_optimized(t, '{json.dumps(artifact)}') AS r
            FROM (VALUES (1,'longer'), (2,''), (3,'longer')) s(i,t);
            SELECT r.value AS label, r.used_fallback AS fallback FROM results ORDER BY i;
        """
        )
        assert [r["fallback"] for r in rows] == [False, True, False], rows
        assert [r["label"] for r in rows] == ["long", "short", "long"], rows
        assert requests == [("first", ["longer"]), ("fallback", [])], requests

        # Repeated input text can use different artifacts in the same vector.
        flipped = dict(artifact, labels=["short", "long"])
        rows = execute(
            f"""
            CREATE TEMP TABLE results AS SELECT i, ai_classify_optimized('longer', a) AS r
            FROM (VALUES (1,'{json.dumps(artifact)}'), (2,'{json.dumps(flipped)}'),
                         (3,NULL), (4,'bad'), (5,'{json.dumps(artifact)}')) s(i,a);
            SELECT r.value AS label, r.error IS NOT NULL AS failed FROM results ORDER BY i;
        """
        )
        assert [r["label"] for r in rows] == ["long", "short", None, None, "long"], rows
        assert [r["failed"] for r in rows] == [False, False, False, True, False], rows
        assert requests == [("first", ["longer"])], requests
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)
    print("Embedding batch smoke passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=Path(__file__).resolve().parents[2] / "build/release/duckdb")
    run(parser.parse_args().duckdb)
