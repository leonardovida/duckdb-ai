#!/usr/bin/env python3
"""Pin model-call counts for chained steps and run the chaining cookbook against a mock provider."""
import json
import os
import re
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

# Keep the DuckDB CLI on its default box output when a coding agent runs these tests.
os.environ["DUCKDB_AGENT_MODE"] = "0"

ROOT = Path(__file__).resolve().parents[2]
TRANSLATIONS = {
    "Le paiement a été débité deux fois.": "The payment was charged twice.",
}


def run(duckdb_path):
    calls = []
    failed_once = set()
    lock = threading.Lock()

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def reply(self, status, payload):
            data = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            if self.path.endswith("/systemone"):
                state = body["state"]
                with lock:
                    calls.append(("decide", state))
                technical = "down" in state
                answers = {}
                for key, question in body["questions"].items():
                    if question["type"] == "noul":
                        answers[key] = {"type": "noul", "noul": 0.9 if technical else 0.1}
                    else:
                        labels = list(question["criteria"])
                        choice = "technical" if technical else "billing"
                        answers[key] = {
                            "type": "choice",
                            "choice": choice,
                            "confidence": 0.8,
                            "probabilities": {label: float(label == choice) for label in labels},
                        }
                self.reply(200, {"model": body["model"], "answers": answers, "usage": {"input_tokens": 10}})
                return
            prompt = body["messages"][-1]["content"]
            if prompt.startswith("Translate this support ticket"):
                text = prompt.split(": ", 1)[1]
                with lock:
                    calls.append(("translate", text))
                    fail = "billing email" in text and text not in failed_once
                    if fail:
                        failed_once.add(text)
                if fail:
                    self.reply(400, {"error": {"message": "mock rejected the request"}})
                    return
                content = TRANSLATIONS.get(text, text)
            elif "fail-me" in prompt:
                with lock:
                    calls.append(("chat", prompt))
                self.reply(400, {"error": {"message": "mock rejected the request"}})
                return
            elif prompt.startswith("new "):
                # Every reply is different.
                with lock:
                    calls.append(("chat", prompt))
                    number = len(calls)
                content = json.dumps({"first": number, "second": number}) if "response_format" in body else str(number)
            else:
                kind = "summarize" if body["messages"][0]["role"] == "system" else "chat"
                with lock:
                    calls.append((kind, prompt))
                content = "Escalate: dashboard outage." if kind == "summarize" else "ok:" + prompt
            self.reply(
                200,
                {
                    "choices": [{"message": {"role": "assistant", "content": content}}],
                    "usage": {"prompt_tokens": 5, "completion_tokens": 3, "total_tokens": 8},
                },
            )

    class Server(ThreadingHTTPServer):
        # Windows refuses a connection if this many are already waiting. The default is 5.
        request_queue_size = 128

    server = Server(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f"http://127.0.0.1:{server.server_port}"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_", "OLLAMA_"))}
    env.update(
        DUCKDB_AI_PROVIDER="openai",
        OPENAI_API_KEY="chain-mock-key",
        OPENAI_BASE_URL=base + "/v1",
        OLLAMA_BASE_URL=base,
    )

    def execute(sql, database=":memory:"):
        return subprocess.run(
            [str(duckdb_path), "-unsigned", "-batch", "-bail", "-json", database],
            input="LOAD ai; " + sql,
            text=True,
            capture_output=True,
            env=env,
            timeout=60,
        )

    def query_all(sql, database=":memory:"):
        process = execute(sql, database)
        assert process.returncode == 0, process.stderr
        output = process.stdout.strip()
        results = []
        while output:
            rows, end = json.JSONDecoder().raw_decode(output)
            results.append(rows)
            output = output[end:].lstrip()
        return results

    def query(sql, database=":memory:"):
        results = query_all(sql, database)
        return results[-1] if results else []

    def count(sql, kind="chat"):
        calls.clear()
        query(sql)
        return sum(1 for call_kind, _ in calls if call_kind == kind)

    def check_calls(setup, queries):
        """Compare the rows of each query with those of a macro that needs no model, and count the calls."""
        # A call with a prompt of its own ends each query.
        statements = setup + "".join(f"{select}; SELECT MODEL('end'); " for select, _ in queries)
        calls.clear()
        results = query_all(statements.replace("MODEL(", "ai_complete("))[::2]
        right_results = query_all(statements.replace("MODEL(", "reply("))[::2]
        assert len(results) == len(right_results) == len(queries), (len(results), len(right_results))
        prompts = [prompt for _, prompt in calls]
        for (select, expected), rows, right_rows in zip(queries, results, right_results):
            end = prompts.index("end")
            assert end == expected, (select, end)
            prompts = prompts[end + 1 :]
            assert sorted(map(json.dumps, rows)) == sorted(map(json.dumps, right_rows)), (select, rows, right_rows)

    try:
        # NULL inputs never call the model.
        assert count("SELECT ai_complete(x) FROM (VALUES (NULL::VARCHAR), (NULL)) t(x);") == 0
        # Rows that failed upstream are not sent to the next step.
        calls.clear()
        query(
            """
            CREATE TABLE step1 AS SELECT i, ai_try_complete(p) AS s
            FROM (VALUES (1, 'a'), (2, 'fail-me'), (3, 'b')) t(i, p);
            SELECT i, ai_complete('next ' || s.response) AS r FROM step1;
        """
        )
        assert sum(not prompt.startswith("next ") for _, prompt in calls) == 3, calls
        assert sum(prompt.startswith("next ") for _, prompt in calls) == 2, calls
        # CASE calls only the rows that take the branch.
        assert count("SELECT CASE WHEN i % 2 = 0 THEN ai_complete('x' || i) END FROM range(4) t(i);") == 2
        # A WHERE filter runs before the model call.
        assert count("SELECT ai_complete('x' || i) FROM range(4) t(i) WHERE i < 1;") == 1
        # In one WHERE clause the model sees only the rows that pass the other conditions, in either order.
        rows = "FROM (SELECT i, 2 * i AS j, i::VARCHAR AS k FROM range(40) t(i)) WHERE "
        for condition in ("i % 10 = 0", "i % 40 < 4", "NOT (j % 80 > 6)", "k::INTEGER = i AND k::INTEGER % 10 = 0"):
            for clause in (f"{condition} AND ai_complete(k) <> ''", f"ai_complete(k) <> '' AND {condition}"):
                assert count(f"SELECT count(*) {rows}{clause};") == 4, clause
        # The model sees only the rows that the query returns, also when a view or a subquery calls it.
        tickets = (
            "CREATE TABLE tickets AS SELECT i AS id, i % 4 AS team, 'x' || i AS body FROM range(40) t(i); "
            "CREATE VIEW answers AS SELECT *, ai_complete(body) AS answer FROM tickets; "
        )
        for select, ids in (
            ("SELECT id, ai_complete(body) AS answer FROM tickets ORDER BY id DESC LIMIT 3", [39, 38, 37]),
            (
                "SELECT id, list_transform([body], lambda x: ai_complete(x))[1] AS answer FROM tickets ORDER BY id LIMIT 2",
                [0, 1],
            ),
            ("FROM answers ORDER BY id LIMIT 2 OFFSET 10", [10, 11]),
            ("FROM answers LIMIT 2 OFFSET 10", [10, 11]),
            ("FROM answers WHERE team = 1 ORDER BY id LIMIT 2", [1, 5]),
            ("FROM (SELECT *, upper(answer) AS loud FROM answers) ORDER BY id LIMIT 2", [0, 1]),
            ("SELECT DISTINCT ON (team) * FROM answers ORDER BY team, id", [0, 1, 2, 3]),
            (
                "FROM answers QUALIFY row_number() OVER (PARTITION BY team ORDER BY id DESC) = 1 ORDER BY id",
                [36, 37, 38, 39],
            ),
            ("FROM answers WHERE id IN (SELECT 10 * i FROM range(3) t(i)) ORDER BY id", [0, 10, 20]),
            (
                "SELECT i AS id, (SELECT answer FROM answers WHERE team = i ORDER BY id LIMIT 1) AS answer FROM range(4) t(i)",
                [0, 1, 2, 3],
            ),
            ("SELECT * FROM (SELECT * FROM answers) USING SAMPLE 3 ROWS", ["any"] * 3),
        ):
            calls.clear()
            rows = query(f"{tickets}{select};")
            assert len(calls) == len(rows) == len(ids), (select, len(calls), rows)
            assert ids[0] == "any" or [row["id"] for row in rows] == ids, (select, rows)
            assert all(row["answer"] == f"ok:x{row['id']}" for row in rows), (select, rows)
        # The rows that the query returns depend on these answers, so the model sees all rows.
        for select in (
            "SELECT id FROM answers ORDER BY length(answer), id LIMIT 2",
            "SELECT id FROM (SELECT id, unnest([answer, answer]) AS part FROM answers) ORDER BY part, id LIMIT 1",
            "SELECT id FROM answers WHERE answer IN ('ok:x0', 'ok:x1') ORDER BY id LIMIT 100%",
            "SELECT id FROM answers WHERE answer IN ('ok:x0', 'ok:x1') ORDER BY id OFFSET 0",
        ):
            calls.clear()
            assert query(f"{tickets}{select};") in ([{"id": 0}], [{"id": 0}, {"id": 1}]), select
            assert len(calls) == 40, (select, len(calls))
        # When a LIMIT needs a few matches, the model sees 16 rows first and then blocks that double in size. Before that,
        # DuckDB sorts the rows.
        due = "(SELECT *, CASE WHEN id = 7 THEN 'soon' ELSE id::VARCHAR END AS due FROM tickets)"
        for select, ids, expected in (
            ("SELECT id FROM tickets WHERE ai_complete(body) = 'ok:x5' LIMIT 1", [5], 16),
            ("SELECT id FROM tickets WHERE ai_complete(body) = 'ok:x20' LIMIT 1", [20], 16 + 32),
            ("SELECT id FROM tickets WHERE ai_complete(body) <> '' LIMIT 20 OFFSET 10", list(range(10, 30)), 30),
            ("SELECT id FROM answers WHERE answer = 'ok:x5' LIMIT 1", [5], 16),
            ("SELECT id FROM answers JOIN range(4) t(team) USING (team) WHERE answer = 'ok:x5' LIMIT 1", [5], 16),
            ("SELECT 1 AS id WHERE EXISTS (FROM answers WHERE answer = 'ok:x5')", [1], 16),
            ("SELECT id FROM tickets WHERE ai_complete(body) <> 'ok:x2998' ORDER BY id DESC LIMIT 2", [2999, 2997], 16),
            ("SELECT id FROM answers WHERE answer = 'ok:x2980' ORDER BY id DESC LIMIT 1", [2980], 16 + 32),
            ("SELECT id FROM answers WHERE answer <> '' ORDER BY team DESC, id LIMIT 2 OFFSET 20", [83, 87], 22),
            ("SELECT id FROM (FROM tickets ORDER BY id DESC) WHERE ai_complete(body) <> '' LIMIT 1", [2999], 16),
            ("SELECT id FROM answers WHERE answer <> '' ORDER BY id DESC LIMIT 2100", list(range(2999, 899, -1)), 3000),
            (
                "SELECT id FROM (SELECT id, unnest(string_split(answer, ':')) AS part FROM answers) ORDER BY id DESC LIMIT 3",
                [2999, 2999, 2998],
                16,
            ),
            # The sort key of a row that the model rejects can be wrong.
            (f"SELECT id FROM {due} WHERE ai_complete(body) <> 'ok:x7' ORDER BY due::INTEGER DESC LIMIT 1", [2999], 16),
            ("SELECT count(*) AS id FROM (FROM answers WHERE answer <> '' ORDER BY random() LIMIT 5)", [5], 16),
            (
                "SELECT (count(*) = 5 AND list(r) = list_sort(list(r)))::INTEGER AS id "
                "FROM (SELECT random() AS r FROM answers WHERE answer <> '' ORDER BY r LIMIT 5)",
                [1],
                3000,
            ),
            # The query does not read a table after it has enough rows.
            ("SELECT id FROM (FROM answers UNION ALL FROM answers) WHERE answer <> '' LIMIT 3", [0, 1, 2], 16),
            (
                "SELECT i % 1 AS id FROM range(2990, 3010) r(i) LEFT JOIN tickets ON id = i "
                "WHERE ai_complete(coalesce(body, 'none')) <> '' LIMIT 3",
                [0, 0, 0],
                10,
            ),
        ):
            calls.clear()
            rows = query(f"{tickets.replace('range(40)', 'range(3000)')}{select};")
            assert rows == [{"id": i} for i in ids], (select, rows)
            assert len(calls) == expected, (select, len(calls))
        # Each thread would read another part of a large table and pay for enough rows of its own.
        for select, ids in (
            ("SELECT id FROM answers WHERE answer <> '' LIMIT 20", list(range(20))),
            ("SELECT id FROM answers WHERE answer <> '' ORDER BY id DESC LIMIT 20", list(range(249999, 249979, -1))),
        ):
            calls.clear()
            rows = query(f"SET threads = 4; {tickets.replace('range(40)', 'range(250000)')}{select};")
            assert rows == [{"id": i} for i in ids], (select, rows)
            assert len(calls) == 20, (select, len(calls))

        # Conditions that need no model run first, also when they read another table.
        others = (
            f"{tickets}CREATE TABLE done AS SELECT * FROM range(37) t(id); "
            "CREATE TABLE settings AS SELECT 'Is it urgent? ' AS question, 2 AS length, false AS enabled; "
            "CREATE TABLE prompts AS SELECT i AS version, 'question ' || i AS question FROM range(3) t(i); "
            "CREATE TABLE pages AS SELECT * FROM (VALUES ('12'), ('abc')) t(page); "
            "CREATE VIEW steps AS WITH base AS (FROM tickets), final AS (SELECT id, team, ai_complete(body) AS answer "
            "FROM base) FROM final; "
            "CREATE VIEW joined AS WITH base AS (FROM tickets) SELECT id, team, ai_complete(body) AS answer FROM base "
            "WHERE id IN (SELECT id FROM base); "
        )
        condition = "ai_complete(body) <> ''"
        latest = "id = (SELECT max(id) FROM tickets t WHERE t.team = {}.team)"
        for select, ids in (
            (f"SELECT id FROM tickets WHERE {condition} AND id IN (SELECT 10 * i FROM range(3) t(i))", [0, 10, 20]),
            (f"SELECT id FROM tickets WHERE {condition} AND id NOT IN (FROM done)", [37, 38, 39]),
            (
                f"SELECT id FROM tickets WHERE {condition} AND NOT EXISTS (FROM done WHERE done.id = tickets.id)",
                [37, 38, 39],
            ),
            (
                f"SELECT tickets.id FROM tickets LEFT JOIN done USING (id) WHERE done.id IS NULL AND {condition}",
                [37, 38, 39],
            ),
            (f"SELECT id FROM tickets WHERE {condition} AND id > (SELECT max(id) FROM done)", [37, 38, 39]),
            (f"SELECT id FROM tickets WHERE {condition} AND {latest.format('tickets')}", [36, 37, 38, 39]),
            (f"DELETE FROM tickets WHERE {condition} AND id NOT IN (FROM done) RETURNING id", [37, 38, 39]),
            ("SELECT id FROM answers WHERE answer <> '' AND id NOT IN (FROM done)", [37, 38, 39]),
            (f"SELECT id, answer FROM answers WHERE {latest.format('answers')}", [36, 37, 38, 39]),
            # The views have common table expressions.
            (f"SELECT id, answer FROM steps WHERE answer <> '' AND {latest.format('steps')}", [36, 37, 38, 39]),
            ("SELECT id, answer FROM joined LIMIT 3", [0, 1, 2]),
            ("SELECT id, answer FROM joined ORDER BY id DESC LIMIT 3", [37, 38, 39]),
            # The prompt or the threshold is in another table.
            (
                "SELECT id FROM tickets WHERE ai_complete((SELECT question FROM settings) || body) <> '' "
                "AND id NOT IN (FROM done)",
                [37, 38, 39],
            ),
            (
                "SELECT id FROM tickets WHERE length(ai_complete(body)) > (SELECT length FROM settings) "
                "AND id NOT IN (FROM done)",
                [37, 38, 39],
            ),
            (
                "SELECT id FROM tickets, (SELECT question FROM prompts ORDER BY version DESC LIMIT 1) "
                "WHERE ai_complete(question || body) <> '' AND id NOT IN (FROM done)",
                [37, 38, 39],
            ),
            # These conditions rule out all rows.
            (f"SELECT id FROM tickets WHERE (SELECT enabled FROM settings) AND {condition}", []),
            (f"SELECT id FROM tickets WHERE {condition} AND EXISTS (FROM settings WHERE enabled)", []),
            (f"SELECT id FROM tickets WHERE {condition} AND (SELECT count(*) FROM done) < 10", []),
            ("SELECT id, answer FROM answers WHERE (SELECT enabled FROM settings)", []),
        ):
            calls.clear()
            rows = query(f"{others}{select};")
            assert sorted(row["id"] for row in rows) == ids, (select, rows)
            assert len(calls) == len(ids), (select, len(calls))
            assert all(row.get("answer", f"ok:x{row['id']}") == f"ok:x{row['id']}" for row in rows), (select, rows)
        for select, value, expected in (
            # A correlated subquery reads the answers of a common table expression, which still has one call per row.
            (
                "WITH a AS NOT MATERIALIZED (FROM answers) SELECT count(*) AS n FROM a "
                "WHERE EXISTS (FROM done WHERE done.id = length(a.answer))",
                40,
                40,
            ),
            # One call for the single row of the other table.
            (
                "SELECT count(*) AS n FROM tickets, (SELECT max(question) AS question FROM prompts) "
                "WHERE ai_complete(question) = 'ok:question ' || team",
                10,
                1,
            ),
            (
                "SELECT count(*) AS n FROM (SELECT 1 AS team LIMIT 1) a, LATERAL (SELECT ai_complete(body) AS answer "
                "FROM tickets WHERE tickets.team = a.team)",
                10,
                10,
            ),
            # The prompt reads no column of the rows that are left.
            (
                "SELECT count(*) AS n FROM tickets WHERE ai_complete('ping') = 'ok:ping' "
                "AND NOT EXISTS (FROM done WHERE done.id = tickets.id)",
                3,
                3,
            ),
            # A cast that needs the model condition still runs after it.
            (
                "SELECT count(*) AS n FROM pages WHERE ai_complete(page) = 'ok:12' "
                "AND EXISTS (FROM done WHERE id = page::INTEGER)",
                1,
                2,
            ),
            (
                "SELECT count(*) AS n FROM pages WHERE ai_complete(page) = 'ok:12' "
                "AND page::INTEGER > (SELECT min(id) FROM done)",
                1,
                2,
            ),
        ):
            calls.clear()
            assert query(f"{others}{select};") == [{"n": value}], select
            assert len(calls) == expected, (select, len(calls))
        # A join condition calls once per row, although DuckDB checks it for each pair of rows. Only rows that pass the
        # other conditions with a row of the other table need a call.
        joins = (
            f"{tickets}CREATE TABLE buckets AS SELECT * FROM (VALUES (0, 4, 'low'), (5, 9, 'high')) t(low, high, name); "
            "CREATE TABLE rules AS SELECT * FROM (VALUES (1, '1'), (1, '21'), (9, 'x')) t(team, word); "
            "CREATE TABLE periods AS SELECT * FROM (VALUES (2, 5, 1), (4, 10, 1), (6, 9, 2)) t(first, last, team); "
            "CREATE TABLE pages AS SELECT * FROM (VALUES (3, '12'), (99, 'abc')) t(id, page); "
            "CREATE TABLE notes AS SELECT i AS id, i % 4 AS team, CASE WHEN i < 4000 THEN i::VARCHAR ELSE 'none' END AS code "
            "FROM range(5000) t(i); "
            "CREATE TABLE nodes AS SELECT i AS id, CASE WHEN i > 0 THEN (i - 1) // 2 END AS parent FROM range(15) t(i); "
            "CREATE MACRO within(x, low, high) AS x >= low AND x <= high; "
        )
        # Every call gets another score, so a second call can put a row into 2 buckets or in none.
        score = "ai_complete('new ' || t.body)::INTEGER % 10"
        for select, row_count, expected in (
            (f"SELECT t.id, name FROM tickets t JOIN buckets ON {score} BETWEEN low AND high", 40, 40),
            (f"SELECT t.id, name FROM tickets t LEFT JOIN buckets ON {score} BETWEEN low AND high", 40, 40),
            (f"SELECT t.id, name FROM buckets, tickets t WHERE {score} BETWEEN low AND high", 40, 40),
            (f"SELECT t.id, name FROM tickets t JOIN buckets ON within({score}, low, high)", 40, 40),
            (f"SELECT t.id, name FROM tickets t ASOF JOIN buckets ON {score} >= low", 40, 40),
            (
                "SET asof_loop_join_threshold = 0; "
                f"SELECT t.id, name FROM tickets t ASOF JOIN buckets ON {score} >= low",
                40,
                40,
            ),
            (
                f"SELECT id, (SELECT name FROM buckets WHERE {score} BETWEEN low AND high) AS name FROM tickets t",
                40,
                40,
            ),
            (
                f"UPDATE tickets t SET body = name FROM buckets WHERE {score} BETWEEN low AND high RETURNING body AS name",
                40,
                40,
            ),
            # Other conditions run first, and an empty table needs no calls.
            (
                "SELECT t.id FROM tickets t LEFT JOIN rules r ON r.team = t.team AND ai_complete(t.body) LIKE '%' || word",
                41,
                10,
            ),
            (
                "SELECT t.id FROM tickets t JOIN rules r ON r.team = t.team AND ai_complete(t.body) = 'ok:x' || word",
                2,
                10,
            ),
            (
                "SELECT t.id, first FROM tickets t LEFT JOIN periods p "
                "ON t.id BETWEEN first AND last AND p.team = t.team AND ai_complete(t.body) <> ''",
                41,
                3,
            ),
            (
                f"SELECT t.id FROM tickets t LEFT JOIN (FROM buckets WHERE name = '') ON {score} BETWEEN low AND high",
                40,
                0,
            ),
            (
                "SELECT a.id FROM tickets a JOIN tickets b ON a.id = b.id + 36 "
                "AND contains(ai_complete(a.body), ai_complete(b.body))",
                1,
                8,
            ),
            # DuckDB stops reading the notes when there is no rule, so the casts do not fail on the last ones.
            (
                "SELECT n.id FROM (SELECT id, team, code::INTEGER AS code FROM notes) n JOIN "
                "(FROM rules WHERE word = 'none') r ON r.team = n.team AND contains(ai_complete(word), code::VARCHAR)",
                0,
                0,
            ),
            (
                "SELECT n.id FROM notes n JOIN (FROM rules WHERE word = 'none') r "
                "ON r.team = n.team AND n.code::INTEGER > 3 AND contains(ai_complete(word), n.code)",
                0,
                0,
            ),
            (
                "SELECT n.id FROM (SELECT id, team, (id // 32)::TINYINT AS page FROM notes) n JOIN "
                "(FROM rules WHERE word = 'none') r ON r.team = n.team AND contains(ai_complete(word), page::VARCHAR)",
                0,
                0,
            ),
            (
                "SELECT n.id FROM (SELECT id, team, regexp_matches('1', replace(code, 'none', '[')) AS found FROM notes) n "
                "JOIN (FROM rules WHERE word = 'none') r ON r.team = n.team AND contains(ai_complete(word), found::VARCHAR)",
                0,
                0,
            ),
            (
                "SELECT n.id FROM notes n LEFT JOIN (FROM rules WHERE word = 'none') r "
                "ON r.team = n.code::INTEGER AND contains(ai_complete(word), n.code)",
                5000,
                0,
            ),
            # DuckDB checks these casts only for rows with the same id.
            (
                "SELECT t.id FROM tickets t FULL JOIN pages p "
                "ON p.id = t.id AND page::INTEGER > 3 AND ai_complete(t.body) <> ''",
                41,
                1,
            ),
            (
                "SELECT t.id FROM tickets t FULL JOIN pages p "
                "ON p.id = t.id AND (p.id * 2)::TINYINT > 3 AND ai_complete(t.body) <> ''",
                41,
                1,
            ),
            # The join can stop early, and a recursive query joins only the rows of its last step.
            ("SELECT t.id FROM tickets t JOIN buckets ON length(ai_complete(t.body)) + low < 9 LIMIT 3", 3, 16),
            (
                "WITH RECURSIVE tree AS (SELECT id, 0 AS level FROM nodes WHERE parent IS NULL UNION ALL "
                "SELECT nodes.id, level + 1 FROM tree JOIN nodes ON parent = tree.id "
                "AND NOT contains(ai_complete('node ' || nodes.id), level || '?')) SELECT id FROM tree",
                15,
                14,
            ),
        ):
            calls.clear()
            rows = query(f"{joins}{select};")
            assert len(rows) == row_count, (select, len(rows))
            assert len(calls) == expected, (select, len(calls))
            assert all(row.get("name", "") is not None for row in rows), (select, rows)
        # Rows of a table that a join drops need no call. This holds for both tables, and for groups and set operations.
        partners = (
            f"{others}CREATE TABLE teams AS SELECT * FROM (VALUES (0, 'IT', 1), (1, 'US', 1), (2, 'FR', 2)) t(team, country, zone); "
            "CREATE TABLE zones AS SELECT * FROM (VALUES (1, 'south'), (2, 'north')) t(zone, name); "
            "CREATE TABLE visits AS SELECT i AS id, CASE WHEN i % 5 < 4 THEN (i * 7) % 40 END AS ticket FROM range(30) t(i); "
            "CREATE TABLE refs AS SELECT * FROM (VALUES (1, 'a'), (NULL, 'b'), (50, 'c'), (60, 'd')) t(ticket, word); "
            "CREATE VIEW summaries AS SELECT team, ai_agg(body, 'sum up') AS answer FROM tickets GROUP BY team; "
            "CREATE VIEW everything AS SELECT id, team, ai_complete(body) AS answer FROM tickets UNION ALL "
            "SELECT id + 100, id % 4, ai_complete('visit ' || id) FROM visits; "
        )
        italian = list(range(0, 40, 4))
        for select, ids, expected in (
            (f"SELECT id FROM tickets JOIN teams USING (team) WHERE country = 'IT' AND {condition}", italian, 10),
            ("SELECT id, answer FROM answers JOIN teams USING (team) WHERE country = 'IT'", italian, 10),
            (
                f"SELECT id FROM tickets JOIN teams USING (team) JOIN zones USING (zone) WHERE name = 'north' AND {condition}",
                list(range(2, 40, 4)),
                10,
            ),
            ("SELECT id, answer FROM answers WHERE team IN (SELECT team FROM teams WHERE country = 'IT')", italian, 10),
            (
                f"DELETE FROM tickets t USING teams WHERE t.team = teams.team AND country = 'IT' AND {condition} RETURNING id",
                italian,
                10,
            ),
            # The second table of a LEFT JOIN, and subqueries.
            (
                "SELECT v.id FROM visits v LEFT JOIN answers a ON a.id = ticket WHERE v.id < 3 AND a.answer <> ''",
                [0, 1, 2],
                3,
            ),
            (
                "SELECT v.id, a.answer FROM visits v LEFT JOIN answers a ON a.id = ticket WHERE v.id IN (3, 4)",
                [3, 4],
                1,
            ),
            (
                f"SELECT id FROM visits WHERE id < 5 AND ticket IN (SELECT id FROM tickets WHERE {condition})",
                [0, 1, 2, 3],
                4,
            ),
            (
                f"SELECT id FROM visits v WHERE id < 5 AND EXISTS (FROM tickets t WHERE t.id = ticket AND {condition})",
                [0, 1, 2, 3],
                4,
            ),
            (
                f"SELECT id FROM visits v WHERE id < 5 AND NOT EXISTS (FROM tickets t WHERE t.id = ticket AND {condition})",
                [4],
                4,
            ),
            (
                f"SELECT id FROM visits v ANTI JOIN (FROM tickets WHERE {condition}) t ON t.id = ticket WHERE id < 5",
                [4],
                4,
            ),
            # A NULL in the subquery or in the key changes what IN returns, so these rows get a call too.
            (
                "SELECT id FROM tickets WHERE id < 3 AND id NOT IN (SELECT ticket FROM refs WHERE ai_complete(word) <> '')",
                [],
                2,
            ),
            (
                "SELECT id FROM tickets WHERE id < 3 AND id NOT IN (SELECT ticket FROM refs WHERE ai_complete(word) = 'ok:a')",
                [0, 2],
                2,
            ),
            (
                "SELECT id FROM tickets WHERE id < 3 "
                "AND (id IN (SELECT ticket FROM refs WHERE ai_complete(word) <> '')) IS NULL",
                [0, 2],
                2,
            ),
            (
                "SELECT id FROM visits WHERE id < 5 AND ticket NOT IN (SELECT ticket FROM refs WHERE ai_complete(word) = 'x')",
                [0, 1, 2, 3, 4],
                4,
            ),
            # Rows with a partner are the ones that NOT IN and ANTI drop.
            (
                "SELECT id FROM answers WHERE id NOT IN (SELECT ticket FROM visits WHERE id < 3) AND answer <> ''",
                [i for i in range(40) if i not in (0, 7, 14)],
                37,
            ),
            # One call per group that is needed.
            ("SELECT team AS id, answer FROM summaries JOIN teams USING (team) WHERE country = 'IT'", [0], 1),
            ("SELECT team AS id, answer FROM summaries WHERE team NOT IN (SELECT team FROM teams)", [3], 1),
            (
                "SELECT team AS id, answer FROM (SELECT team, max(ai_complete(body)) AS answer FROM tickets GROUP BY team) "
                "JOIN teams USING (team) WHERE country = 'IT'",
                [0],
                10,
            ),
            (
                "SELECT id, answer FROM everything JOIN teams USING (team) WHERE country = 'IT'",
                italian + list(range(100, 130, 4)),
                18,
            ),
            (
                "SELECT id, answer FROM (FROM answers QUALIFY row_number() OVER (PARTITION BY team ORDER BY id) = 2) "
                "JOIN teams USING (team) WHERE country = 'IT'",
                [4],
                1,
            ),
            # The model rules out the page that the cast fails on.
            (
                "SELECT id FROM (FROM pages WHERE ai_complete(page) <> 'ok:abc') JOIN done ON id = page::INTEGER",
                [12],
                2,
            ),
            # A FULL JOIN returns all rows.
            (
                "SELECT coalesce(id, 40) AS id FROM answers FULL JOIN (FROM teams WHERE country = 'IT') USING (team) WHERE coalesce(answer, 'x') <> ''",
                list(range(40)),
                40,
            ),
        ):
            calls.clear()
            rows = query(f"{partners}{select};")
            assert sorted(row["id"] for row in rows) == ids, (select, rows)
            assert len(calls) == expected, (select, len(calls))
        # A LIMIT needs only the first rows of a table. DuckDB sorts after the join, so the model would see the rest too.
        twice = "(FROM teams UNION ALL FROM teams)"
        for select, ids, expected in (
            ("SELECT id, answer FROM answers JOIN teams USING (team) ORDER BY id DESC LIMIT 2", [38, 37], 2),
            (
                "SELECT id, answer FROM answers JOIN teams USING (team) ORDER BY team DESC, id LIMIT 2 OFFSET 1",
                [6, 10],
                3,
            ),
            ("SELECT id, answer FROM answers LEFT JOIN teams USING (team) ORDER BY id DESC LIMIT 2", [39, 38], 2),
            ("SELECT id, answer FROM teams RIGHT JOIN answers USING (team) ORDER BY id DESC LIMIT 2", [39, 38], 2),
            (
                "SELECT id, answer FROM answers JOIN teams USING (team) JOIN zones USING (zone) ORDER BY id DESC LIMIT 2",
                [38, 37],
                2,
            ),
            (f"SELECT id, answer FROM answers JOIN {twice} USING (team) ORDER BY id DESC LIMIT 3", [38, 38, 37], 3),
            (
                "SELECT a.id, answer FROM answers a ASOF JOIN done d ON a.id >= d.id ORDER BY a.id DESC LIMIT 2",
                [39, 38],
                2,
            ),
            ("SELECT id, answer FROM answers, range(3) ORDER BY id DESC LIMIT 4", [39, 39, 39, 38], 4),
            (
                "SELECT t.id, answer FROM tickets t LEFT JOIN answers a ON a.id = t.id - 2 ORDER BY t.id LIMIT 3",
                [0, 1, 2],
                1,
            ),
            ("SELECT id, answer FROM everything ORDER BY id DESC LIMIT 2", [129, 128], 4),
            ("SELECT id, answer FROM everything JOIN teams USING (team) ORDER BY id LIMIT 2", [0, 1], 4),
            (
                "SELECT id, answer FROM answers JOIN teams USING (team) ORDER BY id // 10 DESC, team, id LIMIT 2",
                [32, 36],
                2,
            ),
            (
                "SELECT id, answer FROM (SELECT * FROM answers ORDER BY id DESC) JOIN teams USING (team) ORDER BY id LIMIT 1",
                [0],
                1,
            ),
            # The other table can have the sort key. A ticket can have several partners, or none.
            ("SELECT id, answer FROM answers JOIN teams USING (team) ORDER BY country, id DESC LIMIT 2", [38, 34], 2),
            (
                "SELECT id, answer FROM answers LEFT JOIN teams USING (team) ORDER BY coalesce(country, 'AT'), id LIMIT 2",
                [3, 7],
                2,
            ),
            (
                "SELECT id, answer FROM answers JOIN (FROM teams UNION ALL SELECT team, 'A' || country, zone FROM teams) "
                "USING (team) ORDER BY country, id LIMIT 2 OFFSET 9",
                [38, 0],
                11,
            ),
            (
                "SELECT id, answer FROM answers JOIN teams USING (team) JOIN zones USING (zone) ORDER BY name, id LIMIT 2",
                [2, 6],
                2,
            ),
            ("SELECT id, answer FROM answers, refs ORDER BY word, id LIMIT 3", [0, 1, 2], 3),
            ("SELECT id, answer FROM everything JOIN teams USING (team) ORDER BY country, id LIMIT 2", [2, 6], 4),
            (
                "SELECT id, answer FROM (SELECT id, 2 AS team, 'old' AS answer FROM done UNION ALL SELECT id + 100, team, answer "
                "FROM answers) JOIN teams USING (team) ORDER BY country DESC, id LIMIT 3",
                [101, 105, 109],
                3,
            ),
            ("SELECT v.id, answer FROM visits v JOIN answers a ON a.id = ticket ORDER BY v.id LIMIT 3", [0, 1, 2], 3),
            (
                "SELECT team AS id, answer FROM (SELECT team, ai_complete(string_agg(answer, ' ' ORDER BY id)) AS answer "
                "FROM answers GROUP BY team) JOIN teams USING (team) ORDER BY country LIMIT 1",
                [2],
                31,
            ),
            # The model checks all 3 summaries with a team and the one of all tickets before the sort.
            (
                "SELECT team AS id, answer FROM (SELECT team, ai_agg(body, 'sum up') AS answer FROM tickets GROUP BY ROLLUP (team)) "
                "JOIN teams USING (team) WHERE ai_complete('check ' || answer) <> '' ORDER BY country LIMIT 1",
                [2],
                7,
            ),
            # The model checks the first rows in this order until 2 of them pass.
            (
                f"SELECT id FROM tickets JOIN teams USING (team) WHERE {condition} ORDER BY id DESC LIMIT 2",
                [38, 37],
                16,
            ),
            (
                "SELECT id FROM answers LEFT JOIN teams USING (team) WHERE answer <> 'ok:x39' ORDER BY id DESC LIMIT 2",
                [38, 37],
                16,
            ),
            (
                f"SELECT id FROM tickets JOIN teams USING (team) WHERE {condition} ORDER BY country, id LIMIT 2",
                [2, 6],
                16,
            ),
            ("SELECT id FROM everything WHERE answer <> 'ok:visit 29' ORDER BY id DESC LIMIT 2", [128, 127], 32),
            # Without an order, any rows do. DuckDB reads the smaller table of a join first and all of it.
            (
                "SELECT count(*) AS id FROM (FROM answers JOIN range(1000) r(id) USING (id) LIMIT 5) WHERE answer <> ''",
                [5],
                5,
            ),
            (
                f"SELECT count(*) AS id FROM (FROM tickets JOIN range(1000) r(id) USING (id) WHERE {condition} LIMIT 5)",
                [5],
                16,
            ),
            # These need more rows. A FULL JOIN also returns the teams without a ticket.
            ("SELECT id, answer FROM answers FULL JOIN teams USING (team) ORDER BY id DESC LIMIT 2", [39, 38], 40),
            ("SELECT id FROM answers JOIN teams USING (team) ORDER BY answer DESC, id LIMIT 2", [9, 8], 30),
            ("SELECT id, answer FROM answers JOIN teams USING (team) ORDER BY zone * 100 - id LIMIT 2", [37, 36], 30),
            ("SELECT id, answer FROM answers JOIN refs ON id < ticket ORDER BY word, id LIMIT 2", [0, 0], 40),
            (
                "SELECT count(*) AS id FROM (FROM answers JOIN teams USING (team) ORDER BY random() LIMIT 5) WHERE answer <> ''",
                [5],
                30,
            ),
        ):
            calls.clear()
            rows = query(f"{partners}{select};")
            assert [row["id"] for row in rows] == ids, (select, rows)
            assert len(calls) == expected, (select, len(calls))
        # Both tables can have answers. The first rows of one table then need only their partners in the other one.
        pairs = (
            f"{partners}CREATE VIEW profiles AS SELECT *, coalesce(nullif(country, 'US'), 'AT') AS land, "
            "ai_complete(country) AS profile FROM teams; "
            "CREATE VIEW regions AS SELECT *, ai_complete(name) AS region FROM zones; "
            "CREATE TABLE codes AS SELECT i AS id, CASE WHEN i % 2 = 0 THEN i::VARCHAR ELSE 'none' END AS code "
            "FROM range(240) t(i); "
            "CREATE VIEW notes AS SELECT id, code::INTEGER AS number, ai_complete('note ' || code) AS note FROM codes "
            "WHERE ai_complete(code) <> 'ok:none'; "
        )
        both = "SELECT a.id, a.answer, b.answer AS other FROM answers a"
        for select, ids, expected in (
            (f"{both} JOIN answers b ON b.id = a.id - 10 ORDER BY a.id DESC LIMIT 2", [39, 38], 4),
            (f"{both} LEFT JOIN answers b ON b.id = a.id - 38 ORDER BY b.body, a.id LIMIT 3", [38, 39, 0], 5),
            (
                "SELECT id, answer, profile, region FROM answers JOIN profiles USING (team) JOIN regions USING (zone) "
                "ORDER BY id DESC LIMIT 2",
                [38, 37],
                6,
            ),
            (
                "SELECT id, answer, profile FROM answers JOIN profiles USING (team) WHERE answer <> 'ok:x38' "
                "ORDER BY id DESC LIMIT 2",
                [37, 36],
                18,
            ),
            (
                "SELECT id, a.answer, s.answer AS summary FROM answers a JOIN summaries s USING (team) ORDER BY id DESC LIMIT 1",
                [39],
                2,
            ),
            # A ticket without a team has no country, also where the view replaces a missing one.
            (
                "SELECT id, answer, profile FROM answers LEFT JOIN profiles USING (team) ORDER BY land, id LIMIT 2",
                [1, 5],
                3,
            ),
            (
                "SELECT id, answer, profile FROM profiles RIGHT JOIN answers USING (team) ORDER BY land NULLS FIRST, id LIMIT 2",
                [3, 7],
                2,
            ),
            ("SELECT id, profile FROM tickets LEFT JOIN profiles USING (team) ORDER BY land, id LIMIT 2", [1, 5], 1),
            # Without a LIMIT, only tickets with a partner need an answer.
            (f"{both} JOIN answers b ON b.id = a.id - 35 ORDER BY a.id", [35, 36, 37, 38, 39], 10),
            (f"{both} JOIN answers b ON b.id = a.id - 35 WHERE b.answer <> 'ok:x1' ORDER BY a.id", [35, 37, 38, 39], 9),
            (
                "SELECT a.id, a.answer, word FROM answers a JOIN (SELECT id + 30 AS id, 'done' AS word FROM done UNION ALL "
                "SELECT id, ai_complete('visit ' || id) FROM visits) USING (id) ORDER BY a.id",
                list(range(40)),
                70,
            ),
            # The closest partner can be any earlier ticket of the team.
            (
                f"{both} ASOF JOIN answers b ON a.team = b.team AND a.id >= b.id + 3 ORDER BY a.id DESC LIMIT 2",
                [39, 38],
                20,
            ),
            # A cast in a join condition only works for the notes that pass the model's check.
            (
                "SELECT a.*, note FROM answers a JOIN notes n ON a.id = n.id AND team < number ORDER BY a.id DESC LIMIT 2",
                [38, 36],
                98,
            ),
        ):
            calls.clear()
            rows = query(f"{pairs}{select};")
            assert [row["id"] for row in rows] == ids, (select, rows)
            assert len(calls) == expected, (select, len(calls))
        # DuckDB can write these plans as SQL and runs that here, also where it compresses the columns of a sort.
        latest = "(SELECT * FROM answers WHERE answer <> 'ok:x39' ORDER BY id)"
        for join in ("JOIN teams", "LEFT JOIN teams", "JOIN profiles", "LEFT JOIN profiles"):
            for order, ids in (("upper(body) DESC, id", [9, 8]), ("country DESC NULLS LAST, id", [1, 5])):
                rows = query(
                    f"{pairs}SET debug_verify_statement = 'explain_sql_strict'; "
                    f"FROM {latest} {join} USING (team) ORDER BY {order} LIMIT 2;"
                )
                assert [row["id"] for row in rows] == ids, (join, order, rows)
        # The model can leave out the rows on which another condition fails. That condition only leaves out rows before
        # the model, and is checked again for the rows that the model keeps.
        codes = (
            "CREATE TABLE codes AS SELECT i AS id, i % 4 AS team, CASE WHEN i % 2 = 0 THEN i::VARCHAR ELSE 'none' END AS code "
            "FROM range(40) t(i); "
            "CREATE TABLE teams AS SELECT i AS team FROM range(3) t(i); "
            "CREATE VIEW checked AS SELECT *, ai_complete(code) AS answer FROM codes; "
            "CREATE VIEW numbers AS FROM codes WHERE ai_complete(code) <> 'ok:none'; "
        )
        is_number = "ai_complete(code) <> 'ok:none'"
        for statement, ids, expected in (
            (f"SELECT id FROM codes WHERE {is_number} AND code::INTEGER > 30", [32, 34, 36, 38], 24),
            (f"SELECT id FROM codes WHERE code::INTEGER > 30 AND {is_number}", [32, 34, 36, 38], 24),
            (f"SELECT id FROM codes WHERE {is_number} AND code::INTEGER > 30 AND id % 2 = 0", [32, 34, 36, 38], 4),
            (f"DELETE FROM codes WHERE {is_number} AND code::INTEGER > 30 RETURNING id", [32, 34, 36, 38], 24),
            (f"UPDATE codes SET team = 9 WHERE {is_number} AND code::INTEGER > 30 RETURNING id", [32, 34, 36, 38], 24),
            ("SELECT id FROM checked WHERE answer <> 'ok:none' AND code::INTEGER > 30", [32, 34, 36, 38], 24),
            (
                "SELECT id FROM checked WHERE code::INTEGER > 30 AND answer <> 'ok:none' ORDER BY id DESC LIMIT 2",
                [38, 36],
                16,
            ),
            ("SELECT id FROM numbers WHERE code::INTEGER > 30", [32, 34, 36, 38], 24),
            ("SELECT id FROM numbers WHERE json_extract(code, '$')::INTEGER > 30", [32, 34, 36, 38], 24),
            (
                "SELECT id FROM (SELECT id, code::INTEGER AS number FROM numbers) WHERE number > 30",
                [32, 34, 36, 38],
                24,
            ),
            (
                "SELECT id FROM numbers WHERE code::INTEGER > 30 AND ai_complete('b' || id) <> 'ok:b34'",
                [32, 36, 38],
                28,
            ),
            (
                "SELECT id FROM numbers JOIN teams USING (team) WHERE code::INTEGER > 30 ORDER BY id",
                [32, 34, 36, 38],
                14,
            ),
            (
                "SELECT id FROM numbers n WHERE code::INTEGER > 30 AND EXISTS (FROM teams t WHERE t.team = n.team)",
                [32, 34, 36, 38],
                14,
            ),
            # DuckDB also applies the condition on c.id to the cast.
            ("SELECT n.id FROM numbers n JOIN codes c ON n.code::INTEGER = c.id WHERE c.id < 4 ORDER BY 1", [0, 2], 22),
            # These do not fail, so the model does not see the other rows.
            ("SELECT id FROM numbers WHERE TRY_CAST(code AS INTEGER) > 30", [32, 34, 36, 38], 4),
            (
                "SELECT id FROM checked WHERE answer <> 'ok:none' AND (id % 2 = 0 AND code::INTEGER > 30 OR team = 3)",
                [32, 34, 36, 38],
                14,
            ),
        ):
            calls.clear()
            rows = query(f"{codes}{statement};")
            assert [row["id"] for row in rows] == ids, (statement, rows)
            assert len(calls) == expected, (statement, len(calls))
            assert "ai_checked" not in json.dumps(query(f"{codes}EXPLAIN (FORMAT JSON) {statement};")), statement
        # The query fails if the model keeps such a row.
        for source in ("codes WHERE ai_complete(code) <> ''", "checked WHERE answer <> ''"):
            process = execute(f"{codes}SELECT id FROM {source} AND code::INTEGER > 30;")
            assert "Could not convert string 'none'" in process.stderr, (source, process.stdout, process.stderr)
        # A call or an answer that cannot change the result of a row costs nothing. The rows are the same as with a
        # macro that returns what the mock provider returns.
        labels = (
            f"{others}CREATE MACRO reply(prompt) AS 'ok:' || prompt; "
            "CREATE TABLE labels AS SELECT *, CASE WHEN id % 2 = 0 THEN 'manual ' || id END AS label FROM tickets; "
            "CREATE VIEW labeled AS SELECT *, MODEL(body) AS answer, MODEL('sum ' || body) AS summary FROM labels; "
            "CREATE VIEW all_labels AS SELECT id, label, answer FROM labeled UNION ALL SELECT id + 40, NULL, MODEL('b' || id) FROM done; "
            "CREATE VIEW numbered AS SELECT *, row_number() OVER (PARTITION BY team ORDER BY id) AS number FROM labeled; "
            "CREATE VIEW page_answers AS SELECT *, MODEL(page) AS answer FROM pages; "
        )
        needed_calls = (
            # Aggregates with a FILTER.
            ("SELECT count(*) FILTER (WHERE team = 1 AND MODEL(body) LIKE '%3') AS n FROM tickets", 10),
            ("SELECT count(*) FILTER (WHERE MODEL(body) LIKE '%3' AND team = 1) AS n FROM tickets", 10),
            ("SELECT team, max(MODEL(body)) FILTER (WHERE id < 8) AS n FROM tickets GROUP BY team", 8),
            ("SELECT count(DISTINCT MODEL(body)) FILTER (WHERE team = 1) AS n FROM tickets", 10),
            (
                "SELECT string_agg(id::VARCHAR, ' ' ORDER BY MODEL(body) DESC) FILTER (WHERE team = 1) AS n FROM tickets",
                10,
            ),
            ("SELECT id, max(MODEL(body)) FILTER (WHERE team = 1) OVER (ORDER BY id) AS n FROM tickets", 10),
            # AND and OR outside a WHERE. NULL AND false is false, so a NULL needs the call.
            ("SELECT id, team = 1 AND MODEL(body) LIKE '%3' AS n FROM tickets", 10),
            ("SELECT id, MODEL(body) LIKE '%3' OR team = 1 AS n FROM tickets", 30),
            ("SELECT id, label = 'manual 2' AND MODEL(body) LIKE '%3' AS n FROM labels", 21),
            ("SELECT id, MODEL(body) LIKE '%3' AND MODEL('b' || body) <> '' AS n FROM tickets", 44),
            ("SELECT id FROM tickets WHERE NOT (MODEL(body) LIKE '%3' AND team = 3)", 10),
            ("SELECT id FROM tickets WHERE MODEL(body) LIKE '%3' OR team <> 3", 10),
            # Answers of a view.
            ("SELECT id, coalesce(label, answer) AS n FROM labeled", 20),
            ("SELECT id, CASE WHEN team = 1 THEN answer WHEN team = 2 THEN summary END AS n FROM labeled", 20),
            ("SELECT id, CASE WHEN answer LIKE '%3' THEN summary END AS n FROM labeled", 44),
            ("SELECT count(*) FILTER (WHERE team = 1 AND answer LIKE '%3') AS n FROM labeled", 10),
            ("SELECT coalesce(label, answer) AS n, count(*) AS rows FROM labeled GROUP BY n", 20),
            ("SELECT id FROM labeled WHERE team <> 3 OR answer LIKE '%3'", 10),
            (
                "SELECT id, coalesce(label, answer) AS n FROM labeled WHERE id < 10 AND team <> 3 OR answer LIKE '%3'",
                35,
            ),
            ("SELECT id, coalesce(label, answer) AS n FROM labeled ORDER BY id DESC LIMIT 7", 4),
            ("SELECT id, coalesce(label, answer) AS n FROM all_labels", 57),
            ("SELECT id, CASE WHEN number = 2 THEN answer END AS n FROM numbered", 4),
            ("SELECT id, coalesce(label, answer) AS n, answer FROM labeled", 40),
            # The cast fails for the other page.
            (
                "SELECT CASE WHEN page <> 'abc' THEN CASE WHEN page::INTEGER > 5 THEN answer END END AS n FROM page_answers",
                1,
            ),
        )
        check_calls(labels, needed_calls)
        # A subquery that looks up an answer of a view asks once per row of the view, however many rows of the outer query
        # look it up. The rows are the same as with the macro.
        lookups = (
            f"{partners}CREATE MACRO reply(prompt) AS 'ok:' || prompt; "
            "CREATE VIEW notes AS SELECT *, MODEL(body) AS note FROM tickets; "
            "CREATE VIEW profiles AS SELECT *, MODEL(country) AS profile FROM teams; "
            "CREATE VIEW regions AS SELECT *, MODEL(name) AS region FROM zones; "
            "CREATE VIEW totals AS SELECT team, max(MODEL(body)) AS best FROM tickets GROUP BY team; "
            "CREATE VIEW last_teams AS FROM profiles ORDER BY team DESC LIMIT 2; "
            "CREATE VIEW final AS WITH base AS (FROM teams), final AS (SELECT *, MODEL(country) AS profile FROM base) FROM final; "
            "CREATE SECURE VIEW secret AS SELECT *, MODEL(country) AS profile FROM teams; "
        )
        lookup = "SELECT profile FROM {} p WHERE p.team = t.team"
        lookup_calls = (
            (f"SELECT id, ({lookup.format('profiles')}) AS profile FROM tickets t", 3),
            (f"SELECT id, ({lookup.format('last_teams')}) AS profile FROM tickets t", 2),
            (f"SELECT id, ({lookup.format('final')}) AS profile FROM tickets t", 3),
            (f"SELECT id, ({lookup.format('secret')}) AS profile FROM tickets t", 3),
            (
                f"SELECT id, ({lookup.format('(SELECT team, MODEL(country) AS profile FROM teams)')}) AS profile FROM tickets t",
                3,
            ),
            (f"SELECT id, profile FROM tickets t, LATERAL ({lookup.format('profiles')})", 3),
            (f"SELECT id FROM tickets t ORDER BY ({lookup.format('profiles')}) DESC, id LIMIT 3", 3),
            ("SELECT id, (SELECT best FROM totals WHERE totals.team = t.team) AS best FROM tickets t", 40),
            ("SELECT id FROM tickets t WHERE EXISTS (FROM profiles p WHERE p.team = t.team AND profile <> 'ok:US')", 3),
            (
                "SELECT id FROM tickets t WHERE NOT EXISTS (FROM profiles p WHERE p.team = t.team AND profile <> 'ok:US')",
                3,
            ),
            ("SELECT id FROM tickets t WHERE EXISTS (FROM secret p WHERE p.team = t.team AND profile <> 'ok:US')", 3),
            (
                "SELECT id FROM tickets t WHERE EXISTS (FROM profiles p WHERE p.team = t.team AND profile <> 'ok:US' "
                "AND EXISTS (FROM regions r WHERE r.zone = p.zone AND region <> 'ok:north'))",
                4,
            ),
            (
                "SELECT t.id FROM tickets t JOIN done ON done.id = t.id "
                f"AND ({lookup.format('profiles')}) = 'ok:IT'",
                3,
            ),
            # The last note of each team, and the notes of the first 2 tickets.
            (
                "SELECT id, (SELECT note FROM notes n WHERE n.team = t.team ORDER BY n.id DESC LIMIT 1) AS note FROM tickets t",
                4,
            ),
            (f"SELECT id, ({lookup.format('profiles')}) AS profile FROM tickets t WHERE id < 2", 2),
            # 5 notes have the id of a ticket. The ticket without an id needs the 10 notes of its team.
            (
                "SELECT id, nullif(id, 5) IN (SELECT 2 * n.id FROM notes n WHERE n.team = t.team AND note <> 'ok:x0') AS found "
                "FROM tickets t",
                15,
            ),
            # Each step of the recursive query looks up one note.
            (
                "WITH RECURSIVE steps(n) AS (SELECT 0 UNION ALL SELECT n + 1 FROM steps "
                "WHERE EXISTS (FROM notes WHERE id = n AND note <> 'ok:x5')) FROM steps",
                6,
            ),
            (f"UPDATE tickets t SET body = ({lookup.format('profiles')}) RETURNING id, body", 3),
            # DuckDB knows that there is no team 20, so nothing reads the notes.
            (
                "SELECT id, (SELECT max(note) FROM notes n WHERE n.team = t.id "
                "AND (SELECT count(*) FROM visits v WHERE v.ticket = n.id) > 1) AS note FROM tickets t WHERE id = 20",
                0,
            ),
            # This call belongs to the ticket.
            ("SELECT id, (SELECT MODEL(country) FROM teams WHERE teams.team = t.team) AS profile FROM tickets t", 30),
        )
        check_calls(lookups, lookup_calls)
        summary = "SELECT id, (SELECT answer FROM summaries s WHERE s.team = t.team) AS answer FROM tickets t"
        calls.clear()
        query(f"{partners}{summary};")
        assert len(calls) == 4, calls
        # A random number around the answer is a new one for each row of the outer query.
        rows = query(
            f"{partners}CREATE VIEW tags AS SELECT team, "
            "list_transform([ai_complete(country)], lambda answer: answer || random())[1] AS tag FROM teams; "
            "SELECT count(DISTINCT tag) = count(*) AS all_differ "
            "FROM tickets t, LATERAL (SELECT tag FROM tags WHERE tags.team = t.team);"
        )
        assert rows == [{"all_differ": True}], rows
        # DuckDB can write the plan as SQL, and does not show what is inside of the secure view.
        lookups = lookups.replace("MODEL(", "ai_complete(")
        for view in ("profiles", "last_teams", "final", "secret"):
            select = f"SELECT id, ({lookup.format(view)}) AS profile FROM tickets t WHERE id IN (3, 4) ORDER BY id"
            rows = query(f"{lookups}SET debug_verify_statement = 'explain_sql_strict'; {select};")
            profile = None if view == "last_teams" else "ok:IT"
            assert rows == [{"id": 3, "profile": None}, {"id": 4, "profile": profile}], (view, rows)
        assert "ai_complete" not in json.dumps(query(f"{lookups}EXPLAIN (FORMAT JSON) {select};")), select
        # A table of a WITH clause can be read more than once. The part of the query that reads an answer makes the call,
        # so the model sees only the rows that this part needs.
        shared = (
            f"{tickets}CREATE MACRO reply(prompt) AS 'ok:' || prompt; "
            "CREATE TABLE last_notes (id BIGINT, note VARCHAR); "
            "CREATE VIEW latest AS WITH notes AS (SELECT *, MODEL(body) AS note FROM tickets) "
            "SELECT id, team, note FROM notes WHERE id IN (SELECT max(id) FROM notes GROUP BY team); "
        )
        notes = "WITH notes AS (SELECT *, MODEL(body) AS note, MODEL('b' || body) AS other FROM tickets)"
        chain = f"{notes}, sums AS (SELECT *, MODEL('c' || note) AS sum FROM notes)"
        last = "id = (SELECT max(id) FROM {0} n WHERE n.team = {0}.team)"
        shared_calls = (
            (f"{notes} SELECT id, note FROM notes WHERE {last.format('notes')}", 4),
            (f"{notes} SELECT id, note FROM notes WHERE id IN (SELECT max(id) FROM notes GROUP BY team)", 4),
            ("SELECT note FROM latest WHERE team <> 2", 3),
            (f"{notes} SELECT id, note, (SELECT count(*) FROM notes) AS rows FROM notes ORDER BY id DESC LIMIT 3", 3),
            (
                f"{notes}, totals AS (SELECT team, count(*) AS rows FROM notes GROUP BY team) "
                "SELECT id, note, rows FROM notes JOIN totals USING (team) WHERE id % 10 = 0",
                4,
            ),
            (f"{notes} SELECT a.id, a.note FROM notes a JOIN notes b ON b.id = 9 * a.id AND b.team = 2", 1),
            (f"{notes} SELECT count(*) AS n FROM notes WHERE id > (SELECT min(id) FROM notes)", 0),
            # Two parts read different answers.
            (f"{notes} SELECT id, note FROM notes WHERE id < 3 UNION ALL SELECT id, other FROM notes WHERE id > 34", 8),
            # DuckDB knows that there is no ticket 50, so only one part is left.
            (
                f"{notes} (SELECT id, note FROM notes ORDER BY id DESC LIMIT 3) "
                "UNION ALL SELECT id, note FROM notes WHERE id > 50",
                3,
            ),
            # Calls that build on each other.
            (f"{chain} SELECT id, note, sum FROM sums WHERE {last.format('sums')}", 8),
            (f"{chain} SELECT id, sum FROM sums WHERE id < 3 UNION ALL SELECT id, other FROM notes WHERE id > 34", 11),
            # Two parts need the same answer, so the table still has it for all rows.
            (f"{notes} SELECT a.note, b.note AS next FROM notes a JOIN notes b ON b.id = a.id + 1 WHERE a.id < 3", 40),
            (
                f"{chain} SELECT id, sum FROM sums WHERE id < 3 "
                "UNION ALL (SELECT id, note FROM notes ORDER BY id DESC LIMIT 5)",
                43,
            ),
            (f"{notes.replace(' AS (', ' AS MATERIALIZED (')} SELECT note FROM notes WHERE {last.format('notes')}", 40),
            # The rows of the table depend on the answer.
            (
                "WITH notes AS (SELECT *, MODEL('b' || body) AS other FROM tickets WHERE MODEL(body) LIKE '%3') "
                f"SELECT id, other FROM notes WHERE {last.format('notes')}",
                42,
            ),
            # Each step of a recursive query reads the table again, but the model does not.
            (
                "WITH RECURSIVE notes AS (SELECT *, MODEL(body) AS note FROM tickets), steps AS (SELECT id, note FROM notes "
                "WHERE id = 1 UNION ALL SELECT n.id, n.note FROM steps JOIN notes n ON n.id = 2 * steps.id) FROM steps",
                40,
            ),
            # Both parts see the same random numbers.
            (
                "WITH notes AS (SELECT id, random() AS number, MODEL(body) AS note FROM tickets) SELECT a.id, a.note "
                "FROM notes a JOIN notes b USING (id) WHERE a.number = b.number AND id < 3",
                3,
            ),
            (f"INSERT INTO last_notes {notes} SELECT id, other FROM notes WHERE {last.format('notes')} RETURNING *", 4),
        )
        check_calls(shared, shared_calls)
        shared = shared.replace("MODEL(", "ai_complete(")
        for select in (shared_calls[0][0], shared_calls[3][0], shared_calls[7][0], shared_calls[10][0]):
            rows = query(
                f"{shared}SET debug_verify_statement = 'explain_sql_strict'; {select};".replace(
                    "MODEL(", "ai_complete("
                )
            )
            assert rows == query(f"{shared}{select};".replace("MODEL(", "reply(")), (select, rows)
        # MERGE INTO asks only for the rows of the action that reads the answer, also if the source makes the call. The table
        # has notes for tickets 0 to 19 and for 5 that are gone. 4 of these tickets have a new body and 2 have no note.
        merges = (
            f"{tickets}CREATE MACRO reply(prompt) AS 'ok:' || prompt; "
            "CREATE TABLE notes AS SELECT i AS id, CASE WHEN i % 5 = 0 THEN 'old' ELSE 'x' || i END AS body, "
            "CASE WHEN i % 10 <> 3 THEN 'old note' END AS note FROM range(-5, 20) t(i); "
            "CREATE TABLE repeated AS FROM notes UNION ALL FROM notes; "
            "CREATE TABLE saved (id BIGINT PRIMARY KEY, body VARCHAR, note VARCHAR); INSERT INTO saved FROM notes; "
            "CREATE VIEW new_notes AS SELECT *, MODEL(body) AS note FROM tickets; "
        )
        from_tickets = "MERGE INTO notes USING tickets t ON notes.id = t.id"
        from_view = "MERGE INTO notes USING new_notes t ON notes.id = t.id"
        gone = "WHEN NOT MATCHED BY SOURCE"
        insert = "INSERT VALUES (t.id, t.body, MODEL(t.body))"
        insert_note = "INSERT VALUES (t.id, t.body, t.note)"
        merge_calls = (
            (f"{from_tickets} WHEN NOT MATCHED THEN {insert}", 20),
            (f"{from_tickets} WHEN MATCHED AND notes.note IS NULL THEN UPDATE SET note = MODEL(t.body)", 2),
            (
                f"{from_tickets} WHEN MATCHED AND notes.body <> t.body THEN UPDATE SET note = MODEL(t.body), body = t.body "
                f"WHEN NOT MATCHED THEN {insert}",
                24,
            ),
            (
                f"{from_tickets} WHEN MATCHED AND notes.body = t.body THEN DO NOTHING "
                "WHEN MATCHED THEN UPDATE SET note = MODEL(t.body)",
                4,
            ),
            (
                f"{from_tickets} {gone} THEN UPDATE SET note = MODEL('gone ' || notes.id) "
                f"WHEN NOT MATCHED AND t.team = 1 THEN {insert} WHEN MATCHED THEN DELETE",
                10,
            ),
            (f"{from_tickets} WHEN MATCHED THEN DELETE WHEN NOT MATCHED AND MODEL(t.body) LIKE '%9' THEN {insert}", 40),
            (f"{from_view} WHEN NOT MATCHED THEN {insert_note}", 20),
            (f"{from_view} WHEN NOT MATCHED AND t.team = 1 THEN {insert_note}", 5),
            (f"{from_view} WHEN MATCHED THEN UPDATE SET note = t.note", 20),
            (f"{from_view} WHEN MATCHED THEN DELETE WHEN NOT MATCHED THEN {insert_note}", 20),
            (f"{from_view} {gone} THEN DELETE WHEN NOT MATCHED THEN {insert_note}", 20),
            (f"{from_view} {gone} THEN DELETE WHEN MATCHED THEN DELETE", 0),
            (
                f"WITH new AS (FROM new_notes) {from_view.replace('new_notes', 'new')} WHEN NOT MATCHED THEN {insert_note}",
                20,
            ),
            # A ticket can have several partners.
            (f"{from_view.replace('notes.id =', 'notes.id + 1 >=')} WHEN NOT MATCHED THEN {insert_note}", 19),
            (
                "MERGE INTO repeated USING new_notes t ON repeated.id = t.id "
                f"WHEN MATCHED THEN DELETE WHEN NOT MATCHED THEN {insert_note}",
                20,
            ),
            # A row that is in the target only has no answer, although its prompt would not be NULL.
            (
                "MERGE INTO notes USING (SELECT *, MODEL('a joke') AS note FROM tickets) t ON notes.id = t.id "
                f"{gone} AND notes.id < -3 THEN DELETE {gone} THEN UPDATE SET note = 'gone' "
                f"WHEN NOT MATCHED THEN {insert_note}",
                20,
            ),
        )
        check_calls(merges, [(f"BEGIN; {merge} RETURNING merge_action, *; ROLLBACK", n) for merge, n in merge_calls])
        # DuckDB plans an INSERT with ON CONFLICT as a MERGE INTO.
        from_answers = "INSERT INTO saved SELECT id, body, MODEL(body) FROM tickets"
        conflict_calls = (
            (f"{from_answers} ON CONFLICT DO NOTHING", 20),
            ("INSERT OR IGNORE INTO saved SELECT id, body, note FROM new_notes WHERE team = 1", 5),
            (f"{from_answers} ON CONFLICT DO UPDATE SET body = excluded.body", 20),
            (f"{from_answers} ON CONFLICT DO UPDATE SET note = excluded.note", 40),
        )
        check_calls(merges, [(f"BEGIN; {insert} RETURNING *; ROLLBACK", n) for insert, n in conflict_calls])
        joins = (
            (
                "SELECT t.id, CASE WHEN n.id IS NULL THEN t.note ELSE n.note END AS note "
                "FROM new_notes t LEFT JOIN notes n ON n.id = t.id",
                20,
            ),
            (
                "SELECT t.id, CASE WHEN n.rowid IS NULL THEN t.note ELSE n.note END AS note "
                "FROM new_notes t FULL JOIN repeated n ON n.id BETWEEN t.id AND t.id + 1 AND n.note IS NOT NULL",
                20,
            ),
        )
        check_calls(merges, joins)
        for merge in (merge_calls[2][0], merge_calls[6][0], merge_calls[9][0]):
            statements = f"{merges}SET debug_verify_statement = 'explain_sql_strict'; {merge}; FROM notes ORDER BY ALL;"
            rows = query(statements.replace("MODEL(", "ai_complete("))
            assert rows == query(statements.replace("MODEL(", "reply(")), (merge, rows)
        # A column of a joined table can decide which tickets need an answer: those that need it for one of their partners,
        # or without one. 20 tickets have no row in notes, and 2 have a row without a note.
        partner_tables = (
            f"{merges}CREATE TABLE teams AS SELECT i AS team, i <> 2 AS active, CASE WHEN i <> 1 THEN 'team ' || i END AS label "
            "FROM range(3) t(i); CREATE TABLE edits AS SELECT 3 * i AS id, 'edit ' || i AS note FROM range(10) t(i); "
            "CREATE VIEW short_notes AS SELECT id, lower(note) AS note FROM new_notes; "
            "CREATE SECURE VIEW private_notes AS SELECT id, note FROM notes WHERE body <> 'x7'; "
            "CREATE VIEW all_notes AS SELECT id, note FROM new_notes WHERE team = 0 UNION ALL "
            "SELECT id, MODEL('other ' || body) FROM tickets WHERE team = 1; "
        )
        partner_calls = (
            ("SELECT id, coalesce(n.note, t.note) AS note FROM new_notes t LEFT JOIN notes n USING (id)", 22),
            ("SELECT id, coalesce(n.note, t.note) AS note FROM notes n RIGHT JOIN new_notes t USING (id)", 22),
            ("SELECT n.id, coalesce(n.note, t.note) AS note FROM new_notes t RIGHT JOIN notes n USING (id)", 2),
            (
                "SELECT t.id, n.id, coalesce(n.note, t.note) AS note FROM new_notes t FULL JOIN repeated n USING (id)",
                22,
            ),
            (
                "SELECT id, coalesce(n.note, 'new ' || t.note) AS note FROM short_notes t LEFT JOIN notes n USING (id)",
                22,
            ),
            ("SELECT id, coalesce(n.note, t.note) AS note FROM all_notes t LEFT JOIN notes n USING (id)", 11),
            ("SELECT id, coalesce(n.note, t.note) AS note FROM new_notes t LEFT JOIN private_notes n USING (id)", 23),
            (
                "WITH n AS MATERIALIZED (FROM notes WHERE id < 10) SELECT id, coalesce(n.note, t.note) AS note, "
                "(SELECT count(*) FROM n) AS notes FROM new_notes t LEFT JOIN n USING (id)",
                31,
            ),
            # The ticket has a new text.
            (
                "SELECT id, CASE WHEN n.body = t.body THEN n.note ELSE t.note END AS note "
                "FROM new_notes t LEFT JOIN notes n USING (id)",
                24,
            ),
            (
                "SELECT id, CASE WHEN n.body <> t.body THEN t.note END AS note FROM new_notes t JOIN notes n USING (id)",
                4,
            ),
            # DuckDB knows from the ranges of the columns that no note is newer.
            (
                "SELECT id, CASE WHEN n.note > t.body THEN t.note END AS note FROM new_notes t JOIN notes n USING (id)",
                0,
            ),
            (
                "SELECT t.id, CASE WHEN n.id > t.id THEN t.note END AS note FROM new_notes t "
                "LEFT JOIN notes n ON n.body = t.body AND n.id >= t.team",
                0,
            ),
            # Conditions on 1 table and on both of them.
            (
                "SELECT id, CASE WHEN g.active THEN t.note END AS note FROM new_notes t LEFT JOIN teams g USING (team)",
                20,
            ),
            (
                "SELECT id, CASE WHEN g.active OR t.id < 4 THEN t.note END AS note "
                "FROM new_notes t LEFT JOIN teams g USING (team)",
                22,
            ),
            ("SELECT id, t.note FROM new_notes t LEFT JOIN teams g USING (team) WHERE g.label IS NULL OR t.id < 4", 22),
            (
                "SELECT g.label, count(*) FILTER (WHERE g.active AND t.note <> 'ok:x4') AS notes "
                "FROM new_notes t LEFT JOIN teams g USING (team) GROUP BY ALL",
                20,
            ),
            # Several joined tables.
            (
                "SELECT id, coalesce(n.note, e.note, t.note) AS note "
                "FROM new_notes t LEFT JOIN notes n USING (id) LEFT JOIN edits e USING (id)",
                18,
            ),
            (
                "SELECT id, coalesce(g.label, n.note, t.note) AS note "
                "FROM new_notes t LEFT JOIN notes n USING (id) LEFT JOIN teams g ON g.team = n.id % 4",
                22,
            ),
            # The answers that are left have no partner.
            (
                "SELECT id, coalesce(n.note, t.note) AS note FROM short_notes t LEFT JOIN notes n USING (id) WHERE n.id IS NULL",
                20,
            ),
            (
                "SELECT max(t.note) FILTER (WHERE n.body = 'old') AS note "
                "FROM short_notes t LEFT JOIN notes n USING (id) WHERE n.id IS NULL",
                0,
            ),
            (
                "SELECT id, coalesce(n.note, t.note) AS note FROM new_notes t LEFT JOIN notes n USING (id) ORDER BY id LIMIT 10",
                1,
            ),
        )
        check_calls(partner_tables, partner_calls)
        for select in (partner_calls[0][0], partner_calls[3][0], partner_calls[8][0], partner_calls[16][0]):
            statements = f"{partner_tables}SET debug_verify_statement = 'explain_sql_strict'; {select} ORDER BY ALL;"
            rows = query(statements.replace("MODEL(", "ai_complete("))
            assert rows == query(statements.replace("MODEL(", "reply(")), (select, rows)
        # Reading several fields from a subquery calls once per row.
        assert count("SELECT r.response, r.error FROM (SELECT ai_try_complete('x' || i) AS r FROM range(3) t(i));") == 3

        # DuckDB has a copy of the call for each field of unnest() and for each use of a macro's argument, such as the 2
        # in NULLIF. They share one answer.
        macros = (
            "CREATE MACRO band(score) AS CASE WHEN score > 8 THEN 'high' WHEN score > 5 THEN 'medium' ELSE 'low' END; "
            "CREATE MACRO ask(prompt) AS trim(ai_complete(prompt)); "
            "CREATE MACRO twice(answer) AS answer::VARCHAR || answer::VARCHAR; "
            "CREATE MACRO laugh() AS ask('a joke'); "
            "CREATE MACRO laughs() AS laugh()::VARCHAR || laugh()::VARCHAR; "
        )
        record = """ai_extract_record('new ' || body, '{"type": "object", "properties":
            {"first": {"type": "integer"}, "second": {"type": "integer"}}, "required": ["first", "second"]}')"""
        for select, expected in (
            (f"SELECT unnest({record}) FROM tickets", 40),
            (f"FROM (SELECT id, unnest({record}) FROM tickets) WHERE first > 20 ORDER BY id", 40),
            (f"SELECT id, unnest({record}) FROM tickets ORDER BY id LIMIT 3", 3),
            ("SELECT NULLIF(ai_complete(body), 'none') FROM tickets", 40),
            ("SELECT CASE WHEN team = 1 THEN NULLIF(ai_complete(body), 'none') END FROM tickets", 10),
            ("SELECT id FROM tickets WHERE NULLIF(ai_complete(body), 'none') IS NOT NULL", 40),
            ("SELECT id FROM tickets WHERE NULLIF(ai_complete(body), 'none') IS NOT NULL AND team = 1", 10),
            ("DELETE FROM tickets WHERE NULLIF(ai_complete(body), 'none') IS NULL", 40),
            ("SELECT CASE ai_complete(body) WHEN 'a' THEN 1 WHEN 'b' THEN 2 WHEN 'c' THEN 3 END FROM tickets", 40),
            ("SELECT split_part(ai_complete(body), ':', 2) FROM tickets", 40),
            ("SELECT unnest(string_split(NULLIF(ai_complete(body), 'none'), ':')) FROM tickets", 40),
            ("SELECT lag(NULLIF(ai_complete(body), 'none')) OVER (ORDER BY id) FROM tickets", 40),
            ("SELECT band(length(ai_complete(body))), count(*) FROM tickets GROUP BY 1", 40),
            ("SELECT team, max(band(length(ask(body)))) AS best FROM tickets GROUP BY team HAVING best <> 'low'", 40),
            ("SELECT id FROM tickets WHERE ai_complete(body) > 'a' AND ai_complete(body) < 'z'", 40),
            ("SELECT twice(ask(body)) FROM tickets", 40),
            # These have several calls.
            ("SELECT NULLIF(ai_complete(body), 'none'), NULLIF(ai_complete(body), 'none') FROM tickets", 80),
            ("SELECT ask(body), ask(body) FROM tickets", 80),
            ("SELECT ask('a joke') || ask('a joke')", 2),
            ("SELECT laughs()", 2),
        ):
            calls.clear()
            rows = query(f"{tickets}{macros}{select};")
            assert len(calls) == expected, (select, len(calls))
            assert all(row.get("first") == row.get("second") for row in rows), (select, rows)
        rows = query(f"{tickets}SELECT NULLIF(ai_complete('new ' || body)::INTEGER % 2, 0) AS odd FROM tickets;")
        assert len(rows) == 40 and all(row["odd"] in (1, None) for row in rows), rows
        with tempfile.TemporaryDirectory() as tmp:
            # Views and macros from a file work the same way.
            database = str(Path(tmp) / "macros.duckdb")
            query(
                f"{tickets}{macros}CREATE VIEW bands AS SELECT id, band(length(ask(body))) AS band FROM tickets;",
                database,
            )
            calls.clear()
            assert len(query("FROM bands; SELECT NULLIF(ask(body), 'none') FROM tickets;", database)) == 40
            assert len(calls) == 80, len(calls)
            # Another macro can have a function at the position of each call.
            other = "CREATE MACRO pairs(a) AS trim(a) || trim(a);"
            query(other, database)
            select = "SELECT 1,".ljust(other.index("trim")) + "laugh(),".ljust(len("trim(a) || ")) + "laugh();"
            calls.clear()
            query(select, database)
            assert len(calls) == 2, (select, len(calls))

        # The cookbook runs as published; reruns only retry what is missing.
        cookbook = (ROOT / "docs/cookbooks/chain-ai-steps.md").read_text()
        sql = "\n".join(re.findall(r"```sql\n(.*?)```", cookbook, re.S))
        with tempfile.TemporaryDirectory() as tmp:
            database = str(Path(tmp) / "pipeline.duckdb")
            expected_runs = [
                # Ticket 4 is NULL and skipped; ticket 3 fails once in translation.
                {"translate": 3, "decide": 2, "summarize": 1},
                # Only the failed ticket is retried, then triaged; it is not urgent.
                {"translate": 1, "decide": 1, "summarize": 0},
                # Nothing left to do.
                {"translate": 0, "decide": 0, "summarize": 0},
            ]
            usage_by_run = []
            for expected in expected_runs:
                calls.clear()
                usage_by_run.append(query(sql, database))
                seen = {kind: sum(1 for k, _ in calls if k == kind) for kind in expected}
                assert seen == expected, (seen, expected, calls)
            results = query(
                "SET VARIABLE pipeline_version = 'triage-v1'; "
                "SELECT n.ticket_id, n.english, tr.team, e.note, n.error FROM step_normalize n "
                "LEFT JOIN step_triage tr USING (ticket_id, input_hash, version) "
                "LEFT JOIN step_escalation e USING (ticket_id, input_hash, version) ORDER BY n.ticket_id;",
                database,
            )
            assert results == [
                {
                    "ticket_id": 1,
                    "english": "The payment was charged twice.",
                    "team": "billing",
                    "note": None,
                    "error": None,
                },
                {
                    "ticket_id": 2,
                    "english": "The dashboard is down for every user since 9am.",
                    "team": "technical",
                    "note": "Escalate: dashboard outage.",
                    "error": None,
                },
                {
                    "ticket_id": 3,
                    "english": "Can you update the billing email on our account?",
                    "team": "billing",
                    "note": None,
                    "error": None,
                },
            ], results
            # The cookbook's usage query reports each function of the first run.
            assert [(r["function_name"], r["calls"]) for r in usage_by_run[0]] == [
                ("ai_decide", 2),
                ("ai_summarize", 1),
                ("ai_try_complete", 3),
            ], usage_by_run[0]
            assert usage_by_run[2] == [], usage_by_run[2]
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    print(
        "Chaining smoke passed: NULL skip, upstream failure skip, CASE, WHERE, dropped rows, conditions on other tables, "
        "join conditions, unread answers, WITH tables, MERGE INTO, subquery fields, copies, cookbook reruns"
    )


if __name__ == "__main__":
    run(ROOT / "build/release/duckdb")
