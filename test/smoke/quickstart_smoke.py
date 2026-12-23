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
    bodies = []
    down = set()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            calls.append(self.path)
            bodies.append(body)
            if self.path in down:
                self.send_error(503)
                return
            if self.path == "/v1/systemone":
                assert body["model"] == "nimble"
                probability = 0.98 if "refund" in body["state"] else 0.02
                result = {"answers": {"q0": {"type": "noul", "noul": probability}}}
            elif self.path == "/v1/embeddings":
                texts = body["input"] if isinstance(body["input"], list) else [body["input"]]
                data = [{"index": i, "embedding": [1, int("late" in text)]} for i, text in enumerate(texts)]
                result = {"data": data, "usage": {"prompt_tokens": 1, "total_tokens": 1}}
            elif self.path == "/v1/messages":
                result = {"content": [{"type": "text", "text": "backup"}], "stop_reason": "end_turn"}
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
        env = {
            k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_", "OLLAMA_", "ANTHROPIC_"))
        }
        env.update(
            DUCKDB_AGENT_MODE="0",
            DUCKDB_AI_ALLOWED_HOSTS="127.0.0.1",
            OPENAI_API_KEY="mock",
            OPENAI_BASE_URL=base + "/v1",
            OLLAMA_BASE_URL=base,
            ANTHROPIC_API_KEY="mock",
            ANTHROPIC_BASE_URL=base + "/v1",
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
            chunks, version, local, hosted, _, typed, preview = blocks('README.md')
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

            enrich, settings, request, view = blocks("docs/choose-your-setup.md")
            source = """SET duckdb_ai_provider = 'ollama'; CREATE TABLE tickets AS SELECT * FROM (VALUES
                (1, 'I was charged twice.'), (2, 'I cannot sign in.'), (3, NULL)) t(id, message);"""
            change = "UPDATE tickets SET message = 'Charged again.' WHERE id = 2;"
            events = "SELECT count(*) AS n, min(tags) AS tags FROM ai_usage();"
            calls.clear()
            first, again, changed, usage, dashboard = query(source + enrich + enrich + change + enrich + events + view)
            assert [(r[0]["status"], r[0]["calls"]) for r in (first, again, changed)] == [
                ("done", n) for n in (2, 0, 1)
            ]
            assert usage == [{"n": 3, "tags": "job=ticket-labels"}] and len(calls) == 3, (usage, calls)
            assert dashboard == [{"team": "billing", "tickets": 2}, {"team": "not labeled yet", "tickets": 1}]
            readme = next(sql for sql in blocks("README.md") if "ai_enrich" in sql)
            row = query(source + readme)[0][0]
            assert (row["status"], row["calls"]) == ("dry run", 2) and len(calls) == 3, row

            # The same pipeline in plain SQL.
            table, job = blocks("docs/cookbooks/resumable-enrichment.md")[:2]
            labels = "SELECT id, team, error FROM ticket_labels ORDER BY id;"
            calls.clear()
            # Five runs: two new rows, nothing, one changed row, one failed row, nothing.
            fail = "UPDATE ticket_labels SET error = 'busy' WHERE id = 1;"
            first, changed = query(source + table + job + labels + job + change + job + fail + job + job + labels)
            assert first == [{"id": 1, "team": "billing", "error": None}, {"id": 2, "team": "support", "error": None}]
            assert [r["team"] for r in changed] == ["billing", "billing"] and not any(r["error"] for r in changed)
            assert len(calls) == 4, calls
            answer = query("SET duckdb_ai_provider = 'ollama';" + settings + request)
            assert answer == [[{"team": "billing", "error": None}]], answer
            limited = settings.replace("= 20;", "= 0;")
            blocked = query("SET duckdb_ai_provider = 'ollama';" + limited + request)[0][0]
            assert blocked["team"] is None and "max_requests_per_query" in blocked["error"], blocked

            # The chatbot guide: search, answer, save and stream, with the first model up and then down.
            tables, models, ask, reply, save, watch = blocks("docs/cookbooks/customer-chat.md")
            python = re.search(r'"(SELECT delta .*?)"', (ROOT / "docs/cookbooks/customer-chat.md").read_text())[1]
            values = {"tenant": "'acme'", "conversation": "7", "question": "'My order is late.'"}
            values.update(answer="'It ships today.'", error="NULL", model="'m'")
            values["messages"] = "[{role: 'user', content: 'I was charged twice.'}]"

            def bound(sql):
                """Run a statement of the guide with parameters, as a client does."""
                names = list(dict.fromkeys(re.findall(r"\$(\w+)", sql)))
                arguments = ", ".join(f"{name} := {values[name]}" for name in names)
                return f"PREPARE q AS {sql.strip().rstrip(';')}; EXECUTE q({arguments}); DEALLOCATE q;"

            articles = """INSERT INTO articles VALUES ('acme', 3, 'Late orders ship today.', [1, 1]),
                ('acme', 4, 'Passwords', [1, 0]), ('globex', 5, 'Secret of another customer', [1, 1]);
                INSERT INTO messages (tenant, conversation_id, turn, role, content)
                    VALUES ('globex', 7, 1, 'user', 'Question of another customer');"""
            setup = tables + models + articles + bound(ask)
            calls.clear()
            bodies.clear()
            _, answer, saved, stats = query(
                setup + bound(reply) + bound(save) + "SELECT turn, role, content FROM messages "
                "WHERE tenant = 'acme' ORDER BY turn;" + watch
            )
            assert answer == [{"answer": "support", "error": None, "model": "gpt-5.6-luna"}], answer
            assert calls == ["/v1/embeddings", "/v1/chat/completions"], calls
            system, message = bodies[-1]["messages"]
            assert system["role"] == "system" and message["role"] == "user", bodies[-1]
            question, sources = message["content"].split("\nSources:\n")
            assert question == "My order is late." and sources == "[3] Late orders ship today.\n[4] Passwords", message
            assert [(r["turn"], r["role"]) for r in saved] == [(1, "user"), (2, "assistant")], saved
            assert [r["tenant"] for r in stats] == ["acme"], stats
            down.add("/v1/chat/completions")
            _, answer, pieces = query(setup + bound(reply) + bound(python))
            assert answer == [{"answer": "backup", "error": None, "model": "claude-haiku-5-5"}], answer
            assert pieces == [{"delta": "backup"}], pieces
        finally:
            server.shutdown()
            thread.join(timeout=5)
    print("README, quickstart, function guide and homepage SQL passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    run(parser.parse_args().duckdb.resolve())
