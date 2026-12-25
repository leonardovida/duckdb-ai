#!/usr/bin/env python3
"""Errors and diagnostics must be readable text that says what to do next, and never expose a key."""

import json
import os
import socket
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SECRET_KEY = "smoke-secret-value"
PROVIDER_PREFIXES = ("OPENAI", "OLLAMA", "HF_", "HUGGING", "DUCKDB_AI", "ANTHROPIC", "CLAUDE", "AWS_", "BEDROCK")


class Handler(BaseHTTPRequestHandler):
    requests = []
    status = 200
    body = None
    location = None

    def do_POST(self):
        payload = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        Handler.requests.append((self.path, self.headers.get("Authorization"), payload))
        if self.path.endswith("/embeddings"):
            body = {"data": [{"index": 0, "embedding": [1.0, 0.0]}], "usage": {}}
        else:
            body = {"choices": [{"message": {"content": "ok"}, "finish_reason": "stop"}], "usage": {}}
        encoded = (json.dumps(body) if Handler.body is None else Handler.body).encode()
        self.send_response(Handler.status)
        if Handler.location:
            self.send_header("Location", Handler.location)
        self.send_header("Content-Length", str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)

    def log_message(self, *_):
        pass


def query(duckdb, sql, env=None, ok=True):
    clean = {key: value for key, value in os.environ.items() if not key.startswith(PROVIDER_PREFIXES)}
    result = subprocess.run(
        [str(duckdb), "-batch", "-bail", "-json", "-init", os.devnull],
        input=sql,
        text=True,
        capture_output=True,
        env={**clean, "DUCKDB_AGENT_MODE": "0", **(env or {})},
        timeout=30,
        check=False,
    )
    output = result.stdout + result.stderr
    assert (result.returncode == 0) == ok, output
    assert SECRET_KEY not in output, "a key reached the output"
    return (
        json.loads(result.stdout[result.stdout.rindex("\n[") + 1 if "\n[" in result.stdout else 0 :]) if ok else output
    )


def closed_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def expect(text, *parts):
    for part in parts:
        assert part in text, f"missing {part!r} in:\n{text}"


