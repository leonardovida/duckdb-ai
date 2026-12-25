#!/usr/bin/env python3
"""ai_enrich: every task, incremental runs, cost limits, failures, concurrent runs and interrupts."""

import argparse
import ctypes
import json
import os
import subprocess
import tempfile
import threading
import time
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LABELS = "task := 'classify', labels := ['billing', 'support']"


def instance(schema):
    """A value that satisfies a JSON schema."""
    if schema["type"] == "object":
        return {name: instance(child) for name, child in schema["properties"].items()}
    return {"integer": 1, "number": 0.5}[schema["type"]]


class Mock:
    def __init__(self):
        self.lock = threading.Lock()
        self.bodies = []
        self.active = self.peak = 0
        self.delay = 0
        self.error = "mock error"
        self.quote = False
        self.status = lambda text, seen: 200
        self.seen = Counter()
        owner = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *_):
                pass

            def do_POST(self):
                body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
                messages = body.get("messages")
                text = messages[-1]["content"] if messages else json.dumps(body)
                with owner.lock:
                    owner.bodies.append(body)
                    owner.seen[text] += 1
                    seen = owner.seen[text]
                    owner.active += 1
                    owner.peak = max(owner.peak, owner.active)
                time.sleep(owner.delay)
                status = owner.status(text, seen)
                if status != 200:
                    payload = {"error": {"message": text if owner.quote else owner.error}}
                elif owner.quote and "neutral" in text:
                    payload = {"choices": [{"message": {"content": text}, "finish_reason": "stop"}]}
                else:
                    payload = owner.answer(self.path, body, text)
                with owner.lock:
                    owner.active -= 1
                data = json.dumps(payload).encode()
                try:
                    self.send_response(status)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(data)))
                    self.end_headers()
                    self.wfile.write(data)
                except OSError:
                    pass  # The client was interrupted.

        class Server(ThreadingHTTPServer):
            request_queue_size = 128

            def handle_error(self, *_):
                pass  # An interrupted client resets its connections.

            daemon_threads = True

        self.server = Server(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.server.server_port}/v1"
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    @staticmethod
    def answer(path, body, text):
        if path.endswith("/embeddings"):
            items = body["input"] if isinstance(body["input"], list) else [body["input"]]
            data = [{"index": i, "embedding": [float(len(item)), 1.0]} for i, item in enumerate(items)]
            return {"data": data, "usage": {"prompt_tokens": len(items), "total_tokens": len(items)}}
        if "questions" in body:
            answers = {name: {"type": "noul", "noul": 0.9} for name in body["questions"]}
            return {"model": body["model"], "answers": answers, "usage": {"input_tokens": 1, "output_tokens": 0}}
        schema = body.get("response_format", {}).get("json_schema", {}).get("schema")
        system = "".join(message["content"] for message in body["messages"][:-1])
        label = next((label for label in ("billing", "support") if label in text), "neutral")
        if schema:
            content = json.dumps(instance(schema))
        elif "JSON array of chosen labels" in system:
            content = json.dumps([label])
        elif "of these labels" in system:
            content = label if label in system else "neutral"
        elif "only yes or no" in system:
            content = "true"
        elif "decimal number" in system:
            content = "0.5"
        elif "DuckDB SQL" in system:
            content = "SELECT 42 AS answer"
        else:
            content = "answer to " + text
        return {
            "choices": [{"index": 0, "message": {"role": "assistant", "content": content}, "finish_reason": "stop"}],
            "usage": {"prompt_tokens": 5, "completion_tokens": 1, "total_tokens": 6},
        }

    def reset(self):
        with self.lock:
            calls, self.bodies, self.peak = len(self.bodies), [], 0
            self.seen.clear()
        return calls


