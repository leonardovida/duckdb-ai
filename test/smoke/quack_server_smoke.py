#!/usr/bin/env python3
"""Run AI functions on a Quack server and check that remote clients cannot redirect its credentials."""

import argparse
import json
import os
import socket
import subprocess
import threading
import time
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

# Keep the DuckDB CLI on its default box output when a coding agent runs these tests.
os.environ["DUCKDB_AGENT_MODE"] = "0"

ROOT = Path(__file__).resolve().parents[2]
TOKEN = "quack-smoke-token"
OWNER_KEY = "owner-key"
TENANTS = {name: f"token-of-{name}-0123456789" for name in ("acme", "globex", "owner")}
CREDENTIAL_ERROR = "is not the origin the API key from the duckdb_ai secret is configured for"


class MockProvider:
    """OpenAI-compatible chat endpoint that records the Authorization header of every request."""

    def __init__(self):
        self.authorizations = []
        outer = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def do_POST(self):
                self.rfile.read(int(self.headers["Content-Length"]))
                outer.authorizations.append(self.headers.get("Authorization"))
                payload = json.dumps(
                    {
                        "choices": [{"message": {"content": "served remotely"}, "finish_reason": "stop"}],
                        "usage": {"prompt_tokens": 1, "completion_tokens": 1, "total_tokens": 2},
                    }
                ).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def hermetic_env(**extra):
    env = {
        key: value
        for key, value in os.environ.items()
        if not key.startswith("DUCKDB_AI_") and not key.endswith("_API_KEY") and key not in ("AI_AGENT", "CLAUDECODE")
    }
    env.update(extra)
    return env


def wait_for_port(port, server):
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        if server.poll() is not None:
            raise AssertionError("Quack server exited early:\n" + server.stderr.read())
        try:
            with socket.create_connection(("localhost", port), timeout=0.5):
                return
        except OSError:
            time.sleep(0.2)
    raise AssertionError("Quack server did not start listening")


def run_sql(duckdb, sql, env):
    return subprocess.run(
        [str(duckdb), "-batch", "-bail", "-json", "-init", os.devnull],
        input=sql,
        text=True,
        capture_output=True,
        env=env,
        timeout=60,
    )


def last_result(stdout):
    """Decode the result of the final statement; earlier statements print their own JSON."""
    decoder = json.JSONDecoder()
    text = stdout.strip()
    position = 0
    result = None
    while position < len(text):
        result, position = decoder.raw_decode(text, position)
        while position < len(text) and text[position].isspace():
            position += 1
    return result


@contextmanager
def quack_server(duckdb, provider, setup=""):
    """Starts a server that is the only one to know the provider key. Yields a function that runs SQL as a client."""
    quack_port = free_port()
    server_script = f"""
        INSTALL httpfs;
        LOAD httpfs;
        INSTALL quack;
        LOAD quack;
        CREATE SECRET owner (TYPE duckdb_ai, AI_PROVIDER 'openai', API_KEY '{OWNER_KEY}',
            BASE_URL 'http://127.0.0.1:{provider.port}/v1');
        {setup}
        CALL quack_serve('quack:localhost:{quack_port}', token = '{TOKEN}');
    """
    server = subprocess.Popen(
        [str(duckdb), "-batch", "-bail", "-init", os.devnull, "-cmd", server_script],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=hermetic_env(),
    )
    client_env = hermetic_env()

    def client(statement, token=TOKEN, connect=True):
        # The server step installed httpfs; Quack's HTTP client and crypto come from it.
        attach = f"LOAD httpfs; ATTACH 'quack:localhost:{quack_port}' AS srv (TOKEN '{token}');"
        return run_sql(duckdb, attach + ("CONNECT srv;" if connect else "") + statement, client_env)

    try:
        # The CLI keeps serving while it waits for more input on stdin.
        wait_for_port(quack_port, server)
        yield client
    finally:
        server.stdin.close()
        try:
            server.wait(timeout=30)
        except subprocess.TimeoutExpired:
            server.kill()


