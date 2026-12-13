#!/usr/bin/env python3
"""Exercise the examples readers copy first. All provider requests stay on loopback."""

import argparse
import json
import os
import re
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def blocks(name):
    # The test shell already contains ai. Never install a package from a docs test.
    sql = re.findall(r"```sql\n(.*?)```", (ROOT / name).read_text(), re.S)
    return [s.replace("INSTALL ai FROM community;", "") for s in sql]


def run(duckdb):
    calls = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            calls.append(self.path)
            if self.path == "/v1/systemone":
                assert body["model"] == "nimble"
                probability = 0.98 if "refund" in body["state"] else 0.02
                result = {"answers": {"q0": {"type": "noul", "noul": probability}}}
            else:
                text = body["messages"][-1]["content"].lower()
                message = {"role": "assistant", "content": "billing" if "charged" in text else "support"}
                if self.path == "/api/chat":
                    assert body["model"] == "llama3.2"
                    result = {"message": message, "done": True}
                else:
                    assert self.path == "/v1/chat/completions"
                    result = {"choices": [{"message": message, "finish_reason": "stop"}]}
            data = json.dumps(result).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        base = f"http://127.0.0.1:{server.server_port}"
        env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_", "OLLAMA_"))}
        env.update(
            DUCKDB_AGENT_MODE="0",
            DUCKDB_AI_ALLOWED_HOSTS="127.0.0.1",
            OPENAI_API_KEY="mock",
            OPENAI_BASE_URL=base + "/v1",
            OLLAMA_BASE_URL=base,
        )

        def query(sql):
            process = subprocess.run(
                [str(duckdb), "-init", os.devnull, "-batch", "-bail", "-json"],
                input="LOAD ai; SET allow_persistent_secrets = false;" + sql,
                env=env,
                capture_output=True,
                text=True,
                timeout=30,
            )
            assert not process.returncode, process.stderr
            text = process.stdout.strip()
            results = []
            while text:
                rows, end = json.JSONDecoder().raw_decode(text)
                results.append(rows)
                text = text[end:].lstrip()
            return results

        try:
            chunks, version, local, hosted, typed, preview = blocks('README.md')
            sentences = ["My invoice was wrong.", "Please refund it."]
            assert [r["sentence"] for r in query(chunks)[0]] == sentences
            assert query(version)[0][0]["has_evals"]
            plan = query(preview)[0]
            assert len(plan) == 2 and all(r["reason"] == "insufficient cases in dev or holdout" for r in plan)
            decision, report = blocks("docs/choose-a-function.md")
            assert "refund" in str(query(decision))
            assert query(report)[0] == [
                {"candidate": "agent-a", "coverage": 1, "accuracy": 0.5},
                {"candidate": "agent-b", "coverage": 0.5, "accuracy": 0.5},
            ]
            home = ROOT / "website/src/components"
            assert [r["passed"] for r in query((home / "evaluate.sql").read_text())[0]] == [True, False]
            assert not calls
            setup, request, example, usage, discovery = blocks("docs/index.md")
            installed, requests, tickets, groups, events, functions = query(
                "\n".join([setup, request, example, usage, discovery])
            )
            assert installed[0]["loaded"] and len(events) == 2 and len(functions) == 6, (installed, events, functions)
            assert [json.loads(r["request_body"])["input"] for r in requests] == sentences
            assert [r["team"] for r in tickets] == ["billing", "support"]
            assert [r["tickets"] for r in groups] == [1, 1]
            assert calls == ["/api/chat"] * 2
            assert query(local) == query((home / "classify.sql").read_text())
            assert query(hosted) == [[{"team": "billing"}]]
            results = query(typed)[0]
            assert [r["team"] for r in results] == ["billing", "support", None]
            assert [r["model"] for r in results] == ["llama3.2", "llama3.2", None]
            assert [r["probability"] for r in query((home / "decide.sql").read_text())[0]] == [0.98, 0.02]
            assert calls.count("/api/chat") == 8 and len(calls) == 11, calls
        finally:
            server.shutdown()
            thread.join(timeout=5)
    print("README, quickstart, function guide and homepage SQL passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    run(parser.parse_args().duckdb.resolve())