class Session:
    def __init__(self, duckdb, mock):
        self.duckdb, self.mock = duckdb, mock
        self.setup = (
            f"SET duckdb_ai_provider='openai_compatible'; SET duckdb_ai_model='m'; SET duckdb_ai_retry_count=0;"
            f"SET duckdb_ai_base_url='{mock.url}';"
        )

    def shell(self, sql, database=":memory:", args=()):
        env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_", "TYPESAFE_"))}
        env.update(DUCKDB_AGENT_MODE="0", TYPESAFE_API_KEY="mock", TYPESAFE_BASE_URL=self.mock.url[:-3])
        return subprocess.run(
            [str(self.duckdb), "-init", os.devnull, "-batch", "-bail", "-jsonlines", *args, str(database)],
            env=env,
            input=self.setup + sql,
            text=True,
            capture_output=True,
            timeout=60,
            check=False,
        )

    def rows(self, sql, database=":memory:"):
        result = self.shell(sql, database)
        assert result.returncode == 0, result.stderr
        return [json.loads(line) for line in result.stdout.splitlines()]

    def fails(self, sql, *parts, database=":memory:"):
        result = self.shell(sql, database)
        assert result.returncode != 0, result.stdout
        for part in parts:
            assert part in result.stderr, (part, result.stderr)


def enrich(options, target="out", source="src", key="'id'", column="message"):
    return f"FROM ai_enrich('{source}', key := {key}, input := '{column}', target := '{target}', {options});"


def check(row, **expected):
    actual = {name: row[name] for name in expected}
    assert actual == expected, (actual, expected, row)


def every_task(session):
    schema = "{type: 'object', properties: {n: {type: 'integer'}}}"
    tasks = {
        "classify": "labels := ['billing', 'support'], label_descriptions := {billing: 'Money'}, instructions := 'Hm'",
        "classify_labels": "labels := ['billing', 'support']",
        "filter": "predicate := 'mentions money'",
        "extract": "instruction := 'the customer''s name'",
        "extract_record": f"response_schema := {schema}",
        "decide": "questions := {urgent: 'Is it urgent?'}, provider := 'typesafe'",
        "jev": "questions := {urgent: MAP {'true': 'It''s urgent', 'false': 'Can wait'}}, batch_size := 2",
        "summarize": "temperature := 0",
        "sentiment": "max_tokens := 20",
        "translate": "target_language := 'Dutch'",
        "fix_grammar": "log_tags := 'job=1'",
        "redact": "system_prompt := 'Be strict'",
        "score": "criteria := 'clarity'",
        "rerank": "query := 'billing help'",
        "embed": "",
        "similarity": "query := 'billing help'",
        "complete": "prompt := 'Reply to: {{input}}'",
        "complete_json": f"response_schema := {schema}",
        "sql": "schema_context := 'orders(id)'",
        "provider_call": "",
    }
    # Every task must be tested, so read the list from the error message.
    listed = session.shell(enrich("task := 'nope'")).stderr.split("Supported tasks: ")[1].split("\n")[0]
    assert set(listed.split(", ")) == set(tasks), listed
    sql = """CREATE TABLE src AS SELECT i AS id, 'question about billing ' || i AS message,
        '{"model":"m","messages":[{"role":"user","content":"hi ' || i || '"}]}' AS request FROM range(3) t(i);"""
    for task, options in tasks.items():
        column = "request" if task == "provider_call" else "message"
        sql += enrich(f"task := '{task}'{', ' if options else ''}{options}", target="t_" + task, column=column)
        sql += f"SELECT count(value) AS n, count(error) AS errors, min(error) AS error, typeof(any_value(value)) AS type FROM t_{task};"
        # Each task must recognize its own results.
        sql += enrich(f"task := '{task}'{', ' if options else ''}{options}", target="t_" + task, column=column)
    rows = session.rows(sql)
    types = {}
    for i, task in enumerate(tasks):
        first, saved, second = rows[3 * i : 3 * i + 3]
        check(first, task=task, status="done", succeeded=3, failed=0, remaining=0)
        assert (saved["n"], saved["errors"]) == (3, 0), (task, saved)
        check(second, status="done", up_to_date=3, calls=0, pending=0)
        types[task] = saved["type"]
    assert types["filter"] == "BOOLEAN" and types["score"] == "DOUBLE" and types["embed"].endswith("[]"), types
    assert types["classify_labels"] == "VARCHAR[]" and types["extract_record"].startswith("STRUCT"), types
    prompts = json.dumps(session.mock.bodies)
    assert "Reply to: question about billing 0" in prompts and "the customer's name" in prompts
    session.mock.reset()
    # The names of the row functions work too.
    row = session.rows("CREATE TABLE src AS SELECT 1 AS id, 'a' AS message;" + enrich("task := 'AI_Summarize'"))[0]
    check(row, task="summarize", succeeded=1)
    session.mock.reset()
    # JSON values keep their type, as in a direct call.
    options = """task := 'classify', labels := '["billing", "support"]'::JSON->'$[*]',
        request_options := {stop: '["END"]'::JSON}"""
    row = session.rows("CREATE TABLE src AS SELECT 1 AS id, 'billing' AS message;" + enrich(options))[0]
    check(row, task="classify", succeeded=1)
    body = session.mock.bodies[0]
    assert body["stop"] == ["END"] and 'labels: "billing", "support".' in body["messages"][0]["content"], body
    session.mock.reset()


