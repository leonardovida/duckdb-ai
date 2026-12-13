#!/usr/bin/env python3
"""Replay collector files through SQL, a loopback reference model and a real review boundary."""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def export_span(i):
    return {
        "traceId": f"{i:032x}",
        "spanId": f"{i:016x}",
        "startTimeUnixNano": str(1700000000000000000 + i),
        "endTimeUnixNano": str(1700000000000000001 + i),
        "status": {"code": 1},
        "attributes": [
            {"key": "gen_ai.agent.name", "value": {"stringValue": "support"}},
            {"key": "ai.question", "value": {"stringValue": f"invoice {i}"}},
            {"key": "ai.response", "value": {"stringValue": "never send this"}},
            {"key": "gen_ai.conversation.id", "value": {"stringValue": f"private-{i}"}},
            {"key": "eval.passed", "value": {"boolValue": True}},
        ],
    }


def run(duckdb):
    calls = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            calls.append(body)
            text = body["messages"][-1]["content"]
            unavailable = text == "invoice 1" and sum(b["messages"][-1]["content"] == text for b in calls) == 1
            reply = {
                "choices": [{"message": {"content": "billing"}, "finish_reason": "stop"}],
                "usage": {"prompt_tokens": 15, "completion_tokens": 1},
            }
            if unavailable:
                reply = {"error": {"message": "retry"}}
            payload = json.dumps(reply).encode()
            self.send_response(503 if unavailable else 200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_"))}
    env.update(
        DUCKDB_AGENT_MODE="0",
        DUCKDB_AI_ALLOWED_HOSTS="127.0.0.1",
        OPENAI_API_KEY="mock",
        OPENAI_BASE_URL=f"http://127.0.0.1:{server.server_port}/v1",
    )
    try:
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)

            def query(sql, error=None):
                cli = subprocess.run(
                    [str(duckdb), "-init", os.devnull, "-batch", "-bail", "-json", "runner.db"],
                    input="LOAD ai; SET threads=2; SET duckdb_ai_retry_count=0;" + sql,
                    cwd=work,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=40,
                )
                if error:
                    assert cli.returncode and error in cli.stderr, (cli.stderr, cli.stdout)
                    return []
                assert cli.returncode == 0, (cli.stderr, cli.stdout)
                rows = []
                remaining = cli.stdout.strip()
                while remaining:
                    rows, pos = json.JSONDecoder().raw_decode(remaining)
                    remaining = remaining[pos:].lstrip()
                return rows

            blocks = re.findall(
                r"```sql\n(.*?)```", (ROOT / "docs/cookbooks/trace-evaluations.md").read_text(), flags=re.S
            )
            load, draft, review, plan = blocks
            spans = [export_span(i) for i in range(1, 41)]
            request = {"resourceSpans": [{"scopeSpans": [{"spans": spans + [spans[0]]}]}]}
            subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "examples/otlp_to_jsonl.py"),
                    "--tenant",
                    "acme",
                    "--output",
                    "spans-001.jsonl",
                    "--include-content",
                    "question,agent_version,model,outcome,conversation_id",
                ],
                input=json.dumps(request),
                text=True,
                check=True,
                cwd=work,
                timeout=20,
            )
            raw = (folder / "spans-001.jsonl").read_text()
            assert "never send" not in raw and "private-" not in raw
            assert len(query(load)) == 40 and len(query(load)) == 40
            assert query("SELECT count(*) n FROM spans;") == [{"n": 40}]
            assert query(
                "PRAGMA ai_trace_ingest('masked','acme','spans-001.jsonl'); SELECT count(input)+count(output)+count(conversation_hash) n FROM masked;"
            ) == [{"n": 0}]
            query("PRAGMA ai_trace_ingest('spans','other','spans-001.jsonl',true);", "tenant mismatch")
            query("PRAGMA ai_trace_ingest('spans','acme','spans-001.jsonl',false);", "Conflicting span already stored")
            query(
                "SET enable_external_access=false; SELECT * FROM ai_trace_read('spans-001.jsonl','acme');", "disabled"
            )
            first = json.loads(raw.splitlines()[0])

            def write(*rows):
                (folder / "check's.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))

            add = "PRAGMA ai_trace_ingest('spans','acme','check''s.jsonl',true);"
            fresh = dict(first, span_id="ff" * 8)
            write(first, dict(first, input="conflict"))
            query(add, "Conflicting copies")
            write(fresh, dict(first, input="conflict"))
            query(add, "Conflicting span already stored")
            write(fresh, dict(first, tenant="other"))
            query(add, "tenant mismatch")
            write(dict(first, start_ns=-2))
            query(add, "Invalid trace timestamps")
            write(dict(first, trace_id="0" * 32))
            query(add, "Invalid trace or span ID")
            write(dict(first, input_tokens=-1))
            query(add, "Invalid trace metadata")
            assert query("SELECT count(*) n FROM spans;") == [{"n": 40}]
            write(dict(first, tenant="other", input="other tenant"))
            query(add.replace("'acme'", "'other'"))
            assert not calls
            rows = query(draft)
            assert len(rows) == 40 and len(calls) == 40 and sum(bool(r["error"]) for r in rows) == 1, (
                len(rows),
                len(calls),
            )
            assert all(
                b["model"] == "gpt-6.1-terra" and b["messages"][-1]["content"].startswith("invoice ") for b in calls
            )
            assert "never send" not in str(calls) and "other tenant" not in str(calls)
            query(draft)
            assert len(calls) == 41 and calls[-1]["messages"][-1]["content"] == "invoice 1"
            query(draft)
            assert len(calls) == 41
            assert all(r["dev_cases"] == r["holdout_cases"] == 0 for r in query(plan))
            # The fixture has an independently known expected label for every invoice.
            query(
                "PREPARE review AS "
                + review
                + f" EXECUTE review('billing','tester','{next(r['draft_id'] for r in rows if r['draft_id'])}');"
            )
            query(
                "UPDATE main.ai_trace_reviews SET expected='billing',reviewer='tester',reviewed_at=current_timestamp WHERE error IS NULL AND reviewed_at IS NULL;"
            )
            preview = query(plan)
            assert len(calls) == 41 and all(
                r["dev_cases"] + r["holdout_cases"] == 40 and r["reason"] == "dry run" for r in preview
            ), preview
            result = query(plan.replace(", dry_run := true", ""))
            assert len(calls) == 41 + preview[0]["max_new_calls"]
            assert sum(r.get("reason") is None for r in result) == 1, result
            route = query("SELECT ai_auto('support_routing','invoice 50') AS r;")[0]["r"]
            assert route["value"] == "billing" and route["model"] == "gpt-6-luna", route
            query(draft.replace("routing-v1", "routing-v2").replace("sample_size := 100", "sample_size := 1"))
            assert len(calls) == 43 + preview[0]["max_new_calls"]
            assert not query("SELECT * FROM ai_trace_cases('acme','support','routing-v2');")
    finally:
        server.shutdown()
        thread.join(timeout=5)
        server.server_close()
    print("Trace smoke passed with redaction, retry, human review and model selection")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    run(parser.parse_args().duckdb.resolve())
