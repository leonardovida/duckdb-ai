#!/usr/bin/env python3
"""Provider rules that a call must respect: unusable answers, embedding batch limits and transfer settings."""

import argparse
import gzip
import json
import os
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LIMITS = {"dashscope": 10, "cohere": 96, "gemini": 100, "cloudflare": 100, "openai": 512}


class Mock:
    def __init__(self):
        self.reply = None
        self.batch_limit = None
        self.requests = []
        self.paths = []
        owner = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *_):
                pass

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                owner.requests.append((body, dict(self.headers)))
                owner.paths.append(self.path)
                status, payload = 200, owner.reply
                if self.path.endswith("/embeddings"):
                    texts = body["input"] if isinstance(body["input"], list) else [body["input"]]
                    status, payload = owner.embed(texts)
                data = payload if isinstance(payload, bytes) else json.dumps(payload).encode()
                self.send_response(status)
                if "gzip" in self.headers.get("Accept-Encoding", ""):
                    data = gzip.compress(data)
                    self.send_header("Content-Encoding", "gzip")
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.server.server_port}/v1"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def embed(self, texts):
        if self.batch_limit and len(texts) > self.batch_limit[0]:
            return self.batch_limit[1], {"error": {"message": self.batch_limit[2]}}
        return 200, {"data": [{"index": i, "embedding": [float(text), 1.0]} for i, text in enumerate(texts)]}