def incremental(session):
    mock = session.mock
    source = """CREATE TABLE src AS SELECT i AS id, CASE WHEN i % 2 = 0 THEN 'billing ' ELSE 'support ' END || i % 10
        AS message FROM range(40) t(i); INSERT INTO src VALUES (100, NULL), (101, '  ');"""
    rows = session.rows(
        source
        + enrich(LABELS + ", dry_run := true")
        + "SELECT count(*) AS tables FROM duckdb_tables() WHERE table_name = 'out';"
    )
    check(rows[0], status="dry run", source_rows=42, skipped=2, pending=40, calls=10, reused=30, succeeded=0)
    assert rows[1] == {"tables": 0} and mock.reset() == 0

    rows = session.rows(
        source + enrich(LABELS)
        # One changed text, one new row with a known text, one deleted row.
        + "UPDATE src SET message = 'billing new' WHERE id = 1; INSERT INTO src VALUES (200, 'support 3');"
        + "DELETE FROM src WHERE id = 5;"
        + enrich(LABELS)
        # Transport options do not change the answers.
        + enrich(LABELS + ", timeout_seconds := 9, max_concurrent_requests := 2, log_tags := 'a=b', cache := true")
        + "SELECT count(*) AS n, count(DISTINCT id) AS ids, count(*) FILTER (starts_with(message, value)) AS good, "
        "any_value(o.model) AS model FROM out o JOIN src USING (id);"
    )
    check(rows[0], status="done", calls=10, reused=30, succeeded=40, up_to_date=0)
    check(rows[1], status="done", calls=1, reused=1, succeeded=2, up_to_date=38)
    check(rows[2], calls=0, up_to_date=40)
    assert rows[3] == {"n": 40, "ids": 40, "good": 40, "model": "m"}, rows[3]
    assert mock.reset() == 11

    # A different configuration never spends money silently.
    other = LABELS.replace("]", ", 'other']")
    session.fails(source + enrich(LABELS) + enrich(other), "40 rows", "refresh := true")
    assert mock.reset() == 10
    for change in ("temperature := 0.5", "model := 'n'", "version := '2'", "system_prompt := 'x'"):
        row = session.rows(source + enrich(LABELS) + enrich(f"{LABELS}, {change}, dry_run := true"))[1]
        check(row, outdated=40, pending=0, calls=0)
    # Another server can answer differently under the same model name.
    rows = session.rows(
        source
        + enrich(LABELS)
        + f"SET duckdb_ai_base_url='{mock.url}/';"
        + enrich(LABELS + ", dry_run := true")
        + f"SET duckdb_ai_base_url='{mock.url[:-3]}/other/v1';"
        + enrich(LABELS + ", dry_run := true")
        + enrich(LABELS + ", refresh := true")
    )
    check(rows[1], outdated=0, up_to_date=40)
    check(rows[2], outdated=40, pending=0, calls=0)
    check(rows[3], status="done", calls=10, reused=30, succeeded=40)
    mock.reset()
    rows = session.rows(
        source
        + enrich(LABELS)
        + enrich(other + ", dry_run := true, refresh := true")
        + enrich(other + ", refresh := true, max_rows := 15")
        + enrich(other + ", refresh := true")
        + enrich(other + ", refresh := true")
        + "SELECT count(*) AS n, count(DISTINCT config_hash) AS configs FROM out;"
    )
    check(rows[1], pending=40, calls=10, outdated=0)
    check(rows[2], status="partial", succeeded=15, remaining=25)
    check(rows[3], status="done", succeeded=25, up_to_date=15)
    check(rows[4], status="done", calls=0, up_to_date=40)
    assert rows[5] == {"n": 40, "configs": 1}
    assert mock.reset() == 20


