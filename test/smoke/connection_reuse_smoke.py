#!/usr/bin/env python3
"""Parallel calls reuse their connections: one per request in flight, not one per call. A connection can also have a
number above 1,023, which is what a process with that many open files gets."""

import argparse
import os
import re
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
REPLY = b'{"choices":[{"message":{"content":"x"}}]}'


def allow_open_files(count):
    """Raises the limit of open files for this process and the ones it starts. On macOS it is 256."""
    import resource

    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if soft != resource.RLIM_INFINITY and soft < count:
        resource.setrlimit(
            resource.RLIMIT_NOFILE, (count if hard == resource.RLIM_INFINITY else min(count, hard), hard)
        )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    args = parser.parse_args()
    lock = threading.Lock()
    counts = {"connections": 0, "requests": 0}

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def setup(self):
            with lock:
                counts["connections"] += 1
            super().setup()

        def log_message(self, *_):
            pass

        def do_POST(self):
            self.rfile.read(int(self.headers["Content-Length"]))
            with lock:
                counts["requests"] += 1
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(REPLY)))
            self.end_headers()
            self.wfile.write(REPLY)

    class Server(ThreadingHTTPServer):
        request_queue_size = 64
        daemon_threads = True

    server = Server(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    env = {k: v for k, v in os.environ.items() if not k.startswith("DUCKDB_AI_")}

    def run(queries, port=server.server_port, **options):
        return subprocess.run(
            [str(args.duckdb), "-init", os.devnull, "-batch", "-bail", "-csv", "-noheader"],
            env={**env, "DUCKDB_AGENT_MODE": "0"},
            input=f"""SET duckdb_ai_provider='openai_compatible'; SET duckdb_ai_model='m';
                SET duckdb_ai_base_url='http://127.0.0.1:{port}/v1';
                SET duckdb_ai_max_concurrent_requests=8; {queries}""",
            text=True,
            capture_output=True,
            timeout=30,
            check=False,
            **options,
        )

    query = "SELECT count(ai_complete('p' || i)) FROM range(400) t(i);"
    result = run(f"{query} {query}")
    assert result.returncode == 0, result.stderr
    assert result.stdout.split() == ["400", "400"], result.stdout
    assert counts["requests"] == 800, counts
    # Seven workers and the threads that run the queries. A little room for a connection that is replaced.
    assert counts["connections"] <= 24, counts

    if os.name == "posix":
        allow_open_files(4096)
        held = [os.open(os.devnull, os.O_RDONLY) for _ in range(1100)]
        result = run(query, pass_fds=held)
        old_curl = re.search(r"too many open files.*The libcurl (\d+)\.(\d+)", result.stderr, re.DOTALL)
        if old_curl:
            # Apple's, in a build from source.
            assert tuple(map(int, old_curl.groups())) < (8, 11), result.stderr
        else:
            assert result.stdout.split() == ["400"], result.stderr
            # The number of files is not the reason when a server is down.
            result = run("SELECT ai_complete('Hi', retry_count := 0)", port=9, pass_fds=held)
            assert "connect to server" in result.stderr, result.stderr
    server.shutdown()


if __name__ == "__main__":
    main()