def main(duckdb):
    mock = Mock()

    def run(sql, provider, base_url=mock.url):
        mock.requests.clear()
        mock.paths.clear()
        env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", provider.upper()))}
        env.update(DUCKDB_AGENT_MODE="0")
        env.update({f"{provider.upper()}_API_KEY": "mock-key-1234", f"{provider.upper()}_BASE_URL": base_url})
        setup = f"SET duckdb_ai_provider = '{provider}'; SET duckdb_ai_retry_count = 0; SET duckdb_ai_use_builtin_model_prices = true;"
        result = subprocess.run(
            [str(duckdb), "-init", os.devnull, "-batch", "-bail", "-jsonlines"],
            input=setup + sql,
            env=env,
            text=True,
            capture_output=True,
            timeout=60,
            check=False,
        )
        assert result.returncode == 0, result.stderr
        return [json.loads(line) for line in result.stdout.splitlines()]

    def answer(provider, text, reason, **extra):
        if provider == "anthropic":
            content = [{"type": "text", "text": text}] if text else []
            usage = {"input_tokens": 7, "output_tokens": 3}
            mock.reply = {"content": content, "stop_reason": reason, "usage": usage, **extra}
        else:
            usage = {"prompt_tokens": 7, "completion_tokens": 3, "total_tokens": 10}
            message = {"content": text, **extra}
            mock.reply = {"choices": [{"message": message, "finish_reason": reason}], "usage": usage}
        query = "CREATE TABLE t AS SELECT ai_complete('hi', return_result := true) AS r;"
        return run(query + "SELECT r.value AS value, r.error AS error, total_tokens FROM t, ai_usage();", provider)[0]

    # Text from an answer that was declined, cut off or does not match the schema must never look like a result.
    for provider, reason, message in [
        ("anthropic", "refusal", "declined to answer (refusal)"),
        ("anthropic", "max_tokens", "max_tokens was reached"),
        ("anthropic", "model_context_window_exceeded", "context window is full"),
        ("anthropic", "schema_enforcement_failed", "does not match response_schema"),
        ("anthropic", "server_timeout", "stopped before the answer was complete (server_timeout)"),
        ("anthropic", "pause_turn", "stopped for a tool (pause_turn)"),
        ("anthropic", "tool_use", "stopped for a tool (tool_use)"),
        ("openai", "tool_calls", "stopped for a tool (tool_calls)"),
        ("openai", "content_filter", "declined to answer (content_filter)"),
        ("openai", "content_filter: SAFETY", "declined to answer (content_filter: SAFETY)"),
        ("openai", "sensitive", "declined to answer (sensitive)"),
        ("openai", "model_length", "context window is full"),
        ("openai", "error", "stopped before the answer was complete (error)"),
        ("openai", "insufficient_system_resource", "stopped before the answer was complete"),
        ("openai", "aborted", "stopped before the answer was complete"),
        ("openai", "network_error", "stopped before the answer was complete"),
        ("openai", "length", "max_tokens was reached"),
    ]:
        for text in ("The first half", "", None):
            row = answer(provider, text, reason)
            assert row["value"] is None and message in row["error"], (reason, text, row)
            # The provider charged for it.
            assert row["total_tokens"] == 10, (reason, text, row)
    for provider, reason in (("anthropic", "end_turn"), ("anthropic", "stop_sequence"), ("openai", "stop")):
        assert answer(provider, "Done", reason)["value"] == "Done", reason
        # A complete answer without text: null content, or no content blocks.
        row = answer(provider, None, reason)
        assert row == {"value": "", "error": None, "total_tokens": 10}, (reason, row)
    thinking = [{"type": "thinking", "thinking": "Nothing to say.", "signature": "s"}]
    assert answer("anthropic", None, "end_turn", content=thinking)["value"] == ""
    # vLLM reports a model that never ended its reasoning like this.
    row = answer("openai", None, "stop", reasoning="hmm")
    assert row["value"] is None and "contained only reasoning" in row["error"], row

    # Each provider's documented maximum number of texts per embedding request.
    embed = "SELECT count(*) AS n FROM (SELECT i, ai_embed(i::VARCHAR) AS v FROM range({}) t(i)) WHERE v[1] = i;"
    for provider, limit in LIMITS.items():
        rows = run(embed.format(limit + 5), provider)
        sizes = [len(b["input"]) if isinstance(b["input"], list) else 1 for b, _ in mock.requests]
        assert rows == [{"n": limit + 5}] and sorted(sizes) == [5, limit], (provider, rows, sizes)

    # A gateway with an unknown limit: the rejected request is split, but only when its size is the problem.
    for limit, status, message in [
        (10, 400, "Value error, batch size is invalid, it should not be larger than 10"),
        (30, 400, "BatchEmbedContentsRequest.requests: at most 30 requests can be in one batch"),
        (7, 422, "Too many inputs in request"),
    ]:
        mock.batch_limit = (limit, status, message)
        assert run(embed.format(64), "openai") == [{"n": 64}], message
    mock.batch_limit = (0, 429, "Too many tokens, please slow down")
    rows = run("CREATE TABLE t AS SELECT ai_embed(i::VARCHAR, on_error := 'null') AS v FROM range(64) t(i);", "openai")
    assert len(mock.requests) == 1, len(mock.requests)
    mock.batch_limit = None

    # A dated snapshot costs the same as its model. Cache reads have a price per model.
    usage = {"input_tokens": 0, "output_tokens": 0, "cache_read_input_tokens": 1000000}
    for model, cost in (
        ("claude-haiku-4-5-20251001", 0.1),
        ("claude-opus-5-6", 0.2),
        ("claude-opus-5-6-20261223", 0.2),
        ("claude-sonnet-5-6", 0.1),
    ):
        mock.reply = {"content": [{"type": "text", "text": "ok"}], "stop_reason": "end_turn", "usage": usage}
        query = f"CREATE TABLE t AS SELECT ai_complete('hi', model := '{model}');"
        row = run(query + "SELECT round(estimated_cost_usd, 6) AS cost FROM ai_usage();", "anthropic")[0]
        assert row["cost"] == cost, (model, row)

    # A page in another encoding is one failed row. It must not break the query, or ai_usage() afterwards.
    for page in ("<h1>Accès refusé</h1>".encode("latin-1"), bytes(range(128, 256)) * 40):
        mock.reply = page
        query = "CREATE TABLE t AS SELECT ai_complete('hi', return_result := true) AS r;"
        row = run(query + "SELECT r.error AS shown, error AS logged FROM t, ai_usage();", "openai")[0]
        assert "?" in row["shown"] and row["shown"] == row["logged"], row

    # Base URLs in the forms that the provider's own tools and documentation use. A query stays at the end.
    root = mock.url[: -len("/v1")]
    mock.reply = {
        "choices": [{"message": {"content": "ok"}, "finish_reason": "stop"}],
        "content": [{"type": "text", "text": "ok"}],
        "stop_reason": "end_turn",
        "message": {"content": "ok"},
        "done_reason": "stop",
        "data": [{"index": 0, "embedding": [2.0]}],
        "embeddings": [[2.0]],
    }
    deployment = "/openai/deployments/d"
    for provider, base_url, chat_path, embedding_path in [
        ("anthropic", "", "/v1/messages", None),
        ("anthropic", "/v1/", "/v1/messages", None),
        ("anthropic", "/anthropic", "/anthropic/v1/messages", None),
        ("anthropic", "/custom/messages", "/custom/messages", None),
        ("ollama", "", "/api/chat", "/api/embed"),
        ("ollama", "/api", "/api/chat", "/api/embed"),
        ("ollama", "/v1/", "/api/chat", "/api/embed"),
        ("ollama", "/proxy/api/chat", "/proxy/api/chat", "/proxy/api/embed"),
        ("azure", "", "/openai/v1/chat/completions", "/openai/v1/embeddings"),
        ("azure", "/openai/", "/openai/v1/chat/completions", "/openai/v1/embeddings"),
        ("azure", f"{deployment}/chat/completions?api-version=1", f"{deployment}/chat/completions?api-version=1", None),
        ("azure", f"{deployment}/embeddings?api-version=1", None, f"{deployment}/embeddings?api-version=1"),
        ("openai", "/v1?key=a/", "/v1/chat/completions?key=a/", "/v1/embeddings?key=a/"),
        ("openai", "/v1/chat/completions", "/v1/chat/completions", "/v1/embeddings"),
        ("openai", "/v1/embeddings/", "/v1/chat/completions", "/v1/embeddings"),
    ]:
        for query, path in (("ai_complete('hi')", chat_path), ("ai_embed('2')[1]::VARCHAR", embedding_path)):
            if path:
                rows = run(f"SELECT {query} AS r;", provider, root + base_url)
                assert rows[0]["r"] in ("ok", "2.0") and mock.paths == [path], (provider, base_url, rows, mock.paths)
    for provider, base_url, expected in [
        ("groq", "https://api.groq.com", "https://api.groq.com/openai/v1"),
        ("cerebras", "https://api.cerebras.ai/", "https://api.cerebras.ai/v1"),
        ("gemini", "https://generativelanguage.googleapis.com/v1beta", None),
        ("openai", "https://gateway.example.com", "https://gateway.example.com"),
        ("azure", "name.openai.azure.com", "https://name.openai.azure.com/openai/v1"),
        ("ollama", "192.168.1.5", "http://192.168.1.5:11434"),
        ("ollama", ":8000", "http://127.0.0.1:8000"),
        ("ollama", "0.0.0.0", "http://127.0.0.1:11434"),
        ("ollama", "::1", "http://[::1]:11434"),
        ("ollama", "[::]:8000", "http://[::1]:8000"),
    ]:
        row = run(f"SELECT ai_provider_base_url('{provider}') AS r;", provider, base_url)[0]
        assert row["r"] == (expected or base_url + "/openai"), (provider, base_url, row)

    # A large body is sent at once, instead of after a second of waiting for permission.
    mock.reply = {"choices": [{"message": {"content": "ok"}, "finish_reason": "stop"}]}
    assert run("SELECT ai_complete(repeat('a', 1500000)) AS r;", "openai") == [{"r": "ok"}]
    assert "Expect" not in mock.requests[0][1], mock.requests[0][1]
    print("Provider rules smoke passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    main(parser.parse_args().duckdb)