def check_errors(duckdb, url):
    dead = f"127.0.0.1:{closed_port()}"
    # Ollama's own variable format has no scheme.
    text = query(duckdb, "SELECT ai_complete('hi');", {"OLLAMA_HOST": dead}, ok=False)
    expect(text, "AI provider request failed", f"http://{dead}", "ollama pull llama3.2", "default provider")
    text = query(duckdb, "SELECT ai_complete('hi', provider := 'openai');", ok=False)
    expect(text, "requires an API key", "OPENAI_API_KEY", "CREATE SECRET (TYPE duckdb_ai", "'ollama'")
    text = query(duckdb, "SELECT ai_complete('hi', provider := 'openai_compatible');", ok=False)
    expect(text, "requires a base URL", "base_url := 'http://localhost:8000/v1'", "OPENAI_COMPATIBLE_BASE_URL")
    text = query(duckdb, "SELECT ai_complete('hi', provider := 'antropic');", ok=False)
    expect(text, 'Unsupported AI provider "antropic"', "Did you mean", '"anthropic"', "openai_compatible")
    text = query(duckdb, "SELECT ai_complete('hi');", {"DUCKDB_AI_PROVIDER": "opnai"}, ok=False)
    expect(text, 'Unsupported AI provider "opnai"', '"openai"')
    text = query(duckdb, "SELECT ai_classify('hi', ['a', 'b'], instruction := 'x');", ok=False)
    expect(text, 'Unsupported AI option "instruction" for ai_classify', 'Did you mean: "instructions"')
    text = query(duckdb, "SELECT ai_build_classifier('hi', ['a', 'b'], quality_treshold := 0.5);", ok=False)
    expect(
        text, 'Unsupported AI option "quality_treshold" for ai_build_classifier.', 'Did you mean: "quality_threshold"'
    )
    text = query(duckdb, "SELECT ai_classify_optimized('hi', '{}', fallback_profil := 'x');", ok=False)
    expect(text, 'option "fallback_profil" for ai_classify_optimized.', 'Did you mean: "fallback_profile"')
    text = query(duckdb, "SELECT ai_embed('hi', temperature := 0);", ok=False)
    expect(text, 'Unsupported AI option "temperature" for ai_embed')
    assert "system_prompt" not in text, text
    query(duckdb, "SET duckdb_ai_retry_count = -5; SELECT ai_complete('hi');", ok=False)
    text = query(duckdb, "FROM ai_provision_endpoint('x', dry_run := NULL);", ok=False)
    expect(text, "dry_run", "must not be NULL")

    setup = f"SET duckdb_ai_provider = 'openai_compatible'; SET duckdb_ai_base_url = '{url}/v1';"
    Handler.status, Handler.body = 400, json.dumps({"error": {"message": "bad " + "x" * 100000}})
    rows = query(
        duckdb,
        setup + "SELECT ai_try_complete('a').error a, ai_classify_result('a', ['x', 'y']).error b,"
        " ai_complete('a', return_result := true).error c, ai_try_complete('a', secret := 'nope').error d;",
    )
    for name in "abc":
        assert rows[0][name].startswith('AI provider "openai_compatible"'), rows[0][name][:200]
        assert len(rows[0][name]) < 5000, "an error quoted the whole provider reply"
    expect(rows[0]["d"], 'AI secret "nope" was not found, and no external model has this name', "ai_models()")
    Handler.status, Handler.body = 401, '{"error":{"message":"no"}}'
    expect(query(duckdb, setup + "SELECT ai_complete('a');", ok=False), "Check the API key", "none was sent")

    # LM Studio only has formats with a schema.
    message = "'response_format.type' must be 'json_schema' or 'text'"
    Handler.status, Handler.body = 400, json.dumps({"error": message})
    text = query(duckdb, setup + "SELECT ai_complete_json('a');", ok=False)
    expect(text, message, """Pass a response_schema, such as '{"type": "object"}'.""")
    # Some of Alibaba's models think by default.
    message = "Json mode response is not supported when enable_thinking is true"
    Handler.body = json.dumps({"error": {"message": message}})
    text = query(duckdb, setup + "SELECT ai_score('a', 'b');", ok=False)
    expect(text, message, """Turn thinking off: request_options := '{"enable_thinking": false}'.""")

    # Ollama passes on errors of llama-server, whose advice does not fit Ollama.
    size = "request (5032 tokens) exceeds the available context size (4096 tokens), try increasing it"
    for call, status, message, hint in (
        (
            "ai_complete('a')",
            400,
            size,
            '''or pass request_options := '{"options":{"num_ctx":16384}}' to ai_complete or ai_agg.''',
        ),
        (
            "ai_agg('a', 'b')",
            400,
            size.replace("5032", "18257"),
            '''"num_ctx":32768}}' to ai_complete or ai_agg. A larger context needs more memory. '''
            "ai_agg can also split the text: max_context_chars := 12000.",
        ),
        ("ai_decide('a', {late: 'is it late?'})", 400, size, "OLLAMA_CONTEXT_LENGTH=16384, or shorten the input."),
        (
            "ai_embed('a', model := 'llama3.2')",
            501,
            "This server does not support embeddings. Start it with `--embeddings`",
            'This is not an embedding model. Use one such as nomic-embed-text, after "ollama pull nomic-embed-text"',
        ),
        (
            "ai_decide('a', {late: 'is it late?'}, model := 'llama3.2')",
            400,
            'model "llama3.2" is not a llama.cpp decision model',
            'Use a decision model such as nimble, after "ollama pull nimble"',
        ),
    ):
        Handler.status, Handler.body = status, json.dumps({"error": message})
        text = query(duckdb, f"SELECT {call};", {"OLLAMA_HOST": url}, ok=False)
        expect(text, f"HTTP {status}: {message}", hint)

    # Other databases take the model before the text.
    message = 'model "Is it late?" not found'
    Handler.status, Handler.body = 404, json.dumps({"error": message})
    text = query(duckdb, "SELECT ai_complete('llama3.2', 'Is it late?');", {"OLLAMA_HOST": url}, ok=False)
    expect(text, message, "The text comes first and the model second, as in ai_complete(text, model).")

    # A wrong base_url often leads to a web page or a redirect.
    calls = (
        "ai_complete('a')",
        "ai_embed('a', model := 'm')",
        "ai_filter('a', 'b')",
        """ai_provider_call('{"model":"m","messages":[]}')""",
    )
    for call in calls:
        Handler.status, Handler.body = 200, "<!DOCTYPE html><title>Sign in</title>"
        text = query(duckdb, setup + f"SELECT {call};", ok=False)
        expect(text, "did not return JSON: <!DOCTYPE html>", f"Check base_url. The request went to {url}.")
        Handler.body = ""
        expect(query(duckdb, setup + f"SELECT {call};", ok=False), "returned an empty reply", "Check base_url")
        Handler.status, Handler.location = 301, "https://api.example.com/v1/x?token=abc"
        text = query(duckdb, setup + f"SELECT {call};", ok=False)
        expect(text, "HTTP 301", "It redirects to https://api.example.com/v1/x.", "Set base_url")
        Handler.location = None
    secret = (
        f"CREATE SECRET (TYPE duckdb_ai, AI_PROVIDER 'openai', API_KEY '{SECRET_KEY}', MODEL 'm', BASE_URL '{url}');"
    )
    Handler.location = f"https://user:password@api.example.com/{SECRET_KEY}/x"
    text = query(duckdb, secret + "SELECT ai_complete('a', provider := 'openai');", ok=False)
    expect(text, "It redirects to https://api.example.com/[redacted]/x.")
    Handler.status, Handler.body, Handler.location = 200, None, None