def nothing_to_send(session):
    """The next statement reads the target, so a first run creates it even when it saves nothing."""
    count = "SELECT count(*) AS n FROM out;"
    rows = session.rows(
        "CREATE TABLE src(id INTEGER, message VARCHAR);"
        + enrich(LABELS)
        + count
        # A text of spaces, tabs and line breaks is empty too.
        + "INSERT INTO src VALUES (1, NULL), (2, ''), (3, chr(13) || chr(10) || chr(9) || ' ');"
        + enrich(LABELS)
        + count
        + "INSERT INTO src VALUES (4, 'billing');"
        + enrich(LABELS)
        + "SET duckdb_ai_max_requests_per_query = 0;"
        + enrich(LABELS, target="held_back")
        + "SELECT count(*) AS n FROM held_back;"
    )
    check(rows[0], status="done", source_rows=0, calls=0)
    check(rows[2], status="done", source_rows=3, skipped=3, calls=0)
    check(rows[4], status="done", source_rows=4, skipped=3, succeeded=1)
    check(rows[5], status="partial", succeeded=0, failed=0, remaining=1)
    assert rows[1] == rows[3] == rows[6] == {"n": 0}, rows
    assert session.mock.reset() == 1


def names_and_keys(session):
    table = '"my schema"."Tickets ""q"" x"'
    text = '"the ""text"" col"'
    rows = session.rows(
        f"""CREATE SCHEMA "my schema"; CREATE TABLE {table} AS
             SELECT i // 2 AS tenant, i % 2 AS "Row Id", 'billing 日本 ''x'' ' || i AS {text} FROM range(6) t(i);
           CREATE VIEW v AS FROM {table};
           -- A list of keys, an expression, a view and names that need quotes.
           FROM ai_enrich('v', key := ['tenant', 'Row Id'], input := '{text} || chr(10) || tenant',
               task := 'complete', prompt := 'It''s {{{{input}}}} 🦆', target := '"my schema"."res ult"');
           SELECT value, tenant, "Row Id" FROM "my schema"."res ult" ORDER BY tenant, "Row Id" LIMIT 1;
           FROM ai_enrich('{table}', key := ['tenant', 'Row Id'], input := 'THE "text" col',
               task := 'summarize', target := 'plain');
           -- The caller's search path applies.
           USE "my schema";
           FROM ai_enrich('{table.split('.')[1]}', key := ['tenant', 'Row Id'], input := 'the "text" col',
               task := 'summarize', target := 'here', dry_run := true);"""
    )
    check(rows[0], succeeded=6)
    assert rows[1] == {"value": "answer to It's billing 日本 'x' 0\n0 🦆", "tenant": 0, "Row Id": 0}, rows[1]
    check(rows[2], succeeded=6)
    check(rows[3], pending=6)
    session.mock.reset()

    # Session variables work in the input and in a view.
    rows = session.rows(
        """CREATE TABLE src AS SELECT i AS id, 'text ' || i AS message FROM range(4) t(i);
           CREATE VIEW recent AS FROM src WHERE id >= getvariable('since');
           SET VARIABLE since = 3; SET VARIABLE suffix = ' in Dutch';"""
        + enrich("task := 'summarize'", source="recent", column="message || getvariable(''suffix'')")
        + "SELECT id, value FROM out;"
    )
    check(rows[0], source_rows=1, skipped=0, succeeded=1)
    assert rows[1]["id"] == 3 and rows[1]["value"].endswith("text 3 in Dutch"), rows[1]
    session.mock.reset()

    # Key columns with common names.
    key = "['state', 'input', 'found', 'source', 's']"
    row = """CREATE TABLE src AS SELECT 1 AS state, 2 AS input, 3 AS found, 4 AS source, 5 AS s, 'a' AS message;"""
    rows = session.rows(row + enrich("task := 'summarize'", key=key) * 2 + "SELECT state, input, found, s FROM out;")
    check(rows[0], succeeded=1)
    check(rows[1], up_to_date=1, calls=0)
    assert rows[2] == {"state": 1, "input": 2, "found": 3, "s": 5}, rows[2]
    session.mock.reset()

    source = "CREATE TABLE src AS SELECT 1 AS id, 'a' AS message, 2 AS value;"
    for statement, *parts in (
        (enrich("task := 'summarise'"), "Did you mean", "summarize"),
        (enrich("task := 'classify'"), "needs labels"),
        (enrich(LABELS + ", predicate := 'x'"), '"predicate" does not apply to the task classify'),
        (enrich(LABELS + ", on_error := 'null'"), "saves the error"),
        (enrich("task := 'complete', prompt := 'x'"), "{{input}}"),
        (enrich("task := 'summarize', prompt := '{{input}}'"), "complete_json"),
        (enrich("task := 'summarize', examples := 'x'"), "examples"),
        (enrich("task := 'summarize'", column="a, b"), "one column or expression"),
        (enrich("task := 'summarize'", column="missing"), "missing"),
        (enrich("task := 'summarize'", key="'value'"), "Rename it in a view"),
        (enrich("task := 'summarize'", key="[]"), "key"),
        (enrich("task := 'summarize'", source="gone"), "gone"),
        (enrich("task := 'summarize'", source="src; DROP TABLE src"), "rror"),
        (enrich("task := 'summarize'", target="src"), "was not created by ai_enrich"),
        (enrich("task := 'summarize'", target="no_schema.out"), "no_schema"),
        ("INSERT INTO src VALUES (1, 'b', 3);" + enrich("task := 'summarize'"), "not unique"),
        ("INSERT INTO src VALUES (NULL, 'b', 3);" + enrich("task := 'summarize'"), "no key"),
        ("CREATE TEMP TABLE tmp AS FROM src;" + enrich("task := 'summarize'", source="tmp"), "temporary tables"),
        ("BEGIN;" + enrich("task := 'summarize'"), "outside a transaction"),
        ("SET duckdb_ai_provider='openai'; RESET duckdb_ai_base_url;" + enrich("task := 'summarize'"), "API"),
    ):
        session.fails(source + statement, *parts)
    assert session.mock.reset() == 0, "no invalid request may reach the provider"
    session.fails(
        source + enrich("task := 'summarize'") + enrich("task := 'filter', predicate := 'x'"), "returns BOOLEAN"
    )
    session.mock.reset()