def check_quack(duckdb):
    provider = MockProvider()
    try:
        with quack_server(duckdb, provider) as client:
            # The call runs on the server with the server's secret; the client holds no key.
            result = client(
                "SELECT ai_complete('hello', provider := 'openai', model := 'mock-model', cache := false, retry_count := 0) AS r;"
            )
            assert result.returncode == 0, result.stderr
            assert last_result(result.stdout) == [{"r": "served remotely"}], result.stdout
            assert provider.authorizations == [f"Bearer {OWNER_KEY}"], provider.authorizations

            # A client cannot send the server's key to a host it chooses, even after widening its own allowlist.
            provider.authorizations.clear()
            result = client(
                "SET duckdb_ai_allowed_hosts = '*';"
                f"SELECT ai_complete('hello', provider := 'openai', model := 'mock-model', base_url := 'http://localhost:{provider.port}/v1',"
                " cache := false, retry_count := 0);"
            )
            assert result.returncode != 0 and CREDENTIAL_ERROR in result.stderr, (
                result.returncode,
                result.stdout,
                result.stderr,
            )
            assert provider.authorizations == [], provider.authorizations
    finally:
        provider.close()
    return 2


def check_tenants(duckdb):
    """Each token has its tenant, and a client cannot leave it."""
    setup = "SET GLOBAL duckdb_ai_provider = 'openai'; SET GLOBAL duckdb_ai_model = 'mock-model';"
    setup += "CREATE TABLE docs AS SELECT i AS id, 'row ' || i AS body FROM range(3) t(i);"
    for name, token in TENANTS.items():
        setup += f"CALL ai_set_tenant_token({'NULL' if name == 'owner' else repr(name)}, '{token}');"
    setup += """
        SET GLOBAL quack_authentication_function = 'system.main.ai_quack_login';
        SET GLOBAL quack_authorization_function = 'system.main.ai_quack_query';
        SET GLOBAL lock_configuration = true;
    """
    provider = MockProvider()
    try:
        with quack_server(duckdb, provider, setup) as client:

            def rows(sql, name, connect=True):
                result = client(sql, TENANTS[name], connect)
                assert result.returncode == 0, result.stderr
                return last_result(result.stdout)

            def fails(message, sql, token):
                result = client(sql, token)
                assert result.returncode != 0 and message in result.stderr, (sql, result.stdout, result.stderr)

            # The first query of a session gets its own rows, with CONNECT and without.
            assert rows("SELECT 42 AS n;", "acme") == [{"n": 42}]
            assert rows("FROM srv.query('SELECT 42 AS n');", "acme", connect=False) == [{"n": 42}]
            assert rows("SELECT count(*) AS n FROM srv.docs;", "acme", connect=False) == [{"n": 3}]
            assert rows("SELECT getvariable('ai_tenant') AS t;", "globex") == [{"t": "globex"}]

            assert rows("SELECT ai_complete('hello') AS r;", "acme") == [{"r": "served remotely"}]
            rows("SELECT ai_complete(body) FROM srv.docs;", "globex", connect=False)
            usage = "SELECT tenant, count(*)::INTEGER AS n FROM ai_usage() GROUP BY ALL ORDER BY ALL;"
            assert rows(usage, "acme") == [{"tenant": "acme", "n": 1}]
            assert rows(usage, "owner") == [{"tenant": "acme", "n": 1}, {"tenant": "globex", "n": 3}]

            provider.authorizations.clear()
            for sql in (
                "SELECT ai_complete('x', tenant := 'globex');",
                "SET duckdb_ai_tenant = 'globex'; SELECT ai_complete('x');",
                "PRAGMA ai_lock_tenant('globex');",
                "RESET VARIABLE ai_tenant; SELECT ai_complete('x', tenant := 'globex');",
                "SET GLOBAL quack_authorization_function = 'quack_nop_authorization';",
                "FROM ai_clear_usage();",
            ):
                fails("", sql, TENANTS["acme"])
            assert provider.authorizations == [], provider.authorizations

            # A job goes on after its client has left. Only its own team and the owner see it.
            job = "FROM ai_enrich('docs', key := 'id', input := 'body', target := 'out', task := 'summarize', {});"
            assert rows(job.format("background := true"), "acme")[0]["status"] == "running"
            jobs = "SELECT tenant, status, succeeded FROM ai_enrich_jobs();"
            expected = [{"tenant": "acme", "status": "done", "succeeded": 3}]
            deadline = time.monotonic() + 20
            while rows(jobs, "acme") != expected:
                assert time.monotonic() < deadline, rows(jobs, "acme")
                time.sleep(0.1)
            assert rows(jobs, "owner") == expected
            assert not rows(jobs, "globex")
            assert rows("SELECT count(value)::INTEGER AS n FROM srv.out;", "acme", connect=False) == [{"n": 3}]

            # An answer is read with statements of their own, here from another client.
            chat = rows("FROM ai_chat_start([{role: 'user', content: 'hello'}]);", "acme")[0]["chat_id"]
            read = f"SELECT text, finished FROM ai_chat_read('{chat}');"
            while not (answer := rows(read, "acme"))[0]["finished"]:
                pass
            assert answer == [{"text": "served remotely", "finished": True}], answer
            fails("no answer with this chat_id", read, TENANTS["globex"])

            # The token that every server prints is no way in, because a client can start a server too.
            for token in (TOKEN, "token-of-acme"):
                fails("Authentication failed", "SELECT 1;", token)
            rows("CALL ai_set_tenant_token('acme', NULL);", "owner")
            fails("Authentication failed", "SELECT 1;", TENANTS["acme"])
    finally:
        provider.close()
    return 7


