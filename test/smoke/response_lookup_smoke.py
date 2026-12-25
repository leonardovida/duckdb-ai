#!/usr/bin/env python3
"""Characterize response lookup precedence through local HTTP and public SQL."""

import argparse
import json
import os
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

# Keep the DuckDB CLI on its default box output when a coding agent runs these tests.
os.environ["DUCKDB_AGENT_MODE"] = "0"


def run(duckdb):
    body = ""
    status = 200
    requests = []

    class Provider(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def do_POST(self):
            requests.append(json.loads(self.rfile.read(int(self.headers["Content-Length"]))))
            payload = body.encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

    server = HTTPServer(("127.0.0.1", 0), Provider)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    env = {key: value for key, value in os.environ.items() if not key.startswith("DUCKDB_AI_")}
    env["OPENAI_API_KEY"] = "response-lookup-dummy"
    env["DUCKDB_AI_ALLOWED_HOSTS"] = "127.0.0.1"
    options = f"""
        model := 'lookup-mock', base_url := 'http://127.0.0.1:{server.server_port}',
        cache := false, retry_count := 0, fail_on_error := false
    """

    def execute(sql):
        requests.clear()
        result = subprocess.run(
            [str(duckdb), "-batch", "-bail", "-json", "-init", os.devnull],
            input="SET threads=1;" + sql,
            text=True,
            capture_output=True,
            env=env,
            timeout=30,
        )
        assert result.returncode == 0, result.stderr
        assert len(requests) == 1, requests
        return json.loads(result.stdout)

    checks = 0
    try:
        # All five diagnostic fields must keep independent depth-first lookup.
        status = 400
        error_cases = [
            (
                '{"nested":[{"message":"first","type":"nested"}],"message":"later","code":"bad"}',
                " [type=nested, code=bad]: first",
            ),
            ('{"message":"","nested":{"message":"ignored"},"error":"fallback","detail":"last"}', ": fallback"),
            ('{"message":17,"error":{"detail":"nested detail"}}', ": nested detail"),
            ('{"message":"first","message":"second","type":"","code":"bad"}', " [code=bad]: first"),
            ('{"message":"quoted \\"value\\"\\nresponse-lookup-dummy"}', ': quoted "value"\n[redacted]'),
            ('{"message":"partial"', ': {"message":"partial"'),
            ('{"message":false}', ': {"message":false}'),
            ('[null,{"error":"array error"}]', ": array error"),
        ]
        prefix = 'AI provider "openai" (openai_chat, model "lookup-mock") returned HTTP 400'
        for body, suffix in error_cases:
            rows = execute(
                f"""
                CREATE TEMP TABLE result AS SELECT ai_try_complete('lookup', provider := 'openai', {options}) r;
                SELECT r.response, r.error, (SELECT error FROM ai_usage()) usage_error FROM result;
            """
            )
            expected = prefix + suffix
            assert len(rows) == 1 and rows[0]["response"] is None, rows
            assert rows[0]["error"] == expected, rows[0]["error"]
            assert rows[0]["usage_error"] == expected, rows
            checks += 1

        # The type and message of an error object come before other fields with these names.
        body = '{"type":"error","error":{"type":"overloaded_error","message":"Overloaded"},"request_id":"r"}'
        rows = execute(f"SELECT ai_try_complete('lookup', provider := 'openai', {options}).error AS error;")
        assert rows[0]["error"] == prefix + " [type=overloaded_error]: Overloaded", rows
        checks += 1

        status = 200
        # Only the answer is returned as the answer. OpenRouter reports a failed model with HTTP 200, and keeps the reason
        # of the model's provider in "raw".
        citation = '"annotations":[{"url_citation":{"content":"a source"}}]'
        returned = 'AI provider "openai" (openai_chat, model "lookup-mock") returned '
        for body, text, error, http_status in (
            ('{"choices":[{"message":{"content":null,' + citation + '},"finish_reason":"stop"}]}', "", None, 200),
            ('{"choices":[{"delta":{"content":"in a delta"},"finish_reason":"stop"}]}', "in a delta", None, 200),
            ('{"result":{"content":"in a wrapper"}}', "in a wrapper", None, 200),
            ('{"error":null,"choices":[{"message":{"content":"fine"}}]}', "fine", None, 200),
            (
                '{"error":{"code":502,"message":"Provider returned error","metadata":{"raw":"out of memory"}}}',
                None,
                returned + "HTTP 502: Provider returned error: out of memory",
                502,
            ),
            (
                '{"choices":[{"message":{"content":"par"},"finish_reason":"error","error":{"code":429,"message":"slow"}}]}',
                None,
                returned + "HTTP 429: slow",
                429,
            ),
            (
                '{"error":{"type":"bad","message":"no"},"request":{"messages":[{"content":"the prompt"}]}}',
                None,
                returned + "an error [type=bad]: no",
                200,
            ),
        ):
            rows = execute(
                f"""
                CREATE TEMP TABLE result AS SELECT ai_try_complete('lookup', provider := 'openai', {options}) r;
                SELECT r.response, r.error, http_status FROM result CROSS JOIN ai_usage();
            """
            )
            assert rows == [{"response": text, "error": error, "http_status": http_status}], (body, rows)
            checks += 1
        # A redaction service can also list the originals that it found.
        for body, text in (
            ('{"status":"ok","entities":[{"text":"alice@example.com"}]}', None),
            ('{"entities":[{"text":"alice@example.com"}],"result":{"text":"mail [EMAIL]"}}', "mail [EMAIL]"),
        ):
            rows = execute(f"SELECT ai_redact('lookup', provider := 'privacy_filter', {options}) AS text;")
            assert rows == [{"text": text}], (body, rows)
            checks += 1

        # Direct usage reads must reject unsigned overflow and non-integer JSON
        # values without searching nested fields for a replacement.
        for token, expected in (
            ("0", 0),
            ("9223372036854775807", 9223372036854775807),
            ("9223372036854775808", None),
            ("18446744073709551615", None),
            ("-9223372036854775808", None),
            ("1.0", None),
            ("true", None),
            ('"5"', None),
            ("null", None),
        ):
            body = (
                '{"choices":[{"message":{"content":"integer lookup"}}],'
                '"usage":{"prompt_tokens":' + token + ',"nested":{"prompt_tokens":5}}}'
            )
            rows = execute(
                f"""
                CREATE TEMP TABLE result AS SELECT ai_try_complete('lookup', provider := 'openai', {options}) r;
                SELECT r.response, r.error, prompt_tokens FROM result CROSS JOIN ai_usage();
            """
            )
            assert rows == [{"response": "integer lookup", "error": None, "prompt_tokens": expected}], (body, rows)
            checks += 1

        scalar_cases = [
            ('{"nested":{"embedding":[1,2]},"embedding":[3,4]}', [1, 2], None, None),
            ('{"embedding":{"other":[3,4],"embedding":[5,6]}}', [3, 4], None, None),
            ('{"embedding":[0,"bad",{"embedding":[5,6]}]}', [5, 6], None, None),
            ('{"embedding":[],"embedding":[3,4],"embeddings":[[7,8]]}', [7, 8], None, None),
            ('{"embedding":[],"embedding":[3,4]}', None, None, None),
            ('{"embeddings":[[7,8]]}', [7, 8], None, None),
            ('{"embedding":[1,2],"usage":{"prompt_tokens":5,"total_tokens":7},"prompt_tokens":9}', [1, 2], 5, 7),
            ('{"embedding":[1,2],"prompt_tokens":9223372036854775808,"usage":{"prompt_tokens":5}}', [1, 2], None, None),
            ('{"embedding":[1,2],"usage":{"prompt_tokens":9223372036854775808},"prompt_tokens":5}', [1, 2], 5, None),
            ('{"embedding":[1,2],"prompt_tokens":2.5,"usage":{"prompt_tokens":5,"total_tokens":7}}', [1, 2], 5, 7),
            ('{"embedding":[1,2],"prompt_tokens":0}', [1, 2], 0, None),
            ('{"embedding":[1,2],"prompt_tokens":9223372036854775807}', [1, 2], 9223372036854775807, None),
            ('{"embedding":[1,2],"prompt_tokens":18446744073709551615,"prompt_tokens":5}', [1, 2], None, None),
            ('{"embedding":[1,2],"prompt_tokens":-9223372036854775808,"prompt_tokens":5}', [1, 2], None, None),
            ('{"embedding":[1,2],"prompt_tokens":true,"usage":{"prompt_tokens":5}}', [1, 2], 5, None),
            ('{"embedding":[1,2],"prompt_tokens":"5","usage":{"prompt_tokens":7}}', [1, 2], 7, None),
            ('{"embedding":[1,2],"prompt_tokens":null,"usage":{"prompt_tokens":5}}', [1, 2], 5, None),
            (
                '{"embedding":[1,2],"usage":[{"prompt_tokens":18446744073709551615},{"prompt_tokens":5}]}',
                [1, 2],
                5,
                None,
            ),
            ('{"embedding":[1,2],"text":"cut o', None, None, None),
            ('null', None, None, None),
        ]
        for body, values, prompt_tokens, total_tokens in scalar_cases:
            rows = execute(
                f"""
                CREATE TEMP TABLE result AS SELECT ai_embed('lookup', provider := 'openai', {options}) embedding;
                SELECT embedding, prompt_tokens, total_tokens, error FROM result CROSS JOIN ai_usage();
            """
            )
            error = rows[0]["error"]
            if values is None:
                # Usage rows hold the plain message, like the HTTP error cases above.
                reason = "returned invalid JSON" if "cut o" in body else "response contained an empty embedding: "
                assert reason in error and error.endswith(": " + body), error
            else:
                assert error is None, rows
            assert rows == [
                {"embedding": values, "prompt_tokens": prompt_tokens, "total_tokens": total_tokens, "error": error}
            ], (body, rows)
            checks += 1

        # Never skip a malformed vector and shift subsequent results into the wrong rows.
        # A standard scalar response must also have exactly one entry at index zero.
        for provider, count, body, diagnostic in (
            ("openai", 2, '{"data":[{"embedding":[1]},{},{"embedding":[2]}]}', "invalid vector at position 1"),
            ("ollama", 2, '{"embeddings":[[1],["bad"],[2]]}', "invalid vector at position 1"),
            ("openai", 1, '{"data":[{"embedding":[1],"index":2}]}', "outside the expected range"),
            ("openai", 1, '{"data":[{"embedding":[1]},{"embedding":[2]}]}', "2 embeddings for 1 input"),
            ("ollama", 1, '{"embeddings":[[1],[2]]}', "2 embeddings for 1 input"),
        ):
            rows = execute(
                f"""
                CREATE TEMP TABLE result AS
                    SELECT ai_embed('row ' || i, provider := '{provider}', {options}) v FROM range({count}) t(i);
                SELECT (SELECT count(v) FROM result) successes, error FROM ai_usage();
            """
            )
            assert len(rows) == count and all(r["successes"] == 0 and diagnostic in r["error"] for r in rows), rows
            checks += 1

        # A representable integer index gets a range diagnostic. An unsigned
        # overflow or floating-point index gets the earlier type diagnostic.
        for index, message in (
            ("-9223372036854775808", "index -9223372036854775808 is outside the expected range [0, 2)"),
            ("9223372036854775807", "index 9223372036854775807 is outside the expected range [0, 2)"),
            ("9223372036854775808", "contained a non-integer index"),
            ("18446744073709551615", "contained a non-integer index"),
            ("0.0", "contained a non-integer index"),
        ):
            body = '{"data":[{"embedding":[1,2],"index":' + index + '},{"embedding":[3,4],"index":1}]}'
            rows = execute(
                f"""
                CREATE TEMP TABLE result AS
                    SELECT ai_embed('lookup ' || i, provider := 'openai', {options}) embedding FROM range(2) t(i);
                SELECT (SELECT count(embedding) FROM result) successes, error FROM ai_usage() ORDER BY event_id;
            """
            )
            expected = "AI provider embedding response " + message
            assert rows == [{"successes": 0, "error": expected}] * 2, (body, rows)
            checks += 1

        for provider in ("openai", "ollama"):
            field = (
                '"data":[{"embedding":[3,4],"index":1},{"embedding":[1,2],"index":0}]'
                if provider == "openai"
                else '"embeddings":[[1,2],[3,4]]'
            )
            for usage, expected_prompt in (
                ('"usage":{"prompt_tokens":5,"total_tokens":7}', "[3, 2]"),
                # Embeddings have only input tokens, so the total stands in for a count that cannot be read.
                ('"prompt_tokens":9223372036854775808,"usage":{"prompt_tokens":5,"total_tokens":7}', "[4, 3]"),
            ):
                body = "{" + field + "," + usage + "}"
                rows = execute(
                    f"""
                    CREATE TEMP TABLE result AS
                        SELECT i, ai_embed('lookup ' || i, provider := '{provider}', {options}) embedding FROM range(2) t(i);
                    SELECT (SELECT list(embedding ORDER BY i) FROM result) embeddings,
                           list(prompt_tokens ORDER BY event_id)::VARCHAR prompt_tokens,
                           list(total_tokens ORDER BY event_id) total_tokens,
                           count(error) errors FROM ai_usage();
                """
                )
                assert rows == [
                    {
                        "embeddings": [[1, 2], [3, 4]],
                        "prompt_tokens": expected_prompt,
                        "total_tokens": [4, 3],
                        "errors": 0,
                    }
                ], (body, rows)
                assert requests[0]["input"] == ["lookup 0", "lookup 1"], requests
                checks += 1
            for body, diagnostic in (
                ('{"embeddings":', "returned invalid JSON (malformed JSON"),
                ("null", "AI provider embedding response returned 0 embeddings for 2 inputs"),
            ):
                rows = execute(
                    f"""
                    CREATE TEMP TABLE result AS
                        SELECT ai_embed('lookup ' || i, provider := '{provider}', {options}) embedding FROM range(2) t(i);
                    SELECT (SELECT count(embedding) FROM result) successes, error FROM ai_usage() ORDER BY event_id;
                """
                )
                assert len(rows) == 2 and all(row["successes"] == 0 for row in rows), rows
                for row in rows:
                    assert diagnostic in row["error"], rows
                checks += 1

        # Ollama scalar lookup never falls back to the singular field.
        body = '{"embeddings":[[],[3,4]],"embedding":[5,6]}'
        rows = execute(
            f"""
            CREATE TEMP TABLE result AS SELECT ai_embed('lookup', provider := 'ollama', {options}) embedding;
            SELECT embedding, error FROM result CROSS JOIN ai_usage();
        """
        )
        assert len(rows) == 1 and rows[0]["embedding"] is None, rows
        assert rows[0]["error"] == "AI provider embedding response contained an empty embedding: " + body, rows
        checks += 1
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    print(f"response lookup smoke passed ({checks} cases)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=Path(__file__).resolve().parents[2] / "build/release/duckdb")
    run(parser.parse_args().duckdb)