def limits(session):
    source = "CREATE TABLE src AS SELECT i AS id, 'billing ' || i AS message FROM range(100) t(i);"
    session.fails(source + enrich(LABELS + ", max_calls := 99"), "needs 100 calls", "max_calls := 100")
    assert session.mock.reset() == 0
    rows = session.rows(
        source
        + enrich(LABELS + ", max_rows := 30, max_calls := 30")
        + "SET duckdb_ai_max_requests_per_query = 20;"
        + enrich(LABELS)
        + "RESET duckdb_ai_max_requests_per_query;"
        + enrich(LABELS)
        + "SELECT count(*) AS n, count(error) AS errors FROM out;"
    )
    check(rows[0], status="partial", calls=30, succeeded=30, remaining=70)
    # The limit covers the whole run, and rows it held back are not marked as failed.
    check(rows[1], status="partial", succeeded=20, failed=0, remaining=50)
    assert "duckdb_ai_max_requests_per_query" in rows[1]["first_error"]
    check(rows[2], status="done", succeeded=50)
    assert rows[3] == {"n": 100, "errors": 0}
    assert session.mock.reset() == 100
    # The budget of a tenant is a limit as well: rows that it holds back keep all their attempts.
    tenant = LABELS + ", provider := 'openai', model := 'gpt-5.4-mini', tenant := 'acme', tenant_budget_usd := "
    secret = f"CREATE SECRET (TYPE duckdb_ai, AI_PROVIDER 'openai', API_KEY 'mock', BASE_URL '{session.mock.url}');"
    rows = session.rows(secret + source + enrich(tenant + "0") * 4 + enrich(tenant + "100"))[1:]
    for row in rows[:4]:
        check(row, status="partial", succeeded=0, failed=0, gave_up=0, remaining=100)
        assert "remaining tenant_budget_usd" in row["first_error"], row
    check(rows[4], status="done", succeeded=100)
    assert session.mock.reset() == 100
    # An evaluation accepts no options for its calls, but max_concurrent_requests still applies to the run.
    secret = f"CREATE SECRET (TYPE duckdb_ai, AI_PROVIDER 'openai_compatible', BASE_URL '{session.mock.url}');"
    with tempfile.TemporaryDirectory() as directory:
        database = Path(directory) / "db"
        session.rows(
            secret
            + source
            + """CREATE TABLE cases AS SELECT i AS case_id, 'case ' || i AS input, 'answer to case ' || i AS expected
                 FROM range(40) t(i);
               SELECT if(count(*) FILTER (selected) = 1, 1, error('no winner')) AS ok
               FROM ai_eval('cases', models := ['openai_compatible/m'], min_lower_bound := 0.5,
                            cost_per_1000 := MAP {'openai_compatible/m': 0.1});""",
            database,
        )
        session.mock.reset()
        session.mock.delay = 0.01
        evaluated = "task := 'complete', model := 'auto', eval := 'cases', max_concurrent_requests := 2"
        check(session.rows(secret + enrich(evaluated), database)[1], status="done", succeeded=100)
        assert session.mock.peak == 2, session.mock.peak
        session.mock.delay = 0
        session.mock.reset()