def check_local_guards(duckdb):
    provider = MockProvider()
    base_url = f"http://127.0.0.1:{provider.port}/v1"
    # Persistent secrets in the home directory would be read after file access is disabled.
    secret = (
        "SET allow_persistent_secrets = false;"
        f"CREATE SECRET owner (TYPE duckdb_ai, AI_PROVIDER 'openai', API_KEY '{OWNER_KEY}', BASE_URL '{base_url}');"
    )
    call = "SELECT ai_complete('hello', provider := 'openai', model := 'mock-model', cache := false, retry_count := 0) AS r;"
    try:
        # A locked-down instance reaches a provider only through allowed_directories.
        result = run_sql(
            duckdb,
            secret + f"SET allowed_directories = ['{base_url}/']; SET enable_external_access = false;" + call,
            hermetic_env(),
        )
        assert result.returncode == 0, result.stderr
        assert last_result(result.stdout) == [{"r": "served remotely"}], result.stdout

        provider.authorizations.clear()
        result = run_sql(duckdb, secret + "SET enable_external_access = false;" + call, hermetic_env())
        assert result.returncode != 0 and "enable_external_access is false" in result.stderr, result.stderr
        assert provider.authorizations == [], provider.authorizations

        # A session cannot widen the DUCKDB_AI_ALLOWED_HOSTS environment variable.
        result = run_sql(
            duckdb,
            "SET duckdb_ai_allowed_hosts = '*';"
            f"SELECT ai_complete('hello', provider := 'ollama', model := 'm', base_url := 'http://localhost:{provider.port}',"
            " cache := false, retry_count := 0);",
            hermetic_env(DUCKDB_AI_ALLOWED_HOSTS="127.0.0.1"),
        )
        assert result.returncode != 0, result.stdout
        assert "not allowed by the DUCKDB_AI_ALLOWED_HOSTS environment variable" in result.stderr, result.stderr
        assert provider.authorizations == [], provider.authorizations
    finally:
        provider.close()
    return 3


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    args = parser.parse_args()
    checks = check_local_guards(args.duckdb)
    checks += check_quack(args.duckdb)
    checks += check_tenants(args.duckdb)
    print(f"Quack server smoke passed ({checks} checks)")


if __name__ == "__main__":
    main()
