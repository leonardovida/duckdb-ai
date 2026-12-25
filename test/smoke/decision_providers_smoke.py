#!/usr/bin/env python3
"""Local-only ai_decide contracts for every supported decision-model API."""
import json
import os
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

# Keep the DuckDB CLI on its default box output when a coding agent runs these tests.
os.environ["DUCKDB_AGENT_MODE"] = "0"


def answer_for(question, marker, include_type):
    kind = question["type"]
    if kind == "noul":
        answer = {"noul": 0.8}
    elif kind == "choice":
        labels = list(question["criteria"])
        choice = "outside labels" if marker == "bad-label" else labels[-1]
        answer = {
            "choice": choice,
            "confidence": 0.9,
            "probabilities": {label: float(label == choice) for label in labels},
        }
    else:
        answer = {
            "score": 1.25,
            "confidence": 0.6,
            "legend": {str(i): level for i, level in enumerate(question["criteria"])},
            "probabilities": {"0": 0.1, "1": 0.55, "2": 0.35},
        }
    if marker == "full-range":
        # Gemini Decision 2 uses the whole range from 0 to 1. Its confidence in a score is not the top probability.
        answer = {
            "noul": {"noul": 1.0, "confidence": 1.0},
            "choice": {**answer, "confidence": 0.99} if kind == "choice" else None,
            "score": {
                "score": 1.12,
                "confidence": 0.73,
                "probabilities": {"0": 0.03, "1": 0.83, "2": 0.15},
            },
        }[kind]
    if marker == "rounded":
        # A server with 32-bit probabilities adds 1e-8 * 1 + 1.0 * 2 for an answer that is certain.
        answer = {
            "noul": {"noul": 1.00000012},
            "choice": {**answer, "confidence": 1.00000018} if kind == "choice" else None,
            "score": {
                "score": 2.00000001,
                "confidence": 1.00000018,
                "probabilities": {"0": -1e-9, "1": 1e-8, "2": 1.00000012},
            },
        }[kind]
    if marker == "bad-map" and kind == "choice":
        answer["probabilities"][labels[0]] = 1.1
    if marker == "no-map":
        answer.pop("probabilities", None)
    if include_type:
        answer["type"] = kind
    return answer