def failures(session):
    mock = session.mock
    source = "CREATE TABLE src AS SELECT i AS id, 'billing ' || i AS message FROM range(100) t(i);"
    # One bad row does not stop the others, keeps its old value and is given up after max_attempts.
    mock.status = lambda text, _: 400 if "bad" in text else 200
    rows = session.rows(
        source
        + enrich(LABELS)
        + "UPDATE src SET message = 'bad' WHERE id = 7; INSERT INTO src VALUES (100, 'bad too');"
        + enrich(LABELS)
        + "SELECT id, value, failed_attempts AS attempts, contains(error, '400') AS shown FROM out WHERE error IS NOT NULL ORDER BY id;"
        + enrich(LABELS)
        + enrich(LABELS)
        + enrich(LABELS)
        + enrich(LABELS + ", max_attempts := 4")
        + "UPDATE src SET message = 'billing again' WHERE id >= 7;"
        + enrich(LABELS)
        + "SELECT count(value) AS n, count(error) AS errors, sum(failed_attempts)::INT AS attempts FROM out;"
    )
    check(rows[1], status="partial", succeeded=0, failed=2, up_to_date=99)
    assert rows[2] == {"id": 7, "value": "billing", "attempts": 1, "shown": True}, rows[2]
    assert rows[3] == {"id": 100, "value": None, "attempts": 1, "shown": True}, rows[3]
    check(rows[4], failed=2)
    check(rows[5], failed=2)
    check(rows[6], gave_up=2, calls=0, pending=0)
    check(rows[7], failed=2, gave_up=0)
    check(rows[8], succeeded=94, failed=0, calls=1)
    assert rows[9] == {"n": 101, "errors": 0, "attempts": 0}, rows[9]
    mock.reset()

    # New rows go before rows that failed, whatever the default order of the session is.
    for order in ("asc", "desc"):
        rows = session.rows(
            f"SET default_order = '{order}';"
            "CREATE TABLE src AS SELECT i AS id, IF(i BETWEEN 1 AND 4, 'bad ', 'billing ') || i AS message"
            " FROM range(6) t(i);"
            + enrich(LABELS + ", max_rows := 5")
            + "SELECT list(id ORDER BY id ASC) AS ids FROM out;"
            + enrich(LABELS + ", max_rows := 1")
        )
        check(rows[0], succeeded=1, failed=4, remaining=1)
        assert rows[1] == {"ids": [0, 1, 2, 3, 4]}, (order, rows[1])
        check(rows[2], succeeded=1, failed=0, remaining=4)
        mock.reset()

    # A reply or a message of the provider that mentions HTTP 401 or 503 is still the failure of its row.
    quoted = (
        "INSERT INTO src VALUES (200, 'neutral HTTP 401'), (201, 'bad: HTTP 503'), (202, 'neutral: request failed');"
    )
    mock.status = lambda text, _: 400 if "bad" in text else 200
    mock.quote = True
    rows = session.rows(
        source + quoted + enrich(LABELS) * 4 + "SELECT error FROM out WHERE error IS NOT NULL ORDER BY id;"
    )
    for row in rows[:3]:
        check(row, status="partial", failed=3)
    check(rows[3], status="done", gave_up=3, calls=0)
    assert ["HTTP 401" in rows[4]["error"], "HTTP 503" in rows[5]["error"]] == [True, True], rows[4:]
    mock.quote = False
    mock.reset()

    # A model that is missing on the server or a wrong key stops the run, and no row is given up for it. Gemini and xAI
    # answer a wrong key with status 400.
    few = "CREATE TABLE src AS SELECT i AS id, 'billing ' || i AS message FROM range(3) t(i);"
    for status, mock.error in ((404, "mock error"), (400, "API key not valid. Please pass a valid API key.")):
        with tempfile.TemporaryDirectory() as directory:
            database = Path(directory) / "db"
            session.rows(few, database)
            mock.status = lambda *_, status=status: status
            for _ in range(4):
                session.fails(enrich(LABELS), str(status), "3 rows remain", database=database)
            mock.status = lambda *_: 200
            check(session.rows(enrich(LABELS), database)[0], status="done", succeeded=3)
    mock.error = "mock error"
    # With fallback models, the errors of all of them count.
    fallback = f"""CREATE SECRET backup (TYPE duckdb_ai, AI_PROVIDER 'openai_compatible', MODEL 'b',
        BASE_URL '{mock.url}');"""
    for status, attempts in ((503, 0), (400, 1)):
        mock.status = lambda *_, status=status: status
        rows = session.rows(
            fallback
            + few
            + enrich(LABELS + ", fallback := ['backup']")
            + "SELECT failed_attempts AS attempts, error FROM out LIMIT 1;"
        )
        assert rows[-1]["attempts"] == attempts and "No model answered" in rows[-1]["error"], rows
    mock.reset()

    # A wrong key fails after the first calls, saves nothing and leaves no table behind.
    mock.status = lambda *_: 401
    session.fails(source + enrich(LABELS), "every call in a batch failed", "401", "100 rows remain")
    assert mock.reset() == 16
    with tempfile.TemporaryDirectory() as directory:
        database = Path(directory) / "db"
        session.fails(source + enrich(LABELS), database=database)
        assert session.rows("SELECT count(*) AS n FROM duckdb_tables();", database) == [{"n": 1}]
        # An outage halfway keeps what was paid for, and the next run only sends the rest.
        mock.reset()
        answered = []

        def outage(text, _):
            with mock.lock:
                answered.append(text)
                return 200 if len(answered) <= 40 else 503

        mock.status = outage
        session.rows("INSERT INTO src SELECT i, 'support ' || i FROM range(100, 400) t(i);", database)
        session.fails(enrich(LABELS), "503", "run it again", database=database)
        saved = session.rows("SELECT count(*) FILTER (error IS NULL) AS n FROM out;", database)[0]["n"]
        assert 16 <= saved <= 40, saved
        mock.status = lambda *_: 200
        mock.reset()
        row = session.rows(enrich(LABELS), database)[0]
        check(row, status="done", succeeded=400 - saved, up_to_date=saved, gave_up=0)
        assert mock.reset() == 400 - saved
        # One row whose provider is overloaded or slow does not fail the run and is never given up.
        session.rows("UPDATE src SET message = 'billing 503' WHERE id = 5;", database)
        for status in (503, 408, 503, 429):
            mock.status = lambda *_, status=status: status
            check(session.rows(enrich(LABELS), database)[0], status="partial", failed=1, gave_up=0, up_to_date=399)
        mock.status = lambda *_: 200
        check(session.rows(enrich(LABELS), database)[0], status="done", succeeded=1)
        mock.reset()
        # A database that cannot be written fails before any call.
        session.rows("UPDATE src SET message = message || '!';", database)
        result = session.shell(enrich(LABELS), database, args=["-readonly"])
        assert result.returncode != 0 and "read-only" in result.stderr, result.stderr
        assert mock.reset() == 0
    # An account without credit stops the run at once, like a wrong key, and saves nothing.
    mock.status = lambda *_: 402
    session.fails(source + enrich(LABELS), "every call in a batch failed", "402", "100 rows remain")
    assert mock.reset() == 16
    # Texts that always fail are given up in turn, so they cannot block the rows behind them.
    mock.status = lambda text, _: 400 if "bad" in text else 200
    sql = "CREATE TABLE src AS SELECT i AS id, 'bad ' || i AS message FROM range(16) t(i);"
    run = enrich(LABELS)
    with tempfile.TemporaryDirectory() as directory:
        database = Path(directory) / "db"
        session.fails(sql + run, "400", database=database)
        session.fails(run, "400", database=database)
        session.fails(run, "400", database=database)
        row = session.rows("INSERT INTO src VALUES (99, 'billing');" + run, database)[0]
        check(row, gave_up=16, succeeded=1)
    mock.status = lambda *_: 200
    mock.reset()


