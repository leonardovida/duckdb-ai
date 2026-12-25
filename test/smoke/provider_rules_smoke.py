#!/usr/bin/env python3
"""Provider rules that a call must respect: unusable answers, schemas, embedding batch limits and transfer settings."""

import argparse
import gzip
import json
import os
import subprocess
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlsplit

ROOT = Path(__file__).resolve().parents[2]
LIMITS = {"dashscope": 10, "cohere": 96, "gemini": 100, "cloudflare": 100, "openai": 512}

# What the providers' documentation says about schemas. A request that breaks one of these rules gets HTTP 400.
NUMBERS = {"minimum", "maximum", "multipleOf"}
LENGTHS = {"minLength", "maxLength"}
ITEMS = {"minItems", "maxItems", "uniqueItems"}
COMBINED = {"oneOf", "allOf", "not", "patternProperties"}
UNSUPPORTED = {
    "openai": {"uniqueItems", *COMBINED},
    "groq": {"uniqueItems", *COMBINED},
    "azure": {"pattern", "format", *COMBINED, *ITEMS, *NUMBERS, *LENGTHS},
    "anthropic": {"oneOf", "maxItems", "uniqueItems", *NUMBERS},
    "bedrock": {"oneOf", "maxItems", "uniqueItems", *NUMBERS, *LENGTHS},
    "cerebras": {"pattern", "format", *COMBINED, *ITEMS, *LENGTHS},
    "volcengine": {"not", "patternProperties", "pattern", "format", *ITEMS, *NUMBERS, *LENGTHS},
    "dashscope": {"patternProperties", "multipleOf", "uniqueItems"},
    "cohere": {"oneOf", "allOf", *ITEMS, *NUMBERS, *LENGTHS},
}
CLOSED_OBJECTS = {"openai", "groq", "azure", "anthropic", "bedrock", "cerebras"}
ALL_REQUIRED = {"openai", "groq", "azure"}
NOTHING_OPEN = {"cerebras", *ALL_REQUIRED}
# These providers have no rules without "strict": true.
STRICT_ONLY = {"volcengine", *NOTHING_OPEN}
MODELS = {"groq": "openai/gpt-oss-20b"}
JSON_MODE_ONLY = ("deepseek", "mimo", "siliconflow", "zai")
# These take a schema, but {"type": "json_object"} is an error or has no effect.
NO_JSON_MODE = {
    "perplexity": "sonar",
    "anthropic": "claude-haiku-5-5",
    "snowflake": "claude-sonnet-4-5",
    "databricks": "databricks-claude-opus-5",
}


def subschemas(schema):
    yield schema
    children = [*schema.get("properties", {}).values(), *schema.get("$defs", {}).values()]
    children += [child for name in ("anyOf", "oneOf", "allOf") for child in schema.get(name, [])]
    for child in children + ([schema["items"]] if "items" in schema else []):
        yield from subschemas(child)


def broken_rule(provider, body):
    if provider == "anthropic":
        schema, strict = body["output_config"]["format"]["schema"], True
    elif provider == "cohere":
        schema, strict = body["response_format"]["schema"], True
    else:
        schema, strict = (
            body["response_format"]["json_schema"]["schema"],
            body["response_format"]["json_schema"]["strict"],
        )
    if provider in STRICT_ONLY and not strict:
        return None
    for part in subschemas(schema):
        if UNSUPPORTED[provider] & set(part):
            return f"{UNSUPPORTED[provider] & set(part)} is not permitted"
        if "properties" in part and provider in CLOSED_OBJECTS and part.get("additionalProperties") is not False:
            return "'additionalProperties' is required to be supplied and to be false"
        if provider in ALL_REQUIRED and set(part.get("required", [])) != set(part.get("properties", {})):
            return "'required' is required to be supplied and to be an array including every key in properties"
        if provider in NOTHING_OPEN and not {"type", "anyOf", "$ref"} & set(part):
            return "schema must have a 'type' key"
        if provider in NOTHING_OPEN and part.get("type") == "object" and part.get("additionalProperties") is not False:
            return "a free-form object is not permitted"
        if provider == "cerebras" and part.get("$ref") == "#":
            return "recursive schemas are not supported"
        if provider in ALL_REQUIRED and "$ref" in part and len(part) > 1:
            return f"$ref cannot have keywords {set(part) - {'$ref'}}"
        if provider in ALL_REQUIRED and part.get("format") == "uri":
            return "'uri' is not a valid format"
    return None


