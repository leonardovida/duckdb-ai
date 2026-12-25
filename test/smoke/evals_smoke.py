#!/usr/bin/env python3
"""Exercise automatic routing and durable trial reuse with independent DuckDB processes."""

import argparse
import ctypes
from concurrent.futures import ThreadPoolExecutor
import json
import os
import re
import subprocess
import tempfile
import threading
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def run(duckdb, library=None):
    calls = []
    attempts = Counter()
    lock = threading.Lock()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            model = body["model"]
            decision = "questions" in body
            text = body.get("input") if decision else body["messages"][-1]["content"]
            with lock:
                calls.append((model, text, body))
                attempts[model, text] += 1
                attempt = attempts[model, text]
            code = 200
            if decision:
                urgent = text.startswith("urgent")
                probability = 0.8 if urgent else 0.1
                if isinstance(body["questions"], list):
                    assert body["questions"][0]["instructions"] == "Urgent?"
                    result = {
                        "answers": [{"name": "q0", "type": "predicate", "probability": probability}],
                        "usage": {"input_tokens": 10, "output_tokens": 0},
                    }
                else:
                    assert body["questions"]["q0"]["instructions"] == "Urgent?"
                    result = {
                        "answers": {"q0": {"type": "noul", "noul": probability}},
                        "usage": {"total_input_tokens": 20, "total_output_tokens": 0},
                    }
            else:
                reply = "yes" if "accept" in text else "no"
                if model == "judge":
                    assert "Facts match" in str(body["messages"][0])
                    answer = json.loads(text)["candidate_answer"]
                    verdict = "bad" if answer == "bad" else "abstain" if answer == "unclear" else "pass"
                    reply = json.dumps({"verdict": verdict, "reason": "checked"})
                if model == "flaky" and attempt == 1 and text.startswith("retry"):
                    code = 503
                if model == "unstable" and attempt == 2:
                    reply = "sometimes"
                if model == "gpt-6-luna" and "trap" in text:
                    reply = "wrong"
                result = {"choices": [{"message": {"content": reply}, "finish_reason": "stop"}]}
                if model != "unpriced":
                    result["usage"] = {"prompt_tokens": 100, "completion_tokens": 10}
                if code == 503:
                    result = {"error": {"message": "temporary error"}}
            payload = json.dumps(result).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f"http://127.0.0.1:{server.server_port}"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_", "GEMINI_"))}
    env.update(
        DUCKDB_AGENT_MODE="0",
        DUCKDB_AI_ALLOWED_HOSTS="127.0.0.1",
        OPENAI_API_KEY="eval-mock",
        OPENAI_BASE_URL=base + "/v1",
        GEMINI_BASE_URL=base + "/v1beta/openai",
        GEMINI_API_KEY="eval-mock",
    )

    try:
        with tempfile.TemporaryDirectory() as work:
            database = Path(work) / "eval.duckdb"

            def query(sql, error=None):
                calls.clear()
                result = subprocess.run(
                    [str(duckdb), "-init", os.devnull, "-batch", "-bail", "-json", str(database)],
                    input="LOAD ai; SET threads=2; SET duckdb_ai_max_concurrent_requests=4;" + sql,
                    text=True,
                    env=env,
                    capture_output=True,
                    timeout=45,
                )
                if error:
                    assert result.returncode and error in result.stderr, (sql, result.stdout, result.stderr)
                    return []
                assert not result.returncode, (sql, result.stdout, result.stderr)
                output = result.stdout.strip()
                rows = []
                while output:
                    rows, end = json.JSONDecoder().raw_decode(output)
                    output = output[end:].lstrip()
                return rows

            query(
                """
                CREATE TABLE triage AS
                SELECT i AS case_id, IF(i%2=0,'accept ','deny ') || i AS input,
                       IF(i%2=0,'yes','no') AS expected, IF(i<10,'dev','holdout') AS split,
                       IF(i=1,'rare','standard') AS slice, false AS critical, 'human' AS label_source
                FROM range(20) s(i);
                INSERT INTO triage VALUES (99,'sensitive reference','never send me','dev','private',false,'model');
            """
            )
            rows = query(
                """
              SELECT i, ai_eval_judge('question', reply, 'reference','Facts match','openai','judge') AS r
              FROM (VALUES (1,'correct'),(2,'unclear'),(3,NULL),(4,'bad')) t(i,reply) ORDER BY i;
            """
            )
            assert len(calls) == 3 and rows[2]["r"] is None, (rows, calls)
            assert rows[0]["r"]["value"]["verdict"] == "pass" and rows[1]["r"]["value"]["verdict"] == "abstain"
            assert rows[3]["r"]["error"] and rows[3]["r"]["value"] is None, rows
            # Run the published workflow against loopback, including the agent example.
            cookbook = (ROOT / "docs/cookbooks/automatic-evals.md").read_text()
            blocks = re.findall(r"```sql\n(.*?)```", cookbook, flags=re.S)
            assert len(blocks) == 6
            result = query("\n".join(blocks))
            assert len(calls) == 32 and result[1]["coverage"] == 0.5, (len(calls), result)
            config = "provider:='openai',prompt:='Answer yes or no: {{input}}'"
            rows = query(f"SELECT * FROM ai_eval('triage',{config}, dry_run:=true);")
            assert (
                not calls and len(rows) == 2 and all(r['excluded_cases'] == 1 and r['dev_pending'] == 10 for r in rows)
            ), rows
            assert not query("SELECT * FROM ai_eval_runs WHERE eval_name='triage';")
            query("SELECT ai_auto('triage','production');", error="Configure this use case")
            assert not calls
            rows = query(f"SET duckdb_ai_cache=true; SELECT * FROM ai_eval('triage',{config}) ORDER BY selected DESC;")
            assert rows[0]["selected"] and rows[0]["model"] == "gpt-6-luna", rows
            assert rows[0]["holdout_accuracy"] == 1 and rows[1]["holdout_accuracy"] is None, rows
            assert rows[0]["new_calls"] == 20 and rows[1]["new_calls"] == 10 and len(calls) == 30, (rows, len(calls))
            assert all(text.startswith("Answer yes or no: ") and "sensitive" not in text for _, text, _ in calls)
            assert all("never send me" not in json.dumps(body) for _, _, body in calls)
            first_run = rows[0]["run_id"]
            rows = query("SELECT ai_auto('triage','accept live') AS r;")
            assert rows == [{"r": {"value": "yes", "error": None, "provider": "openai", "model": "gpt-6-luna"}}], rows
            assert [(m, t) for m, t, _ in calls] == [("gpt-6-luna", "Answer yes or no: accept live")], calls
            for order in ("asc", "desc"):
                rows = query(f"SET default_order='{order}'; SELECT * FROM ai_eval('triage');")
                assert not calls and sum(r["reused"] for r in rows) == 30, (order, rows)
            rows = query("SELECT count(*) AS n FROM ai_eval_details('triage') WHERE passed;")
            assert rows == [{"n": 90}], rows
            # A table name ignores case, so every spelling continues the same evaluation.
            rows = query("SELECT * FROM ai_eval('Triage', dry_run:=true);")
            assert [(r["eval_name"], r["dev_pending"]) for r in rows] == [("triage", 0)] * 2, rows
            rows = query(f"SELECT ai_auto('TRIAGE','deny live') a, ai_auto('Triage','deny',run_id:='{first_run}') b;")
            assert rows[0]["a"]["value"] == rows[0]["b"]["value"] == "no" and len(calls) == 2, (rows, calls)
            for function in ("ai_eval_history", "ai_eval_details", "ai_eval_slices"):
                rows = query(
                    f"SELECT (SELECT count(*) FROM {function}('TRIAGE')) n, count(*) m FROM {function}('triage');"
                )
                assert rows[0]["n"] == rows[0]["m"] > 0, (function, rows)
            # Like DuckDB, they keep the tables "Ä" and "ä" apart.
            rename = "UPDATE ai_eval_{} SET eval_name = 'Ä';"
            sql = "BEGIN;" + "".join(rename.format(table) for table in ("runs", "trials", "leaderboard"))
            for function in ("ai_eval_history", "ai_eval_details", "ai_eval_slices"):
                rows = query(
                    f"{sql} SELECT (SELECT count(*) FROM {function}('Ä')) n, count(*) m FROM {function}('ä'); ROLLBACK;"
                )
                assert rows[0]["n"] > 0 and rows[0]["m"] == 0, (function, rows)
            rows = query(
                """
                INSERT INTO triage VALUES (20,'accept new','yes','dev','normal',false,'verified');
                SELECT ai_complete('deny live',model:='auto',eval:='triage') AS v;
            """
            )
            assert rows == [{"v": "no"}] and len(calls) == 3, (rows, calls)
            assert sum("accept new" in text for _, text, _ in calls) == 2
            # Regrade the old predictions. A bad critical label must disable serving.
            query(
                "UPDATE triage SET critical=true,expected='no' WHERE case_id=0; SELECT ai_auto('triage','secret live');",
                error="No qualified model",
            )
            assert not calls
            rows = query("SELECT reason FROM ai_eval_history('triage') ORDER BY completed_at DESC LIMIT 2;")
            assert rows == [{"reason": "critical failure"}] * 2, rows
            query("UPDATE triage SET expected='yes' WHERE case_id=0; SELECT ai_auto('triage','accept live');")
            assert len(calls) == 1
            query("DELETE FROM triage WHERE case_id=20; SELECT * FROM ai_eval('triage');")
            assert not calls
            rows = query(f"SELECT count(*) n FROM ai_eval_details('triage') WHERE run_id='{first_run}' AND passed;")
            assert rows[0]["n"] == 30
            # A 90% dev winner may still fail a slice gate. Evaluate the more expensive finalist only.
            rows = query(
                """
                UPDATE triage SET input='deny trap' WHERE case_id=1;
                SELECT * FROM ai_eval('triage',min_slice_accuracy:=0.8) ORDER BY selected DESC;
            """
            )
            assert (
                rows[0]["model"] == "gpt-6.1-terra" and rows[0]["selected"] and rows[1]["reason"] == "slice accuracy"
            ), rows
            assert len(calls) == 12, len(calls)
            # A rollout pins an immutable decision. A single query may compare it with another run and the live route.
            second_run = rows[0]["run_id"]
            rows = query(
                f"""
                SELECT ai_auto('triage','deny A',run_id:='{first_run}') a,
                       ai_auto('triage','deny B','{second_run}') b, ai_auto('triage','deny C') c;
            """
            )
            assert [rows[0][key]["model"] for key in ("a", "b", "c")] == [
                "gpt-6-luna",
                "gpt-6.1-terra",
                "gpt-6.1-terra",
            ]
            assert len(calls) == 3
            query(f"SELECT ai_auto('rsvp','private','{first_run}');", error="No qualified model")
            assert not calls

            # No shopping for a second winner after failing holdout.
            rows = query(
                """
                UPDATE triage SET input='accept trap', critical=true WHERE case_id=10;
                SELECT * FROM ai_eval('triage',min_slice_accuracy:=0);
            """
            )
            assert not any(r["selected"] for r in rows) and any(
                r["reason"] == "holdout: critical failure" for r in rows
            ), rows
            assert len(calls) == 1 and calls[0][0] == "gpt-6-luna", calls
            failed_run = rows[0]["run_id"]
            query(f"SELECT ai_auto('triage','private',run_id:='{failed_run}');", error="No qualified model")
            assert not calls
            rows = query(f"SELECT ai_complete('accept live',model:='auto',eval:='triage',eval_run:='{first_run}') v;")
            assert rows == [{"v": "yes"}] and len(calls) == 1 and calls[0][0] == "gpt-6-luna"
            env["OPENAI_API_KEY"] = "rotated"
            query(f"SELECT ai_auto('triage','private','{first_run}');", error="credentials changed")
            assert not calls
            env["OPENAI_API_KEY"] = "eval-mock"
            query("SELECT ai_auto('triage','never dispatch');", error="No qualified model")
            assert not calls
            rows = query(
                """
                UPDATE triage SET input='accept 10', critical=false WHERE case_id=10;
                SELECT * FROM ai_eval('triage',revision:='r2',trials:=2);
            """
            )
            assert len(calls) == 60 and any(r["selected"] for r in rows), (len(calls), rows)
            rows = query("SELECT * FROM ai_eval('triage',trials:=3);")
            assert len(calls) == 30 and sum(r["reused"] for r in rows) == 60, rows
            env["OPENAI_API_KEY"] = "rotated-mock"
            query("SELECT ai_auto('triage','never dispatch');", error="credentials changed")
            assert not calls
            env["OPENAI_API_KEY"] = "eval-mock"
            query(
                "SELECT ai_complete('unsafe', model:='auto', eval:='triage', provider:='openai');",
                error="evaluated configuration",
            )
            assert not calls
            rows = query(
                """
                CREATE TABLE binary_cases AS
                SELECT IF(i%2=0,'urgent ','normal ') || i AS input, i%2=0 AS expected,
                       IF(i<10,'dev','holdout') AS split FROM range(20) s(i);
                SELECT * FROM ai_eval('binary_cases', task:='decision', prompt:='Urgent?',
                    models:=['gemini/gemini-decision-1','openai/gpt-6-luna']) ORDER BY selected DESC;
            """
            )
            assert rows[0]["model"] == "gpt-6-luna" and rows[0]["selected"] and len(calls) == 30, rows
            decision_run = rows[0]["run_id"]
            rows = query("SELECT ai_auto('binary_cases','urgent shipment') AS r;")
            assert rows[0]["r"]["value"] == "true" and len(calls) == 1, rows
            rows = query(
                "SELECT ai_decide('urgent pay', {rush:'Urgent?'},model:='auto',eval:='binary_cases',return_result:=true) AS r;"
            )
            assert (
                rows[0]["r"]["value"]["rush"] == 0.8 and rows[0]["r"]["model"] == "gpt-6-luna" and len(calls) == 1
            ), rows
            # ai_enrich uses the model that the evaluation selected.
            rows = query(
                """
                CREATE TABLE orders AS SELECT 1 AS id, 'urgent pay' AS note;
                FROM ai_enrich('orders', key := 'id', input := 'note', task := 'decide', questions := {rush: 'Urgent?'},
                    model := 'auto', eval := 'binary_cases', target := 'order_flags');
                SELECT value.rush AS rush, model FROM order_flags;
            """
            )
            assert rows == [{"rush": 0.8, "model": "gpt-6-luna"}] and len(calls) == 1, (rows, calls)
            query(
                "SELECT ai_decide('never', {rush:'Different?'},model:='auto',eval:='binary_cases');",
                error="exact question",
            )
            assert not calls
            rows = query("SELECT * FROM ai_eval('binary_cases',threshold:=0.95);")
            assert not calls and not any(r['selected'] for r in rows), rows
            rows = query(
                "SELECT count(*) n FROM ai_eval_details('binary_cases') WHERE probability = 0.8 AND actual='false';"
            )
            assert rows[0]["n"] == 10, rows
            assert not calls
            rows = query(
                f"""
                SELECT ai_auto('binary_cases','urgent stock',run_id:='{decision_run}') AS r,
                       ai_decide('urgent pay', {{rush:'Urgent?'}},model:='auto',eval:='binary_cases',eval_run:='{decision_run}') d;
            """
            )
            assert len(calls) == 2 and rows[0]["r"]["value"] == "true" and rows[0]["d"]["rush"] == 0.8, rows
            query(
                f"SELECT ai_decide('private', {{rush:'Wrong?'}},model:='auto',eval:='binary_cases',eval_run:='{decision_run}');",
                error="exact question",
            )
            assert not calls
            # A saved route must not get stuck in a prepared statement. New cases
            # are considered once per statement, even with session caching enabled.
            rows = query(
                """
                SET duckdb_ai_cache=true;
                PREPARE serve AS SELECT ai_complete('accept cached',model:='auto',eval:='triage') v;
                EXECUTE serve;
                INSERT INTO triage VALUES (21,'deny added','no','dev','standard',false,'verified');
                EXECUTE serve;
                EXECUTE serve;
            """
            )
            assert rows == [{"v": "yes"}] and len(calls) == 7, (rows, calls)
            assert sum('deny added' in t for _, t, _ in calls) == 6, calls
            rows = query("SELECT * FROM ai_eval('triage',auto_refresh:=false);")
            assert not calls
            query(
                "UPDATE triage SET input='deny edited' WHERE case_id=21; SELECT ai_auto('triage','never dispatch');",
                error="Evaluation data changed",
            )
            assert not calls
            rows = query("SELECT * FROM ai_eval('triage',auto_refresh:=true);")
            assert len(calls) == 6 and all("deny edited" in t for _, t, _ in calls)
            rows = query("SELECT count(*) n FROM ai_eval_slices('triage') WHERE slice='rare' AND pass_all_k=0;")
            assert rows[0]['n'] > 0, rows
            rows = query("SELECT * FROM ai_eval('triage', min_lower_bound:=0.99);")
            assert not calls and any(r["reason"] == "holdout: confidence bound" for r in rows), rows
            rows = query("SELECT * FROM ai_eval('triage',dry_run:=true, revision:='unseen');")
            assert not calls and all(r['max_new_calls'] == 96 for r in rows), rows
            query("SELECT ai_auto('triage','do not send');", error="No qualified model")
            assert not calls
            # Failed responses never enter the durable cache. Repeat only failed or newly reached trials.
            rows = query(
                """
                SET duckdb_ai_retry_count=0; -- the default would recover from the brief failure by itself
                CREATE TABLE retry_cases AS SELECT * FROM (VALUES
                    ('retry accept','yes','dev'),('deny','no','dev'),('accept test','yes','holdout')
                ) t(input,expected,split);
                SELECT * FROM ai_eval('retry_cases',models:=['openai/flaky'], cost_per_1000:=MAP {'openai/flaky':0.1},
                    min_cases:=1,min_lower_bound:=0);
            """
            )
            assert rows[0]["reason"] == "incomplete answers" and len(calls) == 2, rows
            rows = query("SELECT * FROM ai_eval('retry_cases');")
            assert rows[0]["selected"] and rows[0]["reused"] == 1 and len(calls) == 2, rows
            rows = query("SELECT * FROM ai_eval_details('retry_cases') WHERE error IS NOT NULL;")
            assert len(rows) == 1 and rows[0]["actual"] is None, rows
            rows = query("SELECT * FROM ai_eval('retry_cases', models:=['openai/unpriced']);")
            assert rows[0]['reason'] == 'unknown cost' and not rows[0]['selected'], rows
            rows = query(
                "SELECT * FROM ai_eval('retry_cases',models:=['openai/unstable'],trials:=2,cost_per_1000:=MAP {'openai/unstable':0});"
            )
            assert rows[0]['pass_at_k'] == 1 and rows[0]['pass_all_k'] == 0 and rows[0]['accuracy'] == 0.5, rows
            assert not rows[0]['selected']
            # Simulate several chunks of durable predictions without sending thousands of requests.
            # Only the two seed calls go over loopback. Reverse storage order and leave one hole per split.
            rows = query(
                """
              CREATE TABLE many AS SELECT 'deny '||i AS input, 'no' AS expected,
                    IF(i%2=0,'dev','holdout') AS split FROM range(2) s(i);
              SELECT * FROM ai_eval('many', models:=['openai/gpt-6-luna'], min_cases:=1, min_lower_bound:=0);
            """
            )
            assert len(calls) == 2 and rows[0]["selected"]
            pinned = rows[0]["run_id"]
            rows = query(
                """
              INSERT INTO many SELECT 'deny '||i,'no',IF(i%2=0,'dev','holdout') FROM range(2,4500) s(i);
              INSERT INTO ai_eval_outputs
              SELECT 'many', (SELECT left(request_key,64) FROM ai_eval_outputs WHERE eval_name='many' LIMIT 1)
                  || sha256(length(input)::VARCHAR||':'||input) || trial, 'no', NULL, 5,1,0,0,1
              FROM many CROSS JOIN range(1,3) t(trial)
              WHERE (trial=2 OR input NOT IN ('deny 0','deny 1'))
                AND NOT (trial=2 AND input IN ('deny 4120','deny 4021')) ORDER BY input DESC, trial DESC;
              SELECT * FROM ai_eval('many',trials:=2,max_calls:=2,dry_run:=true);
            """
            )
            assert not calls and rows[0]['dev_pending'] == rows[0]['holdout_pending'] == 1, rows
            rows = query("SELECT * FROM ai_eval('many',trials:=2,max_calls:=2);")
            assert rows[0]["selected"] and rows[0]["reused"] == 8998 and len(calls) == 2, rows
            assert sorted(t for _, t, _ in calls) == ['deny 4021', 'deny 4120']
            rows = query(f"DROP TABLE many; SELECT ai_auto('many','deny pinned',run_id:='{pinned}') AS r;")
            assert rows[0]["r"]["value"] == "no" and len(calls) == 1, rows
            query("SELECT ai_auto('many','private');", error="committed table")
            assert not calls
        if library:
            calls.clear()
            concurrent(library, base + "/v1")
            assert len(calls) == 24, [(m, t) for m, t, _ in calls]
    finally:
        server.shutdown()
        thread.join(timeout=5)
        server.server_close()
    print("Incremental eval and auto routing smoke passed")


