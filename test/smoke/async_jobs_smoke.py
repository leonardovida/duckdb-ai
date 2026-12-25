#!/usr/bin/env python3
"""Exercise native OpenAI Batch jobs against a bounded loopback server."""

import argparse
import json
import os
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class OpenAIBatchMock:
    def __init__(self):
        self.lock = threading.Lock()
        self.calls = []
        self.uploads = {}
        self.batches = {}
        self.next_file = 1
        self.next_batch = 1
        self.lost_create = True

    def _record(self, method, path, body=None):
        with self.lock:
            self.calls.append((method, path, body))

    def count(self, method=None, path=None):
        with self.lock:
            return sum((method is None or m == method) and (path is None or p == path) for m, p, _ in self.calls)

    @staticmethod
    def _multipart_json(body, content_type):
        if b'name="purpose"' not in body or b"\r\n\r\nbatch\r\n" not in body:
            raise AssertionError("batch file upload did not set purpose=batch")
        boundary = content_type.split("boundary=", 1)[-1].strip().strip('"').encode()
        parts = body.split(b"--" + boundary)
        assert any(b'name="purpose"' in part and b"\r\n\r\nbatch\r\n" in part for part in parts)
        file = next(part for part in parts if b'name="file"' in part)
        assert b'.jsonl"' in file
        return file.split(b"\r\n\r\n", 1)[1].decode().rstrip("\r\n")

    @staticmethod
    def _jsonl(text):
        return [json.loads(line) for line in text.splitlines() if line.strip()]

    @staticmethod
    def _result_line(entry, endpoint, success=True):
        custom_id = entry["custom_id"]
        if not success:
            return {
                "id": "res-" + custom_id,
                "custom_id": custom_id,
                "response": {"status_code": 400, "request_id": "req-" + custom_id},
                "error": {"code": "mock_failure", "message": "failed:" + custom_id},
            }
        if endpoint == "/v1/embeddings":
            vector = [float(len(entry["body"]["input"])), 0.25]
            response_body = {
                "object": "list",
                "data": [{"index": 0, "object": "embedding", "embedding": vector}],
                "model": entry["body"]["model"],
            }
        else:
            response_body = {
                "id": "chat-" + custom_id,
                "object": "chat.completion",
                "choices": [{"index": 0, "message": {"role": "assistant", "content": "answer:" + custom_id}}],
            }
        return {
            "id": "res-" + custom_id,
            "custom_id": custom_id,
            "response": {"status_code": 200, "request_id": "req-" + custom_id, "body": response_body},
            "error": None,
        }

    def _make_batch(self, request):
        input_file_id = request["input_file_id"]
        entries = self._jsonl(self.uploads[input_file_id])
        endpoint = request["endpoint"]
        custom_ids = [entry["custom_id"] for entry in entries]
        if request.get("completion_window") != "24h":
            raise AssertionError(request)
        if endpoint not in ("/v1/chat/completions", "/v1/embeddings"):
            raise AssertionError(request)
        for entry in entries:
            if entry.get("method") != "POST" or entry.get("url") != endpoint:
                raise AssertionError(entry)
            if entry.get("body", {}).get("model") not in ("gpt-6-luna", "text-embedding-3-small"):
                raise AssertionError(entry)
            if endpoint == "/v1/chat/completions":
                if not entry.get("body", {}).get("messages"):
                    raise AssertionError(entry)
            elif not isinstance(entry.get("body", {}).get("input"), str):
                raise AssertionError(entry)

        batch_id = "batch_abc" if self.lost_create and "lost-a" in custom_ids else f"batch_{self.next_batch}"
        if batch_id != "batch_abc":
            self.next_batch += 1
        output = []
        errors = []
        if "a" in custom_ids and "b" in custom_ids and "c" in custom_ids:
            # Reverse order and omit night-d to cover mapping and missing rows.
            for entry in reversed(entries):
                if entry["custom_id"] == "b":
                    errors.append(self._result_line(entry, endpoint, success=False))
                elif entry["custom_id"] in ("a", "c"):
                    output.append(self._result_line(entry, endpoint))
        elif "vector-a" in custom_ids:
            for entry in reversed(entries):
                output.append(self._result_line(entry, endpoint))
        elif "lost-a" in custom_ids:
            output = [self._result_line(entry, endpoint) for entry in entries]
        elif "bad-a" in custom_ids:
            entry = next(entry for entry in entries if entry["custom_id"] == "bad-a")
            output = [self._result_line(entry, endpoint), self._result_line(entry, endpoint)]
            output.append(self._result_line({"custom_id": "unknown-id", "body": entry["body"]}, endpoint))
        else:
            output = [self._result_line(entry, endpoint) for entry in entries]

        if "cut" in custom_ids:
            # Answers that a direct call also reports as errors, next to a good one.
            for line in output:
                choice = line["response"]["body"]["choices"][0]
                if line["custom_id"] == "cut":
                    choice["finish_reason"] = "length"
                elif line["custom_id"] == "declined":
                    choice["message"] = {"role": "assistant", "content": None, "refusal": "I cannot help"}
                elif line["custom_id"] == "no-body":
                    del line["response"]["body"]
                elif line["custom_id"] == "tag":
                    choice["message"]["content"] = "The closing tag is </think>."

        output_file_id = "file-output-" + batch_id
        error_file_id = "file-error-" + batch_id
        self.uploads[output_file_id] = "\n".join(json.dumps(row) for row in output) + ("\n" if output else "")
        self.uploads[error_file_id] = "\n".join(json.dumps(row) for row in errors) + ("\n" if errors else "")
        status = "completed"
        if "vector-a" in custom_ids:
            status = "expired"
        elif custom_ids == ["b", "d"]:
            status = "failed"
        elif "lost-a" in custom_ids:
            status = "cancelled"
        problems = None
        if custom_ids == ["rejected"]:
            status, output_file_id, error_file_id = "failed", None, None
            problem = {"code": "model_not_found", "message": "The model has no batch support.", "line": 1}
            problems = {"object": "list", "data": [problem]}
        self.batches[batch_id] = {
            "errors": problems,
            "id": batch_id,
            "status": status,
            "endpoint": endpoint,
            "input_file_id": input_file_id,
            "output_file_id": output_file_id,
            "error_file_id": error_file_id,
            "custom_ids": custom_ids,
        }
        return self.batches[batch_id]

    def handler(self):
        mock = self

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def send_json(self, status, payload):
                data = json.dumps(payload).encode()
                self.send_response(status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def send_bytes(self, status, data):
                self.send_response(status)
                self.send_header("Content-Type", "application/jsonl")
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

            def do_POST(self):
                assert self.headers["Authorization"] == "Bearer dummy"
                length = int(self.headers.get("Content-Length", "0"))
                body = self.rfile.read(length)
                content_type = self.headers.get("Content-Type", "")
                decoded = None
                if self.path == "/v1/files":
                    text = mock._multipart_json(body, content_type)
                    decoded = {"purpose": "batch", "lines": len(mock._jsonl(text))}
                    file_id = f"file-input-{mock.next_file}"
                    mock.next_file += 1
                    mock.uploads[file_id] = text
                    decoded["id"] = file_id
                    mock._record("POST", self.path, decoded)
                    self.send_json(200, {"id": file_id, "object": "file", "purpose": "batch"})
                    return
                decoded = json.loads(body)
                mock._record("POST", self.path, decoded)
                if self.path == "/v1/batches":
                    batch = mock._make_batch(decoded)
                    if mock.lost_create and "lost-a" in batch["custom_ids"]:
                        mock.lost_create = False
                        self.send_json(503, {"error": {"message": "response lost after create"}})
                    else:
                        self.send_json(200, batch)
                    return
                self.send_json(404, {"error": {"message": "unexpected POST " + self.path}})

            def do_GET(self):
                assert self.headers["Authorization"] == "Bearer dummy"
                mock._record("GET", self.path)
                if self.path == "/v1/batches?limit=100":
                    self.send_json(200, {"data": list(mock.batches.values())})
                    return
                if self.path.startswith("/v1/batches/"):
                    batch_id = self.path.rsplit("/", 1)[-1]
                    batch = mock.batches.get(batch_id)
                    if not batch:
                        self.send_json(404, {"error": {"message": "unknown batch"}})
                    else:
                        self.send_json(200, batch)
                    return
                if self.path.startswith("/v1/files/") and self.path.endswith("/content"):
                    file_id = self.path.split("/")[3]
                    if file_id not in mock.uploads:
                        self.send_json(404, {"error": {"message": "unknown file"}})
                    else:
                        self.send_bytes(200, mock.uploads[file_id].encode())
                    return
                self.send_json(404, {"error": {"message": "unexpected GET " + self.path}})

        return Handler


def run(duckdb_path):
    mock = OpenAIBatchMock()
    server = ThreadingHTTPServer(("127.0.0.1", 0), mock.handler())
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base_url = f"http://127.0.0.1:{server.server_port}/v1"
    env = {
        key: value for key, value in os.environ.items() if not key.startswith(("DUCKDB_AI_", "OPENAI_", "MOTHERDUCK_"))
    }
    env.update(
        DUCKDB_AGENT_MODE="0",
        DUCKDB_AI_ALLOWED_HOSTS="127.0.0.1,localhost",
        DUCKDB_AI_PROVIDER="openai",
        DUCKDB_AI_RETRY_COUNT="0",
        OPENAI_API_KEY="dummy",
        OPENAI_BASE_URL=base_url,
    )

    def query(database, sql, error=None):
        command = [str(duckdb_path), "-unsigned", "-batch", "-bail", "-json", "-init", os.devnull, str(database)]
        result = subprocess.run(
            command,
            input="LOAD ai; SET threads=1; PRAGMA ai_batch_init; " + sql,
            text=True,
            env=env,
            capture_output=True,
            timeout=30,
        )
        if error is not None:
            assert result.returncode != 0 and error in result.stderr, (result.stdout, result.stderr)
            return None
        assert result.returncode == 0, (result.stdout, result.stderr)
        output = result.stdout.strip()
        rows = []
        while output:
            value, end = json.JSONDecoder().raw_decode(output)
            rows.extend(value if isinstance(value, list) else [value])
            output = output[end:].lstrip()
        return rows

    def submit_row(rows, key):
        row = next(row for row in rows if row.get("job_key") == key)
        assert row["batch_id"].startswith("batch_") and row["imported"] is False, row
        assert isinstance(row["status"], str) and row["status"], row
        return row

    try:
        with tempfile.TemporaryDirectory(prefix="duckdb-ai-batch-") as directory:
            database = Path(directory) / "batch.duckdb"

            setup = """
                INSERT INTO main.ai_batch_jobs(job_key,model,task,inputs) VALUES
                    ('night', 'gpt-6-luna', 'completion',
                     [{custom_id:'a', input:'alpha'}, {custom_id:'b', input:'bravo'},
                      {custom_id:'c', input:'charlie'}, {custom_id:'d', input:'delta'}]),
                    ('vectors', 'text-embedding-3-small', 'embedding',
                     [{custom_id:'vector-a', input:'one'}, {custom_id:'vector-b', input:'two'}]);
            """
            query(database, setup)
            query(database, "SET duckdb_ai_budget_usd=1; SELECT * FROM ai_batch_submit('night');", error="budget_usd")
            tenant = "SET duckdb_ai_tenant='acme'; SET duckdb_ai_tenant_budget_usd=1;"
            query(database, f"{tenant} SELECT * FROM ai_batch_submit('night');", error="tenant_budget_usd")
            query(
                database,
                "SET duckdb_ai_max_requests_per_query=1; SELECT * FROM ai_batch_submit('night');",
                error="max_requests_per_query",
            )
            query(database, "BEGIN; SELECT * FROM ai_batch_submit('night');", error="autocommit")
            assert not mock.calls
            submitted = query(database, "SELECT * FROM ai_batch_submit('night');")
            night_submit = submit_row(submitted, "night")
            assert night_submit["batch_id"] == "batch_1", night_submit
            assert mock.count("POST", "/v1/files") == 1 and mock.count("POST", "/v1/batches") == 1
            file_call = next(body for method, path, body in mock.calls if method == "POST" and path == "/v1/files")
            assert file_call["purpose"] == "batch" and file_call["lines"] == 4, file_call
            create_call = next(body for method, path, body in mock.calls if method == "POST" and path == "/v1/batches")
            assert create_call["endpoint"] == "/v1/chat/completions" and create_call["completion_window"] == "24h"

            query(database, "SELECT * FROM ai_batch_submit('night');")
            assert len(mock.calls) == 2
            mock.batches["batch_1"]["status"] = "in_progress"
            running = query(database, "SELECT * FROM ai_batch_resume('night');")
            assert not running[0]["imported"] and len(mock.calls) == 3
            mock.batches["batch_1"]["status"] = "completed"

            # A new process resumes the saved job. Both terminal files are downloaded and rows map by custom_id.
            resumed = query(database, "SELECT * FROM ai_batch_resume('night');")
            assert resumed[0]["job_key"] == "night" and resumed[0]["imported"] is True, resumed
            results = query(
                database,
                "SELECT custom_id, value, embedding, error FROM ai_batch_results('night') ORDER BY custom_id;",
            )
            by_id = {row["custom_id"]: row for row in results}
            assert by_id["a"]["value"] == "answer:a" and by_id["a"]["error"] is None, by_id
            assert by_id["c"]["value"] == "answer:c" and by_id["c"]["error"] is None, by_id
            assert "failed:b" in by_id["b"]["error"], by_id
            assert "missing" in by_id["d"]["error"].lower(), by_id
            summary = query(
                database, "SELECT submitted_rows, failed_rows FROM ai_batch_status() WHERE job_key='night';"
            )
            assert summary == [{"submitted_rows": 4, "failed_rows": 2}], summary
            terminal_calls = len(mock.calls)
            query(database, "SELECT * FROM ai_batch_resume('night');")
            assert len(mock.calls) == terminal_calls, mock.calls[terminal_calls:]
            assert mock.count("GET", "/v1/files/file-output-batch_1/content") == 1
            assert mock.count("GET", "/v1/files/file-error-batch_1/content") == 1

            # The embedding endpoint uses the same native batch protocol and preserves reverse output order.
            vector_submit = query(database, "SELECT * FROM ai_batch_submit('vectors');")
            submit_row(vector_submit, "vectors")
            vector_create = next(
                body for method, path, body in reversed(mock.calls) if method == "POST" and path == "/v1/batches"
            )
            assert vector_create["endpoint"] == "/v1/embeddings"
            vector_resume = query(database, "SELECT * FROM ai_batch_resume('vectors');")
            assert vector_resume[0]["status"] == "expired", vector_resume
            vectors = query(
                database,
                "SELECT custom_id, embedding, error FROM ai_batch_results('vectors') ORDER BY custom_id;",
            )
            assert [row["custom_id"] for row in vectors] == ["vector-a", "vector-b"], vectors
            assert all(row["embedding"] and row["error"] is None for row in vectors), vectors

            # Duplicate input IDs are rejected before an upload.
            upload_count = mock.count("POST", "/v1/files")
            query(
                database,
                "INSERT INTO main.ai_batch_jobs(job_key,model,task,inputs) VALUES ('dupe', 'gpt-6-luna', 'completion', "
                "[{custom_id:'same', input:'one'}, {custom_id:'same', input:'two'}]); "
                "SELECT * FROM ai_batch_submit('dupe');",
                error="unique nonempty custom_id",
            )
            assert mock.count("POST", "/v1/files") == upload_count

            # Mixed duplicate and unknown result IDs fail atomically, leaving the job importable only after repair.
            query(
                database,
                "INSERT INTO main.ai_batch_jobs(job_key,model,task,inputs) VALUES ('badids', 'gpt-6-luna', 'completion', "
                "[{custom_id:'bad-a', input:'bad'}]); SELECT * FROM ai_batch_submit('badids');",
            )
            before_bad_resume = len(mock.calls)
            query(database, "SELECT * FROM ai_batch_resume('badids');", error="custom_id")
            assert not query(database, "SELECT * FROM ai_batch_results('badids');")
            assert len(mock.calls) == before_bad_resume + 3, mock.calls[before_bad_resume:]

            mock.uploads["file-output-batch_3"] = mock.uploads["file-output-batch_3"].splitlines()[-1]
            query(database, "SELECT * FROM ai_batch_resume('badids');", error="Unknown custom_id")
            assert not query(database, "SELECT * FROM ai_batch_results('badids');")

            # Retry a saved failure under a new job key. The failed custom_id is read from the persisted result first.
            failed = query(
                database, "SELECT custom_id FROM ai_batch_results('night') WHERE error IS NOT NULL ORDER BY custom_id;"
            )
            assert [row["custom_id"] for row in failed] == ["b", "d"], failed
            # Other calls accept the full endpoint as the base URL, so batch jobs do too.
            env["OPENAI_BASE_URL"] = base_url + "/chat/completions"
            query(
                database,
                "INSERT INTO main.ai_batch_jobs(job_key,model,task,inputs) "
                "SELECT 'retry', * FROM ai_batch_retry('night'); SELECT * FROM ai_batch_submit('retry');",
            )
            query(database, "SELECT * FROM ai_batch_resume('retry');")
            env["OPENAI_BASE_URL"] = base_url
            retry = query(database, "SELECT custom_id, value, error FROM ai_batch_results('retry') ORDER BY custom_id;")
            assert retry == [{"custom_id": k, "value": "answer:" + k, "error": None} for k in ("b", "d")], retry
            assert not query(database, "SELECT * FROM ai_batch_retry('retry');")

            # Each missing answer has its reason, and one bad answer does not keep the others from being imported.
            query(
                database,
                "INSERT INTO main.ai_batch_jobs(job_key,model,task,inputs) VALUES "
                "('reasons', 'gpt-6-luna', 'completion', [{custom_id:'cut', input:'1'}, {custom_id:'declined', input:'2'}, "
                "{custom_id:'fine', input:'3'}, {custom_id:'no-body', input:'4'}, {custom_id:'tag', input:'5'}]), "
                "('refused', 'gpt-6-luna', 'completion', [{custom_id:'rejected', input:'1'}]); "
                "SELECT * FROM ai_batch_submit('reasons'); SELECT * FROM ai_batch_submit('refused');",
            )
            query(database, "SELECT * FROM ai_batch_resume('reasons'); SELECT * FROM ai_batch_resume('refused');")
            reasons = query(
                database,
                "SELECT custom_id, value, error FROM ai_batch_results('reasons') ORDER BY custom_id;"
                "SELECT custom_id, value, error FROM ai_batch_results('refused');",
            )
            expected = [
                ("cut", None, "max_tokens was reached"),
                ("declined", None, "declined to answer (refusal: I cannot help)"),
                ("fine", "answer:fine", None),
                ("no-body", None, "no response body"),
                ("tag", "The closing tag is </think>.", None),
                ("rejected", None, "Missing batch result: The model has no batch support."),
            ]
            assert len(reasons) == len(expected), reasons
            for row, (custom_id, value, error) in zip(reasons, expected):
                assert row["custom_id"] == custom_id and row["value"] == value, row
                assert row["error"] is None if error is None else error in row["error"], row

            # A create response lost after the server committed is recovered by remote_id without another submit.
            query(
                database,
                "INSERT INTO main.ai_batch_jobs(job_key,model,task,inputs) VALUES ('lost', 'gpt-6-luna', 'completion', "
                "[{custom_id:'lost-a', input:'lost'}]);",
            )
            lost_posts = mock.count("POST", "/v1/batches")
            query(database, "SELECT * FROM ai_batch_submit('lost');", error="response lost after create")
            assert mock.count("POST", "/v1/batches") == lost_posts + 1
            query(database, "SELECT * FROM ai_batch_submit('lost');", error="outcome unknown")
            query(database, "SELECT * FROM ai_batch_resume('lost', remote_id:='batch_1');", error="does not match")
            query(
                database, "SELECT * FROM ai_batch_resume('lost', remote_id:='../files');", error="valid provider batch"
            )
            saved = mock.batches.pop("batch_abc")
            query(database, "SELECT * FROM ai_batch_resume('lost');", error="No recent batch")
            mock.batches["batch_abc"] = saved
            recovered = query(database, "SELECT * FROM ai_batch_resume('lost');")
            assert recovered[0]["batch_id"] == "batch_abc" and recovered[0]["imported"] is True, recovered
            assert mock.count("POST", "/v1/batches") == lost_posts + 1
            recovered_get = next(
                body for method, path, body in mock.calls if method == "GET" and path == "/v1/batches/batch_abc"
            )
            assert recovered_get is None
            lost_batch = mock.batches["batch_abc"]
            assert lost_batch["input_file_id"].startswith("file-input-")
            assert lost_batch["endpoint"] == "/v1/chat/completions"
            query(database, "UPDATE ai_batch_jobs SET model='different' WHERE job_key='night';")
            query(database, "SELECT * FROM ai_batch_submit('night');", error="changed after submission")
            assert mock.count("POST", "/v1/batches") == lost_posts + 1
    finally:
        server.shutdown()
        thread.join(timeout=5)
        server.server_close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    arguments = parser.parse_args()
    run(arguments.duckdb.resolve())
    print("async OpenAI Batch smoke passed")