def speed(session):
    mock = session.mock
    # The connections stay busy: 16 at once by default, also while results are saved.
    mock.delay = 0.05
    source = "CREATE TABLE src AS SELECT i AS id, 'billing ' || i AS message FROM range(400) t(i);"
    row = session.rows(source + enrich(LABELS + ", max_concurrent_requests := 16"))[0]
    assert mock.peak == 16, mock.peak
    # 400 calls of 50 ms on 16 connections need 1.25 s. The probe batch adds one round.
    assert row["elapsed_ms"] < 3500, row
    mock.reset()
    mock.delay = 0


def concurrent(library, mock):
    """Two connections enriching the same table never pay twice, and an interrupt stops the calls."""
    db = ctypes.CDLL(str(library.resolve()))
    ptr = ctypes.c_void_p
    db.duckdb_open.argtypes = [ctypes.c_char_p, ctypes.POINTER(ptr)]
    db.duckdb_connect.argtypes = [ptr, ctypes.POINTER(ptr)]
    db.duckdb_query.argtypes = [ptr, ctypes.c_char_p, ptr]
    db.duckdb_interrupt.argtypes = [ptr]
    db.duckdb_disconnect.argtypes = [ctypes.POINTER(ptr)]
    db.duckdb_close.argtypes = [ctypes.POINTER(ptr)]
    handle, first, second = ptr(), ptr(), ptr()
    assert db.duckdb_open(None, ctypes.byref(handle)) == 0
    try:
        for connection in (first, second):
            assert db.duckdb_connect(handle, ctypes.byref(connection)) == 0
            for setting in ("provider='openai_compatible'", "model='m'", f"base_url='{mock.url}'"):
                assert db.duckdb_query(connection, f"SET duckdb_ai_{setting}".encode(), None) == 0
        source = "CREATE TABLE src AS SELECT i AS id, 'billing ' || i AS message FROM range({}) t(i)"
        assert db.duckdb_query(first, source.format(60).encode(), None) == 0
        mock.delay = 0.02
        states = []
        run = enrich(LABELS).encode()
        threads = [
            threading.Thread(target=lambda c=c: states.append(db.duckdb_query(c, run, None))) for c in (first, second)
        ]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        assert states == [0, 0] and mock.reset() == 60

        assert db.duckdb_query(first, ("CREATE OR REPLACE " + source[7:]).format(5000).encode(), None) == 0
        mock.delay = 0.05
        states.clear()
        thread = threading.Thread(target=lambda: states.append(db.duckdb_query(first, run, None)))
        thread.start()
        while len(mock.bodies) < 200:
            time.sleep(0.01)
        start = time.monotonic()
        db.duckdb_interrupt(first)
        thread.join()
        assert states == [1] and time.monotonic() - start < 2
        time.sleep(0.2)
        stopped = mock.reset()
        assert stopped < 1000, stopped
        # Finished work survives the interrupt.
        mock.delay = 0
        assert db.duckdb_query(first, b"SELECT error('empty') FROM out HAVING count(*) < 100", None) == 0
        assert db.duckdb_query(second, run, None) == 0
        assert mock.reset() < 5000 - 60
    finally:
        for connection in (first, second):
            db.duckdb_disconnect(ctypes.byref(connection))
        db.duckdb_close(ctypes.byref(handle))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    parser.add_argument("--library", type=Path)
    args = parser.parse_args()
    mock = Mock()
    session = Session(args.duckdb, mock)
    for test in (every_task, incremental, nothing_to_send, names_and_keys, limits, failures, speed):
        test(session)
        print("ok", test.__name__)
    if args.library:
        concurrent(args.library, mock)
        print("ok concurrent")


if __name__ == "__main__":
    main()