def concurrent(library, base):
    # Two connections entering the same use case must share one refresh.
    db = ctypes.CDLL(str(library.resolve()))
    ptr = ctypes.c_void_p
    db.duckdb_open.argtypes = [ctypes.c_char_p, ctypes.POINTER(ptr)]
    db.duckdb_connect.argtypes = [ptr, ctypes.POINTER(ptr)]
    db.duckdb_query.argtypes = [ptr, ctypes.c_char_p, ptr]
    db.duckdb_disconnect.argtypes = [ctypes.POINTER(ptr)]
    db.duckdb_close.argtypes = [ctypes.POINTER(ptr)]
    handle = ptr()
    connections = []

    def sql(index, statement):
        return db.duckdb_query(connections[index], statement.encode(), None)

    try:
        assert db.duckdb_open(None, ctypes.byref(handle)) == 0
        for _ in range(2):
            con = ptr()
            assert db.duckdb_connect(handle, ctypes.byref(con)) == 0
            connections.append(con)
        assert (
            sql(
                0,
                f"""
            LOAD ai;
            SET threads=4;
            SET duckdb_ai_max_concurrent_requests=2;
            CREATE SECRET eval_mock (TYPE duckdb_ai, AI_PROVIDER 'openai', BASE_URL '{base}', API_KEY 'mock');
            CREATE TABLE sample AS
            SELECT 'deny '||i AS input, 'no' AS expected, IF(i<10,'dev','holdout') AS split
            FROM range(20) s(i);
            SELECT * FROM ai_eval('sample',models:=['openai/gpt-6-luna']);
            INSERT INTO sample VALUES ('accept new1','yes','dev'),('accept new2','yes','holdout');
        """,
            )
            == 0
        )
        barrier = threading.Barrier(2)

        def serve(index):
            barrier.wait(timeout=5)
            return sql(index, "SELECT IF(ai_auto('sample','accept now').value='yes',1,error('bad answer'));")

        with ThreadPoolExecutor(max_workers=2) as pool:
            futures = [pool.submit(serve, i) for i in range(2)]
            assert all(f.result(timeout=20) == 0 for f in futures)
        assert sql(0, "SELECT IF(count(*)=2,1,error('duplicate run')) FROM ai_eval_runs;") == 0
    finally:
        for con in connections:
            db.duckdb_disconnect(ctypes.byref(con))
        if handle:
            db.duckdb_close(ctypes.byref(handle))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    parser.add_argument("--library", type=Path)
    args = parser.parse_args()
    run(args.duckdb.resolve(), args.library)