def check_behavior(duckdb, url):
    setup = f"""
        CREATE TEMPORARY SECRET k (TYPE duckdb_ai, AI_PROVIDER 'openai_compatible', API_KEY '{SECRET_KEY}', BASE_URL '{url}/v1');
        CREATE EXTERNAL MODEL prof WITH (provider = openai_compatible, model = 'profile-model', location = '{url}/v1', credential = k);
    """
    # A positional model is an explicit choice, so a profile must not replace it.
    schema = "{'type': 'object', 'properties': {'a': {'type': 'string'}}}"
    for call in (
        f"FROM ai_complete_record('hi', {schema}, 'explicit-model', profile := 'prof', on_error := 'null')",
        "SELECT ai_agg(x, 'sum', 'explicit-model', profile := 'prof') FROM (VALUES ('a')) t(x)",
        "SELECT ai_complete('hi', 'explicit-model', profile := 'prof')",
    ):
        Handler.requests.clear()
        query(duckdb, setup + call + ";")
        assert [request[2]["model"] for request in Handler.requests] == ["explicit-model"], call

    # The mock reply is not SQL, so only the request matters here.
    Handler.requests.clear()
    query(duckdb, setup + "FROM ai_query_data('q', 'schema', 'explicit-model', profile := 'prof');", ok=False)
    assert {request[2]["model"] for request in Handler.requests} == {"explicit-model"}, Handler.requests

    generic = {"DUCKDB_AI_API_KEY": "generic", "DUCKDB_AI_MODEL": "generic-model"}
    # Generic variables are fallbacks: a provider's own variable always wins.
    Handler.requests.clear()
    query(
        duckdb,
        "SELECT ai_complete('hi', provider := 'huggingface');",
        {**generic, "HF_TOKEN": "specific", "HF_MODEL": "hf-model", "HUGGINGFACE_BASE_URL": f"{url}/v1"},
    )
    assert Handler.requests[0][1] == "Bearer specific" and Handler.requests[0][2]["model"] == "hf-model"
    # A chat model variable does not have to break embeddings.
    Handler.requests.clear()
    query(
        duckdb,
        "SELECT ai_embed('hi', provider := 'openai');",
        {
            "OPENAI_API_KEY": "k",
            "OPENAI_BASE_URL": f"{url}/v1",
            "OPENAI_MODEL": "chat",
            "OPENAI_EMBEDDING_MODEL": "vec",
        },
    )
    assert Handler.requests[0][2]["model"] == "vec", Handler.requests

    session = f"SET duckdb_ai_provider = 'openai_compatible'; SET duckdb_ai_base_url = '{url}/v1';"
    # Limits and log counts are characters, not UTF-8 bytes.
    Handler.requests.clear()
    query(duckdb, session + "SELECT ai_agg(x, 'sum', max_context_chars := 5) FROM (VALUES ('ééééé')) t(x);")
    assert len(Handler.requests) == 1
    Handler.requests.clear()
    query(
        duckdb,
        session
        + f"SET duckdb_ai_log_endpoint = '{url}/log'; SET duckdb_ai_log_strict = true; SELECT ai_complete('ééé');",
    )
    assert [r[2]["prompt_chars"] for r in Handler.requests if r[0] == "/log"] == [3]
    # A blocked host is recorded for embeddings as it is for completions.
    rows = query(
        duckdb,
        session + "SET duckdb_ai_allowed_hosts = 'example.com';"
        "CREATE TABLE r AS SELECT ai_embed(x, on_error := 'null') v FROM (VALUES ('a'), ('b')) t(x);"
        "SELECT count(*) n FROM ai_usage() WHERE status = 'error' AND contains(error, 'not allowed');",
    )
    assert rows == [{"n": 2}], rows
    query(duckdb, session + "SELECT ai_classify('ok', ['ok', 'no'], instructions := NULL);")

    # The session's response format is for functions whose prompt decides what the answer looks like.
    calls = {
        "ai_complete('ok')": True,
        "ai_classify('ok', ['ok', 'no'])": False,
        "ai_summarize('ok')": False,
        "(SELECT ai_agg(x, 'sum') FROM (VALUES ('a')) t(x))": True,
        "(SELECT ai_summarize_agg(x) FROM (VALUES ('a')) t(x))": False,
        "count(*) FROM ai_chat_stream([{'role': 'user', 'content': 'ok'}])": True,
        "count(*) FROM ai_chat_read(getvariable('chat'))": True,
    }
    start = "SET VARIABLE chat = (SELECT chat_id FROM ai_chat_start([{'role': 'user', 'content': 'ok'}]));"
    for setting in ("response_format = 'json_object'", "response_schema = '{\"type\": \"object\"}'"):
        for call, expected in calls.items():
            Handler.requests.clear()
            before = start if "chat_read" in call else ""
            query(duckdb, session + f"SET duckdb_ai_{setting}; {before} SELECT {call};")
            assert ["response_format" in r[2] for r in Handler.requests] == [expected], (call, Handler.requests)