def json_mode_rule(body):
    if body.get("response_format") != {"type": "json_object"}:
        return None
    if body["model"] in NO_JSON_MODE.values():
        return "response_format.type must be 'json_schema'"
    if not any("json" in message["content"].lower() for message in body["messages"]):
        return "'messages' must contain the word 'json' in some form"
    return None


def check_json_mode(mock, ask, schema_call, schema):
    def system_text(body):
        messages = [message["content"] for message in body["messages"] if message["role"] == "system"]
        return messages[0] if messages else body.get("system", "")

    mock.rule = json_mode_rule
    option = "response_format := 'json_object'"
    other = (("openai", "m"), ("deepseek", "m"), ("openrouter", "claude-m"), ("dashscope", "qwen-plus"))
    for provider, model in (*NO_JSON_MODE.items(), *other):
        api_has_mode = provider not in NO_JSON_MODE
        for call, instructed in (
            (f"ai_complete('x', {option})", True),
            (f"ai_complete('x', {option}, system_prompt := 'Be brief.')", True),
            (f"ai_complete('x as JSON', {option})", not api_has_mode),
            ("ai_complete_json('x')", True),
        ):
            body = ask(provider, call, model=model)[1]
            assert ("response_format" in body) == api_has_mode, (provider, call, body)
            assert system_text(body).count("Return only valid JSON.") == instructed, (provider, call, body)
            assert ("Be brief." in system_text(body)) == ("brief" in call), (provider, call, body)
        assert "response_format" not in ask(provider, "ai_complete('x')", model=model)[1], provider
    # Databricks turns a schema into a forced tool call, which newer Claude models reject. Other models have JSON mode
    # only, or they ignore the schema.
    for provider, model, sent, instructed in (
        ("databricks", "databricks-claude-sonnet-4-5", "json_schema", False),
        ("databricks", "databricks-claude-opus-5", "json_schema", False),
        ("databricks", "databricks-claude-haiku-5-5", None, True),
        ("databricks", "system.ai.claude-fable-5-1", None, True),
        ("databricks", "databricks-gpt-oss-120b", "json_schema", False),
        ("snowflake", "claude-sonnet-4-5", "json_schema", False),
        ("snowflake", "openai-gpt-5.2", "json_schema", False),
        ("snowflake", "llama4-maverick", "json_schema", True),
        ("groq", "openai/gpt-oss-20b", "json_schema", False),
        ("groq", "llama-3.3-70b-versatile", "json_object", True),
        ("dashscope", "qwen-plus", "json_schema", True),
        ("qianfan", "ernie-5.1", "json_object", True),
        ("qianfan", "ernie-5.5-flash-preview", "json_schema", False),
        ("qianfan", "ernie-x1-turbo-32k", None, True),
        ("qianfan", "deepseek-v4-flash", "json_schema", False),
    ):
        body = ask(provider, schema_call, model=model)[1]
        assert body.get("response_format", {}).get("type") == sent, (provider, model, body)
        # ai_complete_json() puts the schema into its own system prompt.
        assert system_text(body).count(schema) == 1, (provider, model, body)
        body = ask(provider, "ai_score('x', 'is short')", model=model)[1]
        assert body.get("response_format", {}).get("type") == sent, (provider, model, body)
        assert ('"score":{"type":"number"' in system_text(body)) == instructed, (provider, model, body)
    # Groq has no schemas in a stream.
    stream = f"ai_chat_stream([{{role: 'user', content: 'x'}}], response_schema := '{schema}')"
    for provider, model, sent in (("groq", MODELS["groq"], "json_object"), ("cerebras", "m", "json_schema")):
        body = ask(provider, f"(SELECT string_agg(delta, '') FROM {stream})", model=model)[1]
        assert body["stream"] is True and body["response_format"]["type"] == sent, body
        assert system_text(body).count(schema) == (sent == "json_object"), body
    mock.rule = None


