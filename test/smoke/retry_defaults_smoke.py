#!/usr/bin/env python3
"""Without retry_count, brief failures are retried twice. Lasting ones and paid side effects are not repeated."""

import json
import os
import socket
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
QUOTA = {"error": {"message": "You exceeded your current quota", "code": "insufficient_quota"}}


class Handler(BaseHTTPRequestHandler):
    paths = []
    failures = 0
    status = 503
    body = {"error": {"message": "busy"}}
    delay = 0
    drop = False
    headers_sent = ()

    def do_POST(self):
        self.rfile.read(int(self.headers["Content-Length"]))
        Handler.paths.append(self.path)
        fail = Handler.failures > 0
        Handler.failures -= 1
        if fail and Handler.drop:
            self.connection.shutdown(socket.SHUT_RDWR)
            return
        if fail and Handler.delay:
            time.sleep(Handler.delay)
        body = {"choices": [{"message": {"content": "ok"}, "finish_reason": "stop"}], "usage": {}}
        encoded = json.dumps(Handler.body if fail else body).encode()
        try:
            self.send_response(Handler.status if fail else 200)
            self.send_header("Content-Length", str(len(encoded)))
            for name, value in Handler.headers_sent if fail else ():
                self.send_header(name, value)
            self.end_headers()
            self.wfile.write(encoded)
        except OSError:
            pass  # The client gave up first, as the timeout case expects.

    def do_CONNECT(self):
        Handler.paths.append(self.path)
        self.send_response(Handler.status)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *_):
        pass


def run(duckdb):
    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{server.server_port}"
    base = {key: value for key, value in os.environ.items() if not key.startswith(("DUCKDB_AI", "OPENAI", "OLLAMA"))}
    base["DUCKDB_AGENT_MODE"] = "0"
    call = "SELECT ai_try_complete('x').error AS error;"

    def attempts(sql=call, failures=99, status=503, body=None, delay=0, drop=False, env=None, provider_url=None):
        Handler.paths = []
        Handler.failures, Handler.status, Handler.delay, Handler.drop = failures, status, delay, drop
        Handler.body = body or {"error": {"message": "busy"}}
        setup = f"""SET duckdb_ai_provider='openai_compatible'; SET duckdb_ai_base_url='{provider_url or url}/v1';
            SET duckdb_ai_retry_backoff_ms=1;"""
        result = subprocess.run(
            [str(duckdb), "-batch", "-bail", "-json", "-init", os.devnull],
            input=setup + sql,
            text=True,
            capture_output=True,
            env={**base, **(env or {})},
            timeout=30,
            check=False,
        )
        output = result.stdout[result.stdout.rfind("\n[") + 1 :]
        rows = json.loads(output) if output.startswith("[{") else []
        return len(Handler.paths), rows[0].get("error") if rows else result.stderr

    try:
        for status in (408, 429, 500, 503):
            result = attempts(failures=2, status=status)
            assert result == (3, None), (status, result)
        count, error = attempts()
        assert count == 3 and "HTTP 503" in error, (count, error)
        assert attempts(failures=1, drop=True) == (2, None)

        # The delay in milliseconds wins over the rounded one, in either order.
        for order in (1, -1):
            Handler.headers_sent = [("retry-after-ms", "20"), ("Retry-After", "30")][::order]
            started = time.monotonic()
            assert attempts(failures=1, status=429) == (2, None)
            assert time.monotonic() - started < 10, order
        # A fraction of a second counts. A delay of 0 or a time in the past uses the backoff, not up all retries at once.
        for delay, backoff_ms in (("0.7", 1), ("0", 700), ("Thu, 01 Jan 2026 00:00:00 GMT", 700)):
            Handler.headers_sent = [("Retry-After", delay)]
            started = time.monotonic()
            retried = attempts(f"SET duckdb_ai_retry_backoff_ms={backoff_ms};" + call, failures=1, status=429)
            assert retried == (2, None) and time.monotonic() - started >= 0.7, (delay, retried)
        Handler.headers_sent = ()

        # These do not recover by waiting, or would multiply the time limit and possibly the bill.
        for status in (400, 401, 404):
            assert attempts(status=status)[0] == 1, status
        assert attempts(status=429, body=QUOTA)[0] == 1
        timed_out = "SELECT ai_try_complete('x', timeout_seconds := 1).error AS error;"
        count, error = attempts(timed_out, delay=2)
        assert count == 1 and "time limit" in error, (count, error)
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            closed = f"http://127.0.0.1:{probe.getsockname()[1]}"
        result = attempts(call, provider_url=closed)
        assert "Couldn't connect" in result[1], result

        # A proxy that refuses to connect is not a server that dropped the connection.
        for status, tries, hint in ((403, 1, "allow it"), (407, 1, "a user name and a password"), (503, 3, "NO_PROXY")):
            result = attempts(status=status, provider_url="https://api.example.test", env={"https_proxy": url})
            assert result[0] == tries and f"the proxy returned HTTP {status}" in result[1], (status, result)
            assert "The proxy in https_proxy" in result[1] and hint in result[1], (status, result)
        result = attempts(provider_url="https://api.example.test", env={"https_proxy": closed})
        assert "https_proxy is set, so check that the proxy is reachable" in result[1], result
        result = attempts(provider_url=url.replace("http:", "https:"))
        assert "start its URL with http://" in result[1], result

        # An explicit value keeps its meaning, from an option, a setting or the environment.
        assert attempts("SELECT ai_try_complete('x', retry_count := 0).error AS error;")[0] == 1
        assert attempts("SELECT ai_try_complete('x', retry_count := 4).error AS error;")[0] == 5
        assert attempts("SET duckdb_ai_retry_count = 0;" + call)[0] == 1
        assert attempts(call, env={"DUCKDB_AI_RETRY_COUNT": "1"})[0] == 2
        assert attempts("SELECT ai_try_complete('x', retry_count := 1).error AS error;", status=429, body=QUOTA)[0] == 2

        # Native calls can run provider-side tools, and control-plane calls create paid endpoints.
        native = """SELECT ai_provider_call('{"model":"m","messages":[]}'%s);"""
        assert attempts(native % "")[0] == 1
        assert attempts(native % ", retry_count := 1")[0] == 2
        control = {"DUCKDB_AI_CONTROL_PLANE_URL": url}
        provision = f"""CREATE EXTERNAL MODEL m WITH (provider = openai_compatible, model = 'm', location = '{url}/v1');
            SELECT * FROM ai_provision_endpoint('m', dry_run := false, max_hourly_cost_usd := 1);"""
        result = attempts(provision, env=control)
        assert result[0] == 1, result

        # A failing log collector does not add attempts.
        logged = f"SET duckdb_ai_log_endpoint='{url}/log'; SET duckdb_ai_log_strict=true;" + "SELECT ai_complete('x');"
        attempts("SET duckdb_ai_retry_count=-1;" + logged, failures=0)
        assert Handler.paths.count("/log") == 1

        # A query request limit still counts every attempt.
        assert attempts("SET duckdb_ai_max_requests_per_query = 2;" + call)[0] == 2
    finally:
        server.shutdown()
    print("retry defaults smoke passed")


if __name__ == "__main__":
    run(ROOT / "build/release/duckdb")