def check_config(duckdb, url):
    Handler.requests.clear()
    rows = {row["family"]: row for row in query(duckdb, "FROM ai_config();")}
    assert list(rows) == ["completion", "task", "aggregate", "sql_assistant", "embedding", "decision"], rows
    assert rows["completion"]["provider"] == "ollama" and rows["completion"]["ready"], rows
    assert rows["completion"]["api_key"] == "not needed" and rows["embedding"]["model"] == "nomic-embed-text", rows
    rows = {row["family"]: row for row in query(duckdb, "FROM ai_config(provider := 'anthropic');")}
    assert rows["completion"]["api_key"] == "missing" and not rows["completion"]["ready"], rows
    expect(rows["completion"]["problem"], "ANTHROPIC_API_KEY")
    expect(rows["embedding"]["problem"], "does not have a configured embedding endpoint")
    rows = query(
        duckdb,
        f"CREATE SECRET (TYPE duckdb_ai, AI_PROVIDER 'openai', API_KEY '{SECRET_KEY}', MODEL 'm', BASE_URL '{url}');"
        "SET duckdb_ai_embedding_model = 'e'; SELECT family, ready, model, api_key FROM ai_config(provider := 'openai')"
        " WHERE family IN ('completion', 'embedding') ORDER BY family;",
    )
    assert rows == [
        {"family": "completion", "ready": True, "model": "m", "api_key": "secret"},
        {"family": "embedding", "ready": True, "model": "e", "api_key": "secret"},
    ], rows
    # Without a provider in the call or the session, the secret of the default provider applies.
    columns = "provider, model, base_url, api_key, problem"
    for provider, environment in {"openai": {"DUCKDB_AI_PROVIDER": "openai"}, "ollama": {}}.items():
        secret = f"CREATE SECRET (TYPE duckdb_ai, AI_PROVIDER '{provider}', API_KEY '{SECRET_KEY}', MODEL 'm', BASE_URL '{url}');"
        rows = query(duckdb, f"{secret} SELECT {columns} FROM ai_config() LIMIT 1;", environment)
        assert rows == [
            {"provider": provider, "model": "m", "base_url": url, "api_key": "secret", "problem": None}
        ], rows
    # An external model without a credential does too, unless it names another server.
    model = "CREATE EXTERNAL MODEL prof WITH (provider = 'openai', model = 'p'"
    for location, session, key in (
        ("", "", "secret"),
        ("", f"SET duckdb_ai_base_url = '{url}/other';", "secret"),
        (f", location = '{url}/other'", "", "secret"),
        (", location = 'https://other.example/v1'", "", "missing"),
    ):
        rows = query(
            duckdb,
            f"CREATE SECRET (TYPE duckdb_ai, AI_PROVIDER 'openai', API_KEY '{SECRET_KEY}', MODEL 'm', BASE_URL '{url}');"
            f"{model}{location}); {session} SELECT model, api_key FROM ai_config(profile := 'prof') LIMIT 1;",
        )
        assert rows == [{"model": "p", "api_key": key}], (location, session, rows)
    # A malformed base URL can hold credentials, which must not be shown.
    rows = query(
        duckdb,
        "SELECT base_url, ready, problem FROM ai_config(provider := 'openai') LIMIT 1;",
        {"OPENAI_API_KEY": "k", "OPENAI_BASE_URL": f"http://u:{SECRET_KEY}@localhost:9/v1?key={SECRET_KEY}"},
    )
    assert rows[0]["base_url"] == "http://localhost:9/v1" and not rows[0]["ready"], rows
    expect(rows[0]["problem"], "must not include credentials")
    rows = query(duckdb, "SELECT problem FROM ai_config(provider := 'nope') LIMIT 1;")
    expect(rows[0]["problem"], "Unsupported AI provider")
    assert not Handler.requests, "ai_config() must not contact a provider"


def run(duckdb):
    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f"http://127.0.0.1:{server.server_port}"
    try:
        check_errors(duckdb, url)
        check_behavior(duckdb, url)
        check_config(duckdb, url)
    finally:
        server.shutdown()
    print("error message smoke passed")


if __name__ == "__main__":
    run(ROOT / "build/release/duckdb")