def check_schemas(mock, run):
    record = {
        "type": "object",
        "properties": {
            "name": {"type": "string", "minLength": 1, "description": "Full name"},
            "day": {"type": "string", "format": "date"},
            "tags": {"type": "array", "items": {"$ref": "#/$defs/tag"}, "minItems": 1, "maxItems": 3},
            "main": {"$ref": "#/$defs/tag", "description": "Main tag"},
            "last": {"allOf": [{"$ref": "#/$defs/tag"}], "description": "Last tag"},
            "size": {"oneOf": [{"type": "integer", "multipleOf": 5}, {"type": "null"}]},
            "links": {"type": "array", "items": {"type": "string", "format": "uri"}, "uniqueItems": True},
        },
        "required": ["name", "day", "tags", "main", "last", "size", "links"],
        "$defs": {"tag": {"type": "object", "properties": {"id": {"type": "integer"}}, "required": ["id"]}},
    }
    text = {"type": "string"}
    schemas = {
        "record": record,
        "optional": {**record, "required": ["name"]},
        "combined": {"type": "object", "properties": {"a": {"enum": ["x"]}}, "allOf": [{"properties": {"b": {}}}]},
        # Closing this object would only allow an empty one.
        "free": {"type": "object", "properties": {"any": {"type": "object"}}, "required": ["any"]},
        "recursive": {
            "type": "object",
            "properties": {"next": {"anyOf": [{"$ref": "#"}, {"type": "null"}]}},
            "required": ["next"],
        },
        "negated": {"type": "object", "properties": {"a": {**text, "not": {"const": "y"}}}, "required": ["a"]},
        "patterns": {"type": "object", "properties": {"a": text}, "patternProperties": {"^x": text}},
    }
    # With "strict", a provider guarantees the format of a reply. It is an error with the other schemas.
    guaranteed = {
        **dict.fromkeys(ALL_REQUIRED, ("record", "recursive")),
        "cerebras": ("record", "optional"),
        "volcengine": ("record", "optional", "combined", "free", "recursive"),
    }
    kinds = {**dict.fromkeys(guaranteed, tuple(schemas)), "dashscope": ("record", "optional", "patterns")}
    optional = schemas["optional"]
    value = {"name": "Ada", "day": "2026-01-02", "tags": [{"id": 7}], "size": 10, "links": ["https://example.com"]}
    value.update(main={"id": 7}, last={"id": 7}, score=0.25, a="x", any={"b": 1}, next=None)

    def ask(provider, call, reply=value, model=None):
        model = model or MODELS.get(provider, "m")
        text = json.dumps(reply)
        mock.reply = {
            "choices": [{"message": {"content": text}, "finish_reason": "stop"}],
            "content": [{"type": "text", "text": text}],
            "stop_reason": "end_turn",
        }
        rows = run(f"SET duckdb_ai_model = '{model}'; CREATE TABLE t AS SELECT {call} AS r; FROM t;", provider)
        return rows[0]["r"], mock.requests[-1][0]

    def json_call(schema, options=""):
        return f"ai_complete_json('x', response_schema := '{json.dumps(schema)}'{options})"

    for provider in UNSUPPORTED:
        mock.rule = lambda body, provider=provider: broken_rule(provider, body)
        assert ask(provider, "ai_score('x', 'is short')")[0] == 0.25
        for name in kinds.get(provider, ("record", "optional")):
            answer, body = ask(provider, json_call(schemas[name]))
            assert json.loads(answer) == value, (provider, name, answer)
            if provider in guaranteed:
                strict = body["response_format"]["json_schema"]["strict"]
                assert strict is (name in guaranteed[provider]), (provider, name, body)
        answer, body = ask(provider, f"ai_extract_record('x', '{json.dumps(record)}')")
        assert answer["tags"] == [{"id": 7}], (provider, answer)
    mock.rule = None
    # Groq's safety model has no guarantee for any schema.
    body = ask("groq", json_call(record), model="openai/gpt-oss-safeguard-20b")[1]
    assert body["response_format"]["json_schema"]["strict"] is False, body
    # The model still reads a limit that is an error in the schema, and the reply is checked against the original.
    body = ask("anthropic", json_call(record))[1]["output_config"]["format"]["schema"]
    assert body["properties"]["name"] == record["properties"]["name"], body
    assert body["properties"]["tags"]["description"] == "maxItems: 3", body
    assert body["properties"]["size"]["anyOf"][0] == {"type": "integer", "description": "multipleOf: 5"}, body
    assert body["properties"]["main"] == {"description": "Main tag", "anyOf": [{"$ref": "#/$defs/tag"}]}, body
    call = json_call(record, ", return_result := true").replace("ai_complete_json(", "(ai_complete_json(") + ").error"
    for wrong, problem in (({"size": 11}, "$.size matched 0 schemas in oneOf"), ({"tags": [{"id": 1}] * 4}, "$.tags")):
        error = ask("anthropic", call, {**value, **wrong})[0]
        assert problem in error, (wrong, error)
    # A gateway passes the schema on to Claude.
    body = ask("openrouter", json_call(record), model="anthropic/claude-sonnet-5-6")[1]
    assert "maxItems" not in json.dumps(body["response_format"]).replace("maxItems: 3", ""), body
    # Bedrock serves GPT-5 and later with OpenAI's rules.
    for schema, strict in ((record, True), (optional, False)):
        mock.rule = lambda body: broken_rule("openai", body)
        body = ask("bedrock", json_call(schema), model="openai.gpt-5.6-luna")[1]
        assert body["response_format"]["json_schema"]["strict"] is strict, body
    mock.rule = None
    # An object that a reference combines with other schemas has to allow their properties.
    base = {"type": "object", "properties": {"a": {"const": "x"}}, "required": ["a"]}
    named = {"properties": {"name": {"type": "string"}}, "required": ["name"]}
    definitions = {"base": base, "link": {"$ref": "#/$defs/base"}, "alone": base}
    for combine in ({"allOf": [{"$ref": "#/$defs/link"}, named]}, {"$ref": "#/$defs/link", **named}):
        extended = {
            "type": "object",
            "properties": {"b": combine, "c": {"$ref": "#/$defs/alone"}},
            "$defs": definitions,
        }
        body = ask("openai", json_call(extended), {"b": {"a": "x", "name": "Ada"}})[1]["response_format"]["json_schema"]
        assert body["schema"]["$defs"] == {**definitions, "alone": {**base, "additionalProperties": False}}, body
        assert body["strict"] is False, body
    # A reference into "oneOf" still finds its target.
    options = {"oneOf": [{"type": "integer"}, {"type": "string"}]}
    inner = {"type": "object", "properties": {"n": {"$ref": "#/$defs/id/oneOf/0"}}, "$defs": {"id": options}}
    body = ask("openai", json_call(inner), {"n": 1})[1]["response_format"]["json_schema"]
    assert body["schema"]["$defs"]["id"] == options and body["strict"] is False, body
    body = ask("openai", json_call(schemas["free"]))[1]["response_format"]["json_schema"]
    assert body["schema"]["properties"]["any"] == {"type": "object"}, body

    for provider in JSON_MODE_ONLY:
        for call in (json_call(record), "ai_score('x', 'is short')", json_call(record).replace("_json(", "(")):
            answer, body = ask(provider, call)
            assert body["response_format"] == {"type": "json_object"}, (provider, body)
            schema = '"properties": {"name"' if "score" not in call else '"score":{"type":"number"'
            assert body["messages"][0]["role"] == "system", (provider, body)
            assert body["messages"][0]["content"].count(schema) == 1, (provider, call, body)
    check_json_mode(mock, ask, json_call(record), json.dumps(record))
    # llama-server ignored a schema outside "json_schema" for years.
    body = ask("llamacpp", json_call(record))[1]
    assert body["response_format"]["json_schema"]["schema"] == record, body