def run(duckdb_path):
    requests = []

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            requests.append((self.path, self.headers.get("Authorization"), body))
            marker = body.get("state")
            cloudflare = "/ai/run/" in self.path
            if self.path.endswith("/v1beta/decisions"):
                assert self.headers.get("x-goog-api-key") == "gemini-mock-key"
                assert not self.headers.get("Authorization")
                assert "state" not in body and body["model"] in ("gemini-decision-1", "gemini-decision-2")
                marker = body["input"]
                answers = {
                    name: answer_for(question, marker, include_type=marker != "missing-type")
                    for name, question in reversed(list(body["questions"].items()))
                }
                result = {
                    "answers": answers,
                    "usage": {"total_input_tokens": 120, "total_output_tokens": 0, "total_tokens": 120},
                }
                if marker == "blocked":
                    del result["answers"]
                    result["prompt_feedback"] = {"block_reason": "blocklist", "block_reason_message": "Listed term"}
            elif "input" in body:
                # The OpenAI wire format uses arrays and echoes names. Reverse order to check lookup by name.
                answers = []
                for question in body["questions"]:
                    kind = question["type"]
                    answer = {"name": question["name"], "type": kind}
                    if body["input"] == "refusal":
                        answer["type"] = "refusal"
                    elif kind == "predicate":
                        answer["probability"] = 0.8
                    elif kind == "score":
                        answer.update(
                            score=1.25,
                            confidence=0.6,
                            probabilities=[
                                {"value": i, "label": level["label"], "probability": [0.1, 0.55, 0.35][i]}
                                for i, level in enumerate(question["levels"])
                            ],
                        )
                    else:
                        answer.update(
                            choice="technical",
                            confidence=0.9,
                            probabilities=[
                                {"value": c["value"], "probability": float(c["value"] == "technical")}
                                for c in question["choices"]
                            ],
                        )
                    answers.append(answer)
                if body["input"] == "partial":
                    answers.pop()
                if body["input"] == "duplicate":
                    answers[-1]["name"] = answers[0]["name"]
                result = {
                    "model": body["model"],
                    "answers": answers[::-1],
                    "usage": {
                        "input_tokens": 100,
                        "output_tokens": 0,
                        "total_tokens": 100,
                        "input_tokens_details": {"cached_tokens": 20, "cache_write_tokens": 10},
                    },
                }
            elif "fields" in body:
                result = {
                    "model": body["model"],
                    "answers": {"amount": {"type": "number", "value": 45}},
                    "usage": {"input_tokens": 60, "output_tokens": 0},
                }
            else:
                answers = {
                    name: answer_for(question, marker, include_type=not self.path.endswith("/decisions"))
                    for name, question in body["questions"].items()
                }
                if marker == "missing-answer":
                    answers = {}
                result = {"model": body["model"], "answers": answers, "usage": {"input_tokens": 40, "output_tokens": 0}}
            if cloudflare:
                result = {"result": result, "success": True, "errors": [], "messages": []}
                if marker == "cf-failure":
                    errors = [{"code": 7009, "message": "Upstream service unavailable"}]
                    result.update({"result": None, "success": False, "errors": errors})
            data = json.dumps(result).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f"http://127.0.0.1:{server.server_port}"
    prefixes = (
        "GEMINI_",
        "OPENAI_",
        "DUCKDB_AI_",
        "TYPESAFE_",
        "CLOUDFLARE_",
        "CF_",
        "PERPLEXITY_",
        "OLLAMA_",
        "SYSTEMONE_",
    )
    env = {k: v for k, v in os.environ.items() if not k.startswith(prefixes)}
    env.update(
        GEMINI_API_KEY="gemini-mock-key",
        GEMINI_BASE_URL=base + "/v1beta/openai",
        GEMINI_MODEL="gemini-3.8-flash",
        OPENAI_API_KEY="openai-mock-key",
        OPENAI_BASE_URL=base + "/v1",
        TYPESAFE_API_KEY="jev-mock-key",
        TYPESAFE_BASE_URL=base + "/v1",
        CLOUDFLARE_API_KEY="cf-mock-key",
        CLOUDFLARE_BASE_URL=base + "/client/v4/accounts/acct/ai/v1",
        PERPLEXITY_API_KEY="pplx-mock-key",
        PERPLEXITY_BASE_URL=base,
        OLLAMA_BASE_URL=base,
        OLLAMA_MODEL="qwen3.8:27b",
        SYSTEMONE_API_KEY="s1-mock-key",
        SYSTEMONE_BASE_URL=base + "/v1",
    )

    def query(sql, error=None):
        process = subprocess.run(
            [str(duckdb_path), "-unsigned", "-batch", "-bail", "-json"],
            input="LOAD ai; " + sql,
            text=True,
            capture_output=True,
            env=env,
            timeout=30,
        )
        if error:
            assert process.returncode != 0 and error in process.stderr, process.stderr
            return None
        assert process.returncode == 0, process.stderr
        output = process.stdout.strip()
        rows = []
        while output:
            rows, end = json.JSONDecoder().raw_decode(output)
            output = output[end:].lstrip()
        return rows

    questions = """{
        team: MAP {'billing': 'Payments and refunds', 'technical': 'Errors and outages'},
        severity: ['Routine', 'Degraded', 'Blocked'],
        urgent: MAP {'true': 'Needs action now', 'false': 'Can wait'}
    }"""
    expected = {
        "team": "technical",
        "team_confidence": 0.9,
        "severity": 1.25,
        "severity_confidence": 0.6,
        "urgent": 0.8,
    }

    def decide(state, options, question_sql=questions):
        sql = f"SELECT d.* FROM (SELECT ai_decide({state}, {question_sql}{options}) AS d);"
        return query(sql)

    try:
        # Single-row providers: the row text is the state and questions keep string instructions.
        cases = [
            ("ollama", "", "/v1/systemone", None, "nimble"),
            ("ollama", ", model := 'tev1'", "/v1/systemone", None, "tev1"),
            ("cloudflare", "", "/client/v4/accounts/acct/ai/run/@cf/cloudflare/clef", "Bearer cf-mock-key", "clef"),
            (
                "cloudflare",
                ", model := '@cf/cloudflare/clef-flash'",
                "/client/v4/accounts/acct/ai/run/@cf/cloudflare/clef-flash",
                "Bearer cf-mock-key",
                "clef-flash",
            ),
            ("perplexity", "", "/v1/decisions", "Bearer pplx-mock-key", "pplx-decider-v1.1-27b"),
            ("systemone", ", model := 'clm-latest'", "/v1/systemone", "Bearer s1-mock-key", "clm-latest"),
        ]
        for provider, extra, path, auth, model in cases:
            requests.clear()
            rows = decide("'Checkout fails for everyone'", f", provider := '{provider}'{extra}")
            assert rows == [expected], (provider, rows)
            assert len(requests) == 1, (provider, requests)
            sent_path, sent_auth, body = requests[0]
            assert sent_path == path, (provider, sent_path)
            assert sent_auth == auth, (provider, sent_auth)
            assert body["model"] == model, (provider, body)
            assert body["state"] == "Checkout fails for everyone", body
            assert list(body["questions"]) == ["q0", "q1", "q2"], body
            assert [q["type"] for q in body["questions"].values()] == ["choice", "score", "noul"], body
            assert all(isinstance(q["instructions"], str) for q in body["questions"].values()), body

        # Single-row providers send one request per non-null row.
        requests.clear()
        rows = query(
            f"""SELECT d.* FROM (SELECT i, ai_decide(t, {questions}, provider := 'perplexity') AS d
            FROM (VALUES (1, 'a'), (2, NULL), (3, 'b')) v(i, t)) ORDER BY i;"""
        )
        assert rows == [expected, dict.fromkeys(expected), expected], rows
        assert sorted(r[2]["state"] for r in requests) == ["a", "b"], requests

        # Options shared with the other model functions reach the usage events, the tenant and the plan.
        requests.clear()
        shared = "provider := 'ollama', tenant := 'acme', log_tags := 'job=labels', deadline_ms := 20000"
        prices = "input_token_price_per_million := 5"
        rows = query(
            f"""CREATE TABLE d AS SELECT ai_decide('a', {{urgent: 'Urgent?'}}, {shared}, {prices}) AS d;
            SELECT tags, tenant, estimated_cost_usd FROM ai_usage();"""
        )
        assert rows == [{"tags": "job=labels", "tenant": "acme", "estimated_cost_usd": 0.0002}], rows
        rows = query(
            f"SELECT p.estimated_cost_usd / p.estimated_input_tokens * 1000000 AS price FROM (SELECT "
            f"ai_decision_plan('a', {{urgent: 'Urgent?'}}, {shared}, {prices}) AS p);"
        )
        assert round(rows[0]["price"], 6) == 5 and len(requests) == 1, (rows, requests)

        # An error policy that is set for all functions works here too. A failed row is NULL.
        for policy in ("null", "capture"):
            rows = query(
                f"""SET duckdb_ai_on_error = '{policy}';
                SELECT ai_decide('missing-answer', {questions}, provider := 'perplexity') AS d;"""
            )
            assert rows == [{"d": None}], (policy, rows)
        rows = query(
            f"""SET duckdb_ai_on_error = 'capture';
            SELECT d.error FROM (SELECT ai_decide('missing-answer', {questions}, provider := 'perplexity',
                                                  return_result := true) AS d);"""
        )
        assert "missing or mismatched" in rows[0]["error"], rows

        # TypeSafe keeps row batching: three rows share one request.
        requests.clear()
        rows = query(
            f"""SELECT d.* FROM (SELECT ai_decide(t, {questions}, provider := 'typesafe') AS d
            FROM (VALUES ('a'), ('b'), ('c')) v(t));"""
        )
        assert rows == [expected] * 3, rows
        assert len(requests) == 1 and requests[0][0] == "/v1/systemone", requests
        assert requests[0][2]["state"] == "" and len(requests[0][2]["questions"]) == 9, requests
        assert requests[0][2]["model"] == "jev-latest", requests

        # Preview is one row, never calls a model, and represents exactly the body of a one-row call.
        for provider, model in (
            ("gemini", "gemini-decision-1"),
            ("gemini", "gemini-decision-2"),
            ("cloudflare", "clef-2"),
            ("cloudflare", "clef-omni"),
            ("perplexity", "pplx-decider-v1.3"),
            ("perplexity", "pplx-decider-flash-latest"),
            ("typesafe", "jev-1.14.0"),
            ("ollama", "d3"),
        ):
            requests.clear()
            options = f"provider := '{provider}', model := '{model}'"
            spec = "{urgent: 'Does this need a reply today?', team: MAP {'sales': 'Sales', 'support': 'Support'}}"
            preview = query(f"SELECT ai_decision_request_json('é', {spec}, {options}) AS body;")
            assert not requests
            rows = query(f"SELECT ai_decide('é', {spec}, {options}, return_result := true) AS r;")
            assert len(requests) == 1 and requests[0][2] == json.loads(preview[0]["body"]), requests
            assert rows == [
                {
                    "r": {
                        "value": {"urgent": 0.8, "team": "support", "team_confidence": 0.9},
                        "error": None,
                        "provider": provider,
                        "model": model,
                    }
                }
            ], rows

        requests.clear()
        rows = query(
            f"""
            CREATE TEMP TABLE results AS
            SELECT i, ai_decide(t, {questions}, provider := 'perplexity', model := 'pplx-decider-v1.3',
                                return_result := true, include_probabilities := true, max_request_bytes := 1024) AS r
            FROM (VALUES (1,'ok'),(2,'bad-map'),(3,NULL),(4,'no-map'),(5,repeat('x', 1024)),
                        (6,'missing-answer'),(7,'bad-label')) v(i,t);
            SELECT r IS NULL AS skipped, r.value.team AS team, r.value.urgent AS urgent,
                   r.value.team_probabilities['technical'] AS p, r.value.severity_probabilities['1'] AS medium,
                   r.error AS error, r.provider AS provider, r.model AS model FROM results ORDER BY i;
            """
        )
        assert len(requests) == 5, requests
        assert rows[0]["team"] == "technical" and rows[0]["p"] == 1 and rows[0]["medium"] == 0.55, rows
        assert rows[2]["skipped"] and rows[2]["provider"] is None and rows[2]["error"] is None, rows
        assert rows[3]["team"] == "technical" and rows[3]["p"] is None and rows[3]["medium"] is None, rows
        for i, error in (
            (1, "Probability outside"),
            (4, "max_request_bytes"),
            (5, "missing or mismatched"),
            (6, "outside the declared"),
        ):
            assert error in rows[i]["error"] and not rows[i]["skipped"], rows[i]
            assert rows[i]["team"] is None and rows[i]["urgent"] is None and rows[i]["p"] is None, rows[i]
            assert rows[i]["model"] == "pplx-decider-v1.3" and rows[i]["provider"] == "perplexity", rows[i]

        requests.clear()
        rows = query(
            f"""CREATE TEMP TABLE saved AS
            SELECT ai_jev(i, {questions}, return_result := true, include_probabilities := true) AS r FROM range(65) t(i);
            SELECT count(*) AS n FROM saved
            WHERE r.value.team_probabilities['technical'] = 1 AND r.value.severity = 1.25 AND r.error IS NULL;"""
        )
        assert rows == [{"n": 65}] and len(requests) == 3, (rows, len(requests))

        # Gemini uses keyed answers, input instead of state and a distinct authentication header.
        requests.clear()
        preview = query(f"SELECT ai_decision_request_json('ok', {questions}, provider := 'google') AS body;")
        assert requests == []
        rows = query(
            f"""CREATE TEMP TABLE saved AS
            SELECT ai_decide('ok', {questions}, provider := 'gemini', return_result := true,
                             include_probabilities := true, use_builtin_model_prices := true) AS r;
            SELECT r.value.team AS team, r.value.team_probabilities['technical'] AS p,
                   r.value.severity_probabilities['1'] AS medium, r.value.urgent AS urgent,
                   r.model AS model, r.provider AS provider, r.error AS error,
                   prompt_tokens, completion_tokens, total_tokens, estimated_cost_usd AS cost
            FROM saved CROSS JOIN ai_usage();"""
        )
        assert len(requests) == 1 and requests[0][:2] == ("/v1beta/decisions", None), requests
        body = requests[0][2]
        assert body == json.loads(preview[0]["body"]) and body["input"] == "ok", body
        assert body["questions"]["q2"]["criteria"] == {
            "true_description": "Needs action now",
            "false_description": "Can wait",
        }
        assert len(rows) == 1 and abs(rows[0].pop("cost") - 0.000012) < 1e-12, rows
        assert rows == [
            {
                "team": "technical",
                "p": 1,
                "medium": 0.55,
                "urgent": 0.8,
                "model": "gemini-decision-1",
                "provider": "gemini",
                "error": None,
                "prompt_tokens": 120,
                "completion_tokens": 0,
                "total_tokens": 120,
            }
        ], rows
        query(
            "SELECT ai_decide('missing-type', {u:'Urgent?'}, provider := 'gemini');",
            error="missing or mismatched answer",
        )
        assert "criteria" not in requests[-1][2]["questions"]["q0"]
        rows = query(
            f"""CREATE TEMP TABLE newer AS
            SELECT ai_decide('full-range', {questions}, provider := 'gemini', model := 'gemini-decision-2',
                             use_builtin_model_prices := true) AS d;
            SELECT d.urgent AS urgent, d.severity AS severity, d.severity_confidence AS confidence, model,
                   estimated_cost_usd AS cost
            FROM newer CROSS JOIN ai_usage();"""
        )
        assert len(rows) == 1 and abs(rows[0].pop("cost") - 0.000012) < 1e-12, rows
        assert rows == [{"urgent": 1, "severity": 1.12, "confidence": 0.73, "model": "gemini-decision-2"}], rows
        for provider in ("perplexity", "gemini"):
            rows = query(
                f"""SELECT unnest(ai_decide('rounded', {questions}, provider := '{provider}',
                                         include_probabilities := true));"""
            )
            assert rows[0]["urgent"] == 1 and rows[0]["severity"] == 2 and rows[0]["severity_confidence"] == 1, rows
            assert rows[0]["team_confidence"] == 1, rows
        rows = query(
            f"""SELECT ai_provider_call('{json.dumps(body)}', provider := 'gemini',
                api := 'decisions', base_url := '{base}/v1beta/decisions') AS r;"""
        )
        assert json.loads(rows[0]["r"])["answers"]["q0"]["choice"] == "technical", rows
        assert requests[-1][0] == "/v1beta/decisions", requests

        # A blocked input has a reason instead of answers. The tokens still count.
        rows = query(
            """CREATE TEMP TABLE blocked AS
            SELECT ai_decide('blocked', {u: 'Urgent?'}, provider := 'gemini', return_result := true) AS r;
            SELECT r.value AS value, r.error AS error, total_tokens FROM blocked CROSS JOIN ai_usage();"""
        )
        assert "declined to answer (content_filter: blocklist: Listed term)" in rows[0].pop("error"), rows
        assert rows == [{"value": None, "total_tokens": 120}], rows
        body = json.dumps({**requests[-1][2], "input": "blocked"})
        rows = query(
            f"""SELECT ai_provider_call('{body}', provider := 'gemini', api := 'decisions',
                                        base_url := '{base}/v1beta/decisions') AS r;"""
        )
        assert json.loads(rows[0]["r"])["prompt_feedback"]["block_reason"] == "blocklist", rows

        # OpenAI has a separate decisions endpoint and price from chat using the same model.
        requests.clear()
        preview = query(f"SELECT ai_decision_request_json('ok', {questions}, provider := 'openai') AS body;")
        assert requests == []
        rows = query(
            f"""SET duckdb_ai_model = 'gpt-6.3-astra';
            CREATE TEMP TABLE saved AS
            SELECT ai_decide('ok', {questions}, provider := 'openai', return_result := true,
                             include_probabilities := true, use_builtin_model_prices := true) AS r;
            SELECT r.value.team AS team, r.value.team_probabilities['technical'] AS p,
                   r.value.severity_probabilities['1'] AS medium, r.value.urgent AS urgent,
                   r.model AS model, r.provider AS provider, r.error AS error,
                   estimated_cost_usd AS cost FROM saved CROSS JOIN ai_usage();"""
        )
        assert len(requests) == 1 and requests[0][:2] == ("/v1/decisions", "Bearer openai-mock-key"), requests
        body = requests[0][2]
        assert body == json.loads(preview[0]["body"]) and body["input"] == "ok" and "state" not in body, body
        assert body["questions"][0]["choices"][1] == {"value": "technical", "description": "Errors and outages"}
        assert body["questions"][1]["levels"][1] == {"label": "Degraded"}
        assert (
            body["questions"][2]["type"] == "predicate" and "Needs action now" in body["questions"][2]["instructions"]
        )
        assert len(rows) == 1 and abs(rows[0].pop("cost") - 0.00000845) < 1e-12, rows
        assert rows == [
            {
                "team": "technical",
                "p": 1,
                "medium": 0.55,
                "urgent": 0.8,
                "model": "gpt-6-luna",
                "provider": "openai",
                "error": None,
            }
        ], rows
        rows = query(
            f"""
            CREATE TEMP TABLE saved AS SELECT i, ai_decide(t, {questions}, provider := 'openai', return_result := true) r
            FROM (VALUES (1,'ok'),(2,'refusal'),(3,'partial'),(4,'duplicate'),(5,NULL)) x(i,t);
            SELECT r.value AS v, r.error AS e FROM saved ORDER BY i;
        """
        )
        assert rows[0] == {"v": expected, "e": None} and rows[4] == {"v": None, "e": None}, rows
        for row, message in zip(rows[1:4], ("declined", "number of answers", "duplicate answer")):
            assert row["v"] is None and message in row["e"], rows

        for model in ("clairic", "clairic-flash"):
            endpoint = base + "/ai/run/@cf/cloudflare/" + model
            body = json.dumps({"model": model, "state": "USD 45", "fields": {"amount": {"type": "number"}}})
            rows = query(
                f"""SELECT ai_provider_call('{body}', provider := 'cloudflare',
                api := 'decisions', base_url := '{endpoint}') AS r;"""
            )
            assert json.loads(rows[0]["r"])["answers"]["amount"]["value"] == 45, rows
            assert requests[-1][0] == "/ai/run/@cf/cloudflare/" + model

        # Session provider setting applies; chat model settings do not leak into decision requests.
        requests.clear()
        query(
            "SET duckdb_ai_provider = 'ollama'; SET duckdb_ai_model = 'qwen3.8:27b'; "
            f"SELECT ai_decide('x', {questions}).team AS team;"
        )
        assert requests[-1][0] == "/v1/systemone" and requests[-1][2]["model"] == "nimble", requests

        # A chat model stored in the provider's secret does not leak either; a TypeSafe secret model applies.
        requests.clear()
        query(
            "CREATE SECRET ollama_ai (TYPE duckdb_ai, AI_PROVIDER 'ollama', MODEL 'qwen3.8:27b'); "
            "CREATE SECRET jev_ai (TYPE duckdb_ai, AI_PROVIDER 'typesafe', MODEL 'jev-1.13.0'); "
            f"SELECT ai_decide('x', {questions}, provider := 'ollama').team AS a, "
            f"ai_decide('x', {questions}, secret := 'jev_ai').team AS b;"
        )
        assert sorted(r[2]["model"] for r in requests) == ["jev-1.13.0", "nimble"], requests

        # DUCKDB_AI_MODEL names a chat model, so TypeSafe keeps its own default.
        requests.clear()
        env["DUCKDB_AI_MODEL"] = "gpt-5.6-luna"
        try:
            query(f"SELECT ai_decide('x', {questions}, provider := 'typesafe').team AS team;")
        finally:
            del env["DUCKDB_AI_MODEL"]
        assert requests[-1][2]["model"] == "jev-latest", requests

        # Per-question instructions.
        requests.clear()
        rows = decide(
            "'Refund please'",
            ", provider := 'cloudflare'",
            "{refund: {instructions: 'Is the customer asking for money back?', "
            "criteria: MAP {'true': 'Asks for a refund', 'false': 'Does not'}}}",
        )
        assert rows == [{"refund": 0.8}], rows
        assert requests[0][2]["questions"]["q0"]["instructions"] == "Is the customer asking for money back?"

        # Response validation and error policy.
        rows = decide("'bad-label'", ", provider := 'perplexity', on_error := 'null'")
        assert rows == [dict.fromkeys(expected)], rows
        decide_error = "SELECT ai_decide('cf-failure', {u: MAP {'true': 'y', 'false': 'n'}}, provider := 'cloudflare');"
        query(decide_error, error="Upstream service unavailable")
        query(
            "SELECT ai_decide('missing-answer', {u: MAP {'true': 'y', 'false': 'n'}}, provider := 'ollama');",
            error="missing or mismatched answer",
        )

        # Usage events carry the function, provider, model and tokens.
        rows = query(
            "SELECT ai_decide('x', {u: MAP {'true': 'y', 'false': 'n'}}, provider := 'cloudflare').u AS u; "
            "SELECT function_name, provider, model, prompt_tokens FROM ai_usage();"
        )
        assert rows == [
            {"function_name": "ai_decide", "provider": "cloudflare", "model": "clef", "prompt_tokens": 40}
        ], rows

        # Bind and configuration errors happen before any request.
        requests.clear()
        query(
            "SELECT ai_decide('x', {u: ['a', 'b']}, provider := 'openai', model := 'other');",
            error="require model gpt-6-luna",
        )
        query(
            "SELECT ai_decide('x', {u:'Urgent?'}, provider := 'gemini', model := 'gemini-3.8-flash');",
            error="Gemini decisions require a decision model, such as gemini-decision-2",
        )
        query("SELECT ai_decide('x', {u: MAP {'one':'One'}}, provider := 'gemini');", error="at least two choices")
        query("SELECT ai_decide('x', {u:['one','']}, provider := 'gemini');", error="nonempty score levels")
        query("SELECT ai_decide('x', {u: ['a', 'b']}, provider := 'anthropic');", error="no supported decision")
        query("SELECT ai_decide('x', {u: ['a', 'b']}, provider := 'systemone');", error="requires a model")
        query("SELECT ai_decide('x', {u: {criteria: ['a', 'b'], hint: 'x'}});", error="accepts only instructions")
        query("SELECT ai_decide('x', {u: {instructions: 'Rate it'}});", error="requires criteria")
        query("SELECT ai_jev('x', {u: ['a', 'b']}, provider := 'ollama');", error="Unsupported ai_jev option")
        query("SELECT ai_complete('x', provider := 'systemone', model := 'm');", error="only supports ai_decide")
        assert requests == [], requests

        # Chat functions keep their existing endpoints for providers that also host decision models.
        assert query("SELECT ai_provider_protocol('gemini') AS p;") == [{"p": "openai_chat"}]
        assert query("SELECT ai_provider_protocol('cloudflare') AS p;") == [{"p": "openai_chat"}]
        assert query("SELECT ai_provider_protocol('systemone') AS p;") == [{"p": "systemone"}]
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    print("Decision provider smoke passed")


if __name__ == "__main__":
    run(Path(__file__).resolve().parents[2] / "build/release/duckdb")
