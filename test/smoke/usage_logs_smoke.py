#!/usr/bin/env python3
"""Usage logs that leave in the background, with a collector that is slow, hangs, fails or is not allowed."""

import argparse
import json
import os
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class Mock:
    """Answers model calls at /v1 and collects the usage logs that arrive at /logs, /hang and /broken."""

    def __init__(self):
        self.lock = threading.Lock()
        self.logs = []
        self.released = threading.Event()
        owner = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *_):
                pass

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                status = 200
                payload = {}
                if self.path.startswith("/v1"):
                    if body["messages"][-1]["content"] == "wait":
                        time.sleep(1)
                    payload = {"choices": [{"message": {"content": "ok"}, "finish_reason": "stop"}]}
                else:
                    with owner.lock:
                        owner.logs.append(body)
                    if self.path == "/hang":
                        owner.released.wait()
                    status = 500 if self.path == "/broken" else 200
                    time.sleep(0.02)
                data = json.dumps(payload).encode()
                try:
                    self.send_response(status)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                except OSError:
                    pass  # DuckDB stopped waiting.

        class Server(ThreadingHTTPServer):
            request_queue_size = 128
            daemon_threads = True

            def handle_error(self, *_):
                pass

        self.server = Server(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.server.server_port}"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()


def run(duckdb):
    mock = Mock()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_"))}
    env.update(OPENAI_BASE_URL=mock.url + "/v1", OPENAI_API_KEY="mock", DUCKDB_AGENT_MODE="0")

    def query(endpoint, sql):
        """Runs a script like a scheduled job does: the process ends right after the last statement."""
        mock.logs.clear()
        start = time.monotonic()
        shell = subprocess.run(
            [str(duckdb), "-init", os.devnull, "-batch", "-bail", "-csv", "-noheader"],
            env=env,
            input=f"SET duckdb_ai_provider = 'openai'; SET duckdb_ai_log_endpoint = '{endpoint}';" + sql,
            text=True,
            capture_output=True,
            timeout=120,
            check=False,
        )
        assert shell.returncode == 0, shell.stderr
        return shell.stdout.split(), time.monotonic() - start

    try:
        result, _ = query(mock.url + "/logs", "SELECT count(ai_complete('question ' || i)) FROM range(200) t(i);")
        assert result == ["200"] and len(mock.logs) == 200, (result, len(mock.logs))
        assert all(log["event"] == "ai_completion" and log["status"] == "ok" for log in mock.logs), mock.logs[0]

        # The process ends long before the timeout of the request.
        result, elapsed = query(
            mock.url + "/hang",
            "SET duckdb_ai_timeout_seconds = 90; SELECT count(ai_complete('question ' || i)) FROM range(20) t(i);",
        )
        assert result == ["20"] and mock.logs and elapsed < 45, (result, len(mock.logs), elapsed)

        # A lost log does not fail the query, and the summary counts it.
        dropped = """SELECT ai_complete('wait', log_sample_rate := 0);
            SELECT max(queued_log_events), max(dropped_log_events) FROM ai_usage_summary();"""
        calls = "SELECT count(ai_complete('question ' || i)) FROM range(5) t(i);"
        result, _ = query(mock.url + "/broken", calls + dropped)
        assert result == ["5", "ok", "0,5"] and len(mock.logs) == 5, (result, len(mock.logs))
        result, _ = query("http://collector.invalid", "SET duckdb_ai_allowed_hosts = '127.0.0.1';" + calls + dropped)
        assert result == ["5", "ok", "0,5"], result
    finally:
        mock.released.set()
        mock.server.shutdown()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    run(parser.parse_args().duckdb)
    print("Usage log smoke passed")