class Mock:
    def __init__(self):
        self.reply = None
        self.batch_limit = None
        self.rule = None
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
                problem = owner.rule and owner.rule(body)
                if problem:
                    status, payload = 400, {"error": {"message": problem}}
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

    def run(sql, provider, base_url=mock.url, **variables):
        mock.requests.clear()
        mock.paths.clear()
        env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", provider.upper()))}
        env.update(DUCKDB_AGENT_MODE="0")
        env.update({f"{provider.upper()}_API_KEY": "mock-key-1234", f"{provider.upper()}_BASE_URL": base_url})
        env.update(variables)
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
        elif provider == "ollama":
            counts = {"prompt_eval_count": 7, "eval_count": 3}
            mock.reply = {"message": {"content": text or "", **extra}, "done": True, "done_reason": reason, **counts}
        else:
            usage = {"prompt_tokens": 7, "completion_tokens": 3, "total_tokens": 10}
            # Gemini leaves out empty fields.
            message = {} if text is None and provider == "gemini" else {"content": text}
            choice = {"messages": extra["messages"]} if "messages" in extra else {"message": {**message, **extra}}
            mock.reply = {"choices": [{**choice, "finish_reason": reason}], "usage": usage}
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
        ("openai", "abort", "stopped before the answer was complete (abort)"),
        ("openai", "server_interrupted", "stopped before the answer was complete (server_interrupted)"),
        ("openai", "repetition", "stopped before the answer was complete (repetition)"),
        ("openai", "network_error", "stopped before the answer was complete"),
        ("gemini", "function_call_filter: MALFORMED_FUNCTION_CALL", "complete (function_call_filter: MALFORMED_FUNC"),
        ("gemini", "unexpected_tool_call", "stopped before the answer was complete (unexpected_tool_call)"),
        ("openai", "length", "max_tokens was reached"),
    ]:
        for text in ("The first half", "", None):
            row = answer(provider, text, reason)
            assert row["value"] is None and message in row["error"], (reason, text, row)
            # The provider charged for it.
            assert row["total_tokens"] == 10, (reason, text, row)
    for provider, reason in (
        ("anthropic", "end_turn"),
        ("anthropic", "stop_sequence"),
        ("openai", "stop"),
        ("gemini", "stop"),
        ("together", "eos"),
    ):
        assert answer(provider, "Done", reason)["value"] == "Done", reason
        # A complete answer without text: null content, no content, or no content blocks.
        row = answer(provider, None, reason)
        assert row == {"value": "", "error": None, "total_tokens": 10}, (reason, row)
    thinking = [{"type": "thinking", "thinking": "Nothing to say.", "signature": "s"}]
    assert answer("anthropic", None, "end_turn", content=thinking)["value"] == ""
    search = [{"type": "server_tool_use", "name": "web_search"}, {"type": "web_search_tool_result", "content": []}]
    assert answer("anthropic", None, "end_turn", content=search)["value"] == ""
    # A reason that is not known here is a failure when there is no text.
    assert "stopped before the answer was complete (new)" in answer("openai", "", "new")["error"]
    assert answer("openai", "Done", "new")["value"] == "Done"
    # OpenAI reports "stop" for a tool that the request forces, and Ollama for every tool.
    call = {"function": {"name": "search", "arguments": "{}"}}
    for provider, extra in (
        ("openai", {"tool_calls": [call]}),
        ("openai", {"function_call": call["function"]}),
        ("ollama", {"tool_calls": [call]}),
    ):
        row = answer(provider, None, "stop", **extra)
        assert row["value"] is None and "stopped for a tool (tool_calls)" in row["error"], (provider, row)
        assert row["total_tokens"] == 10, (provider, row)
        assert answer(provider, "Done", "stop", **extra)["value"] == "Done", (provider, extra)
    # Mistral runs connectors itself and sends the call, the result of the tool and the answer as a list.
    for content in ("", None):
        messages = [
            {"role": "assistant", "content": content, "tool_calls": [call]},
            {"role": "tool", "tool_call_id": "a", "content": '{"hits": 3}'},
            {"role": "assistant", "content": [{"type": "text", "text": "3 "}, {"type": "text", "text": "hits"}]},
        ]
        assert answer("mistral", None, "stop", messages=messages)["value"] == "3 hits", messages
    # OpenAI's models decline in their own words. Some gateways send empty content next to them.
    for text in (None, ""):
        row = answer("openai", text, "stop", refusal="I cannot assist with that.")
        assert row["value"] is None and "declined to answer (refusal: I cannot assist with that.)" in row["error"], row
        assert row["total_tokens"] == 10, row
    assert answer("openai", "Done", "stop", refusal=None)["value"] == "Done"
    # vLLM reports a model that never ended its reasoning like this.
    for fields in ({"reasoning": "hmm"}, {"reasoning_content": "hmm"}, {"reasoning": "hmm", "reasoning_content": ""}):
        row = answer("openai", None, "stop", **fields)
        assert row["value"] is None and "contained only reasoning" in row["error"], (fields, row)

    check_schemas(mock, run)

    # A value from a file or a Kubernetes secret often ends with a line break.
    variables = {"OPENAI_API_KEY": "mock-key-1234\n", "OPENAI_BASE_URL": f" {mock.url}\r\n", "OPENAI_MODEL": "m\n"}
    secret = f"""CREATE SECRET s (TYPE duckdb_ai, AI_PROVIDER 'openai', API_KEY E'other-key\n', MODEL 'n ',
        BASE_URL E'{mock.url}\n');"""
    mock.reply = {"choices": [{"message": {"content": "ok"}, "finish_reason": "stop"}]}
    for sql, env, key, model in (
        ("SELECT ai_complete('hi');", variables, "mock-key-1234", "m"),
        (secret + "SELECT ai_complete('hi', secret := 's');", {}, "other-key", "n"),
    ):
        run(sql, "openai", **env)
        body, headers = mock.requests[-1]
        assert headers["Authorization"] == f"Bearer {key}" and body["model"] == model, (body, headers)

    # A port in an allowlist entry counts.
    port = urlsplit(mock.url).port
    allowed = ["127.0.0.1", "http://127.0.0.1", mock.url, f"example.com, 127.0.0.1:{port}/v1", "127.0.0.1:*"]
    allowed += [f"*.0.0.1:{port}", f"*:{port}"]
    blocked = ["127.0.0.1:1", "http://127.0.0.1:1/v1", "*.0.0.1:1", "*:1", "[::1]", f":{port}"]
    mock.reply = {"choices": [{"message": {"content": "ok"}, "finish_reason": "stop"}]}
    query = "SELECT ai_try_complete('hi', allowed_hosts := '{}').error AS error;"
    errors = [row["error"] for row in run("".join(map(query.format, allowed + blocked)), "openai")]
    message = f'AI provider host "127.0.0.1:{port}" is not allowed by duckdb_ai_allowed_hosts'
    assert errors == [None] * len(allowed) + [message] * len(blocked), errors
    assert len(mock.requests) == len(allowed), mock.requests
    for entry, sent in ((f"127.0.0.1:{port}", 1), ("127.0.0.1:1", 0)):
        run("SELECT ai_try_complete('hi');", "openai", DUCKDB_AI_ALLOWED_HOSTS=entry)
        assert len(mock.requests) == sent, entry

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

    # Gemini and Grok count thinking only in total_tokens, but charge for it as output.
    count = "SELECT completion_tokens AS output, total_tokens AS total, round(estimated_cost_usd, 6) AS cost FROM ai_usage();"
    thinking = {"completion_tokens_details": {"reasoning_tokens": 400000}}
    for provider, model, usage, output, cost in (
        (
            "gemini",
            "gemini-4-carbon",
            {"prompt_tokens": 1000, "completion_tokens": 0, "total_tokens": 101000},
            100000,
            2.004,
        ),
        (
            "xai",
            "grok-4.7",
            {"prompt_tokens": 0, "completion_tokens": 100000, "total_tokens": 500000, **thinking},
            500000,
            3,
        ),
        # Other providers include it, and a total can count something else.
        (
            "openai",
            "gpt-5.4",
            {"prompt_tokens": 0, "completion_tokens": 500000, "total_tokens": 500000, **thinking},
            500000,
            7.5,
        ),
        ("openai", "gpt-5.4", {"prompt_tokens": 0, "completion_tokens": 100000, "total_tokens": 500000}, 100000, 1.5),
        # Gemini leaves out a count of 0.
        ("gemini", "gemini-4-carbon", {"prompt_tokens": 1000, "total_tokens": 101000}, 100000, 2.004),
    ):
        mock.reply = {"choices": [{"message": {"content": "ok"}, "finish_reason": "stop"}], "usage": usage}
        row = run(f"CREATE TABLE t AS SELECT ai_complete('hi', model := '{model}');" + count, provider)[0]
        assert row == {"output": output, "total": usage["total_tokens"], "cost": cost}, (provider, model, row)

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
    location = "/v1/projects/p/locations/l/endpoints"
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
        (
            "bedrock",
            "/bedrock-runtime.r.amazonaws.com",
            "/bedrock-runtime.r.amazonaws.com/openai/v1/chat/completions",
            None,
        ),
        ("bedrock", "/bedrock-mantle.r.api.aws", "/bedrock-mantle.r.api.aws/v1/chat/completions", None),
        ("vertex", "/v1/projects/p/locations/l", f"{location}/openapi/chat/completions", None),
        ("vertex", f"{location}/123", f"{location}/123/chat/completions", None),
    ]:
        for query, path in (("ai_complete('hi')", chat_path), ("ai_embed('2')[1]::VARCHAR", embedding_path)):
            if path:
                rows = run(f"SELECT {query} AS r;", provider, root + base_url)
                assert rows[0]["r"] in ("ok", "2.0") and mock.paths == [path], (provider, base_url, rows, mock.paths)
    # ai_decide() accepts the same base URLs, and the full endpoint of a decision model.
    account = "/client/v4/accounts/acct/ai"
    for provider, base_url, path in [
        ("openai", "/v1/chat/completions?key=a", "/v1/decisions?key=a"),
        ("openai", "/v1/embeddings", "/v1/decisions"),
        ("openai", "/v1/decisions", "/v1/decisions"),
        ("perplexity", "/chat/completions", "/v1/decisions"),
        ("gemini", "/v1beta/openai/chat/completions", "/v1beta/decisions"),
        ("cloudflare", f"{account}/v1/chat/completions", f"{account}/run/@cf/cloudflare/clef"),
        ("cloudflare", account, f"{account}/run/@cf/cloudflare/clef"),
        ("cloudflare", f"{account}/run", f"{account}/run/@cf/cloudflare/clef"),
        ("cloudflare", f"{account}/run/@cf/cloudflare/clef-2?a=b", f"{account}/run/@cf/cloudflare/clef-2?a=b"),
        ("cloudflare", "/v1/a/g/workers-ai/v1/embeddings", "/v1/a/g/workers-ai/@cf/cloudflare/clef"),
        ("cloudflare", "/v1/a/g/workers-ai/@cf/cloudflare/clef-2", "/v1/a/g/workers-ai/@cf/cloudflare/clef-2"),
    ]:
        query = "CREATE TABLE t AS SELECT ai_decide('x', {a: 'Is it?'}, on_error := 'null') AS r;"
        row = run(query + "SELECT model FROM ai_usage();", provider, root + base_url)[0]
        assert mock.paths == [path], (provider, base_url, mock.paths)
        assert provider != "cloudflare" or path.split("?")[0].endswith("/" + row["model"]), (base_url, row)
    run(
        "SELECT ai_decide('x', {a: 'Is it?'}, model := 'clef-flash', on_error := 'null') AS r;",
        "cloudflare",
        f"{root}{account}/run/@cf/cloudflare/clef-2",
    )
    assert mock.paths == [f"{account}/run/@cf/cloudflare/clef-flash"], mock.paths
    run("SELECT ai_complete('hi') AS r;", "cloudflare", f"{root}{account}/run")
    assert mock.paths == [f"{account}/v1/chat/completions"], mock.paths
    # AWS answers a model on the wrong path with "isn't supported on this route".
    for model, path in (
        ("openai.gpt-5.6-luna", "/openai/v1"),
        ("openai.gpt-6-astra", "/openai/v1"),
        ("xai.grok-4.6", "/openai/v1"),
        ("google.gemma-4-31b", "/openai/v1"),
        ("google.gemma-3-12b-it", "/v1"),
        ("openai.gpt-oss-120b", "/v1"),
        ("openai.gpt-oss-safeguard-20b", "/v1"),
        ("zai.glm-5", "/v1"),
    ):
        for host, base_url, expected in (
            ("bedrock-mantle.r.api.aws", "", path),
            ("bedrock-mantle.r.api.aws", "/openai/v1", "/openai/v1"),
            ("bedrock-runtime.r.amazonaws.com", "", "/openai/v1"),
            ("gateway", "/v1", "/v1"),
        ):
            run(f"SELECT ai_complete('hi', model := '{model}') AS r;", "bedrock", f"{root}/{host}{base_url}")
            assert mock.paths == [f"/{host}{expected}/chat/completions"], (model, base_url, mock.paths)
    for provider, base_url, expected in [
        ("groq", "https://api.groq.com", "https://api.groq.com/openai/v1"),
        ("bedrock", "us-east-1", "https://bedrock-mantle.us-east-1.api.aws/v1"),
        ("bedrock", "https://bedrock-runtime.r.amazonaws.com/v1", "https://bedrock-runtime.r.amazonaws.com/openai/v1"),
        ("cerebras", "https://api.cerebras.ai/", "https://api.cerebras.ai/v1"),
        ("gemini", "https://generativelanguage.googleapis.com/v1beta", None),
        ("openai", "https://gateway.example.com", "https://gateway.example.com"),
        ("azure", "name.openai.azure.com", "https://name.openai.azure.com/openai/v1"),
        ("ollama", "192.168.1.5", "http://192.168.1.5:11434"),
        ("ollama", ":8000", "http://127.0.0.1:8000"),
        ("ollama", "0.0.0.0", "http://127.0.0.1:11434"),
        ("ollama", "::1", "http://[::1]:11434"),
        ("ollama", "[::]:8000", "http://[::1]:8000"),
        ("ollama", "http://0.0.0.0:8000", "http://127.0.0.1:8000"),
        ("ollama", "http://[::]:8000/v1", "http://[::1]:8000"),
        ("ollama", "http://0.0.0.0.example.com", "http://0.0.0.0.example.com"),
        ("ollama", "ollama.com", "https://ollama.com"),
        ("ollama", "https://ollama.com/api", "https://ollama.com"),
    ]:
        row = run(f"SELECT ai_provider_base_url('{provider}') AS r;", provider, base_url)[0]
        assert row["r"] == (expected or base_url + "/openai"), (provider, base_url, row)
    # On Vertex AI, only the global location has the plain host.
    for location, host in (
        ("", "aiplatform.googleapis.com"),
        ("global", "aiplatform.googleapis.com"),
        ("europe-west4", "europe-west4-aiplatform.googleapis.com"),
        ("us", "aiplatform.us.rep.googleapis.com"),
        ("eu", "aiplatform.eu.rep.googleapis.com"),
    ):
        project = {"GOOGLE_CLOUD_PROJECT": "p", "GOOGLE_CLOUD_LOCATION": location}
        row = run("SELECT ai_provider_base_url('vertex') AS r;", "vertex", "", **project)[0]
        expected = f"https://{host}/v1/projects/p/locations/{location or 'global'}/endpoints/openapi"
        assert row["r"] == expected, (location, row)
    # The URL of a workspace, copied from the browser.
    rows = run("SELECT ai_complete('hi') AS r;", "databricks", "", DATABRICKS_HOST=f"{root}/?o=123")
    assert rows == [{"r": "ok"}] and mock.paths == ["/serving-endpoints/chat/completions?o=123"], (rows, mock.paths)

    # A large body is sent at once, instead of after a second of waiting for permission.
    mock.reply = {"choices": [{"message": {"content": "ok"}, "finish_reason": "stop"}]}
    assert run("SELECT ai_complete(repeat('a', 1500000)) AS r;", "openai") == [{"r": "ok"}]
    assert "Expect" not in mock.requests[0][1], mock.requests[0][1]
    print("Provider rules smoke passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    main(parser.parse_args().duckdb)
