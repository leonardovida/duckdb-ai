#!/usr/bin/env python3
"""Pin how model replies become output columns: lenient label, boolean and score parsing, JSON extraction,
schema-to-type mapping, decision answers, SQL extraction and usage rows. No network calls leave localhost."""
import json
import os
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

# Keep the DuckDB CLI on its default box output when a coding agent runs these tests.
os.environ["DUCKDB_AGENT_MODE"] = "0"

ROOT = Path(__file__).resolve().parents[2]


def find_marker(value):
    if isinstance(value, str):
        start = value.find("<<<")
        end = value.find(">>>", start + 3) if start >= 0 else -1
        # "~/" keeps a closing tag out of the prompt, where it would mean that the answer may repeat it.
        return value[start + 3 : end].replace("~NL~", "\n").replace("~/", "/") if end >= 0 else None
    items = value.values() if isinstance(value, dict) else value if isinstance(value, list) else []
    for item in items:
        found = find_marker(item)
        if found is not None:
            return found
    return None


def run(duckdb_path):
    class Handler(BaseHTTPRequestHandler):
        requests = []

        def log_message(self, *_):
            pass

        def reply(self, payload):
            data = payload.encode() if isinstance(payload, str) else json.dumps(payload).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            self.requests.append(body)
            marker = find_marker(body)
            if marker and marker.startswith("RAW:"):
                self.reply(marker[4:])
                return
            if self.path == "/api/chat":
                self.reply(
                    {
                        "message": {"role": "assistant", "content": marker or "ok"},
                        "done": True,
                        "done_reason": "stop",
                        "prompt_eval_count": 53,
                        "prompt_eval_cached_count": 52,
                        "eval_count": 2,
                    }
                )
                return
            content, finish = marker or "ok", "stop"
            if content.startswith("LENGTH:"):
                content, finish = content[7:], "length"
            elif content.startswith("DEEP:"):
                depth = int(content[5:])
                content = '{"a":' + "[" * depth + "]" * depth + "}"
            elif content.startswith("REPEAT:"):
                content = "billing: " + content[7:] * 200000
            self.reply(
                {
                    "choices": [{"message": {"role": "assistant", "content": content}, "finish_reason": finish}],
                    "usage": {"prompt_tokens": 10, "completion_tokens": 5, "total_tokens": 15},
                }
            )

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    base = f"http://127.0.0.1:{server.server_port}"
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_", "OLLAMA_"))}
    env.update(DUCKDB_AI_PROVIDER="openai", OPENAI_API_KEY="output-mock-key", OPENAI_BASE_URL=base + "/v1")
    env.update(OLLAMA_BASE_URL=base)

    def query(sql, error=None):
        process = subprocess.run(
            [str(duckdb_path), "-unsigned", "-batch", "-bail", "-json"],
            input="LOAD ai; SET duckdb_ai_cache = false; " + sql,
            text=True,
            capture_output=True,
            env=env,
            timeout=60,
        )
        if error:
            assert process.returncode != 0 and error in process.stderr, (sql, process.stderr)
            return None
        assert process.returncode == 0, (sql, process.stderr)
        output = process.stdout.strip()
        rows = []
        while output:
            rows, end = json.JSONDecoder().raw_decode(output)
            output = output[end:].lstrip()
        return rows

    def value(expression):
        return query(f"SELECT {expression} AS v;")[0]["v"]

    def record(expression):
        # The CLI prints STRUCT values in DuckDB syntax, so expand their fields instead.
        return query(f"SELECT r.* FROM (SELECT {expression} AS r);")[0]

    def reply(text):
        return "'<<<" + text.replace("'", "''") + ">>>'"

    labels = "['billing', 'technical']"
    try:
        # Single labels: markdown, quotes, a "Label:" prefix, punctuation and a trailing explanation.
        for text, expected in [
            ("**Billing**", "billing"),
            ('Label: "technical"', "technical"),
            ("The category: `billing`.", "billing"),
            ("technical~NL~The user reports a crash.", "technical"),
            ("billing - the invoice is wrong", "billing"),
            ('{"label": "billing", "confidence": 0.9}', "billing"),
            ('```json~NL~["technical"]~NL~```', "technical"),
            ("Here is the classification:~NL~~NL~**Billing**", "billing"),
            ("“Technical”", "technical"),
        ]:
            assert value(f"ai_classify({reply(text)}, {labels})") == expected, text
        for text in (
            '["billing", "technical"]',
            '{"label": "other", "alternative": "billing"}',
            "Here is my answer:~NL~Billing is not involved.",
            "Not billing: technical",
        ):
            query(f"SELECT ai_classify({reply(text)}, {labels});", error="outside the allowed label set")
        assert value(f"ai_classify({reply('bug report: crash')}, ['bug', 'bug report'])") == "bug report"
        assert value(f"ai_classify({reply('P1: urgent')}, ['P1: urgent', 'P2'])") == "P1: urgent"
        query(f"SELECT ai_classify({reply('not sure')}, {labels});", error="outside the allowed label set")
        # Reading a long reply takes less than a second. The time once grew with the square of the length.
        start = time.monotonic()
        for text in ("**", "a: ", "a; ", "1. "):
            assert value(f"ai_classify({reply('REPEAT:' + text)}, {labels})") == "billing", text
            named = value(f"ai_classify_labels({reply('REPEAT:' + text)}, {labels})::VARCHAR")
            assert named == "[billing]", (text, named)
        assert time.monotonic() - start < 30, time.monotonic() - start
        # A label that is only the start of another word does not match.
        for text, choices in [("C++", "['C', 'Rust']"), ("café", "['caf', 'bar']"), ("技术支持", "['技术', '账单']")]:
            query(f"SELECT ai_classify({reply(text)}, {choices});", error="outside the allowed label set")
        for text in ("技术：应用崩溃", "技术。", "技术—crash"):
            assert value(f"ai_classify({reply(text)}, ['技术', '账单'])") == "技术", text
        wide_labels = "['技术', '账单', '其他']"
        for text, expected in [
            ("技术：应用崩溃~NL~账单：发票错误", "[技术, 账单]"),
            ("技术（应用崩溃）~NL~账单—发票错误", "[技术, 账单]"),
            ("技术、账单", "[技术, 账单]"),
            ("技术，账单", "[技术, 账单]"),
            ("技术：应用崩溃，无法启动", "[技术]"),
        ]:
            assert value(f"ai_classify_labels({reply(text)}, {wide_labels})::VARCHAR") == expected, text
        assert value(f"ai_classify_labels({reply('甲、乙')}, ['甲、乙', '甲'])::VARCHAR") == "[甲、乙]"
        for text, label in [("إيجابي، النص جيد", "إيجابي"), ("技術｡", "技術")]:
            assert value(f"ai_classify({reply(text)}, ['{label}', 'x'])") == label, text
        query(f"SELECT ai_classify({reply(' ')}, {labels});", error="empty reply instead of a label")

        # Sentiment returns one of its three labels.
        assert [value(f"ai_sentiment({reply(t)})") for t in ("NEGATIVE", "**Positive.**", "Sentiment: neutral")] == [
            "negative",
            "positive",
            "neutral",
        ]
        query(f"SELECT ai_sentiment({reply('mixed feelings')});", error="ai_sentiment model returned a label")

        # Multi-label replies: unquoted arrays, bare labels, bullet lists and duplicates.
        for text, expected in [
            ("[billing, technical, billing]", "[billing, technical]"),
            ("technical", "[technical]"),
            ("- billing~NL~- technical", "[billing, technical]"),
            ("billing, technical", "[billing, technical]"),
            ("billing~NL~technical", "[billing, technical]"),
            ("Labels: billing, technical.", "[billing, technical]"),
            ("1. billing~NL~2. technical", "[billing, technical]"),
            ("* billing~NL~* technical", "[billing, technical]"),
            ("technical~NL~The user reports a crash, twice.", "[technical]"),
            ("technical~NL~Billing is not involved.", "[technical]"),
            ("technical~NL~technical issue caused a crash, twice.", "[technical]"),
            ("- billing: wrong invoice~NL~- technical (a crash)", "[billing, technical]"),
            ("Billing: wrong invoice~NL~Technical – a crash", "[billing, technical]"),
            ('["Billing", "billing"]', "[billing]"),
            ("```json~NL~[]~NL~```", "[]"),
            # Other separators, an introduction, and an explanation below the labels.
            ("billing; technical", "[billing, technical]"),
            ("Billing and technical.", "[billing, technical]"),
            ("billing and technical and billing", "[billing, technical]"),
            ("billing | technical", "[billing, technical]"),
            ("1. Billing 2. Technical", "[billing, technical]"),
            ("Labels: billing & technical", "[billing, technical]"),
            ("Here are the labels:~NL~~NL~* billing~NL~* technical (a crash)", "[billing, technical]"),
            ("billing, technical~NL~~NL~Both apply, as the text mentions them.", "[billing, technical]"),
            # JSON next to other text, or inside an object.
            ('["billing", "technical"]~NL~~NL~Both apply.', "[billing, technical]"),
            ('{"labels": ["billing", "technical"], "reason": "both"}', "[billing, technical]"),
            ('["billing, technical"]', "[billing, technical]"),
            # An answer for every label, and an answer without one.
            ("billing: no~NL~technical: yes", "[technical]"),
            ("Billing (no - it is paid); Technical (yes)", "[technical]"),
            ("billing: no~NL~technical: no", "[]"),
            ("billing: [ ]~NL~technical: [x]", "[technical]"),
            ("billing: []~NL~technical: [x]", "[technical]"),
            ("No label applies.~NL~[]", "[]"),
            ("None.", "[]"),
            ("None~NL~~NL~The text is about something else.", "[]"),
            ('["none"]', "[]"),
        ]:
            assert value(f"ai_classify_labels({reply(text)}, {labels})::VARCHAR") == expected, text
        assert (
            value(
                f"ai_classify_labels({reply('C++; terms and conditions')}, ['C', 'C++', 'terms', 'terms and conditions'])::VARCHAR"
            )
            == "[C++, terms and conditions]"
        )
        assert value(f"ai_classify_labels({reply('“技术”和“账单”')}, ['技术', '账单'])::VARCHAR") == "[技术, 账单]"
        assert value(f"ai_classify_labels({reply('None')}, ['none', 'other'])::VARCHAR") == "[none]"
        assert value(f"ai_classify_labels({reply('None.')}, ['None.', 'other'])::VARCHAR") == "[None.]"
        for text in (
            "billing: overdue, technical",
            "* billing: overdue~NL~* technical",
            "Labels: billing: overdue (30 days), technical",
            "billing: overdue: yes~NL~technical: yes~NL~sales: no",
        ):
            assert (
                value(f"ai_classify_labels({reply(text)}, ['billing: overdue', 'technical', 'sales'])::VARCHAR")
                == "['billing: overdue', technical]"
            ), text
        for text in ("1. Low, 2. High", "1. Low | 2. High", "1. 1. Low~NL~2. 2. High"):
            assert (
                value(f"ai_classify_labels({reply(text)}, ['1. Low', '2. High'])::VARCHAR") == "[1. Low, 2. High]"
            ), text
        # A semicolon can also be part of the remark on a label.
        for text, expected in (
            ("billing: invoice; unpaid~NL~technical: crash", "[billing, technical]"),
            ("billing (invoice; unpaid); technical", "[billing, technical]"),
            ("billing: no; not mentioned~NL~technical: yes; it crashed", "[technical]"),
        ):
            assert value(f"ai_classify_labels({reply(text)}, ['billing', 'technical'])::VARCHAR") == expected, text
        four_labels = "['billing', 'technical', 'yes', 'no']"
        for text, expected in (
            ("billing: no~NL~technical: yes", "[technical]"),
            ("- billing - no~NL~- technical - yes", "[technical]"),
            ("- yes~NL~- no", "[yes, no]"),
        ):
            assert value(f"ai_classify_labels({reply(text)}, {four_labels})::VARCHAR") == expected, text
        text = "yes: no~NL~no: no~NL~maybe: yes"
        assert value(f"ai_classify_labels({reply(text)}, ['yes', 'no', 'maybe'])::VARCHAR") == "[maybe]"
        text = "billing: overdue (30 days), technical"
        assert (
            value(f"ai_classify_labels({reply(text)}, ['billing', 'billing: overdue', 'technical'])::VARCHAR")
            == "['billing: overdue', technical]"
        )
        comma_labels = "['billing, overdue', 'performance']"
        for text in ("billing, overdue, performance", "[billing, overdue, performance]"):
            assert value(f"len(ai_classify_labels({reply(text)}, {comma_labels}))") == 2, text
        for text in (
            "billing, technical, other",
            "None~NL~billing",
            "billing, technical~NL~other",
            "billing, technical~NL~- other",
            "- billing~NL~- other",
            "Here are the labels:~NL~billing~NL~other",
            "billing: 0.9; technical: 0.8; other: 0.1",
            '{"labels": ["other"], "warnings": []}',
            '{"category": "other", "warnings": []}',
            "No label applies: billing, technical",
            # An unknown label between remarks, and a sentence that starts with several labels.
            "billing: the invoice, other: the order",
            "- billing: no, other: yes~NL~- technical: yes",
            "billing (the invoice), other (the order)",
            '- "billing": the invoice~NL~- "other": the order',
            "Billing and technical do not apply.",
            "billing / technical / other",
            "- billing~NL~~NL~Another label that could apply:~NL~- technical",
            '{"billing": 0.9, "technical": 0.1}',
            '{"billing": true, "other": true}',
            '[{"label": "billing", "score": 0.9}, {"label": "technical", "score": 0.1}]',
        ):
            query(f"SELECT ai_classify_labels({reply(text)}, {labels});", error="outside the allowed label set")
        query(f"SELECT ai_classify_labels({reply(' ')}, {labels});", error="empty reply instead of a label")
        # "other" can be a remark or a label here.
        query(f"SELECT ai_classify_labels({reply('billing: no, other')}, {labels});", error="expected a JSON array")

        # An explanation below a list, remarks with commas, and details below an item.
        for text, expected in [
            ("- billing~NL~- technical~NL~~NL~Both apply, as the text mentions them.", "[billing, technical]"),
            ("- billing~NL~- technical~NL~~NL~Sales is not mentioned.", "[billing, technical]"),
            ("- billing~NL~~NL~Technical is not mentioned.", "[billing]"),
            ("billing~NL~technical~NL~~NL~Both apply.", "[billing, technical]"),
            ("- billing~NL~~NL~Reasons:~NL~- billing: the invoice is wrong", "[billing]"),
            ("- billing~NL~~NL~Not mentioned:~NL~- technical", "[billing]"),
            ("- billing: the invoice is wrong, twice~NL~- technical: a crash", "[billing, technical]"),
            ("billing (invoice, refund), technical (crash)", "[billing, technical]"),
            ("1. Billing~NL~   - The invoice is wrong.~NL~2. Technical~NL~   - It crashes.", "[billing, technical]"),
            ("**Labels:** - billing~NL~- technical", "[billing, technical]"),
            ("Based on the text, the labels are: billing, technical", "[billing, technical]"),
            # What the reply says about each label.
            ("- billing: no, it is paid~NL~- technical: yes, a crash", "[technical]"),
            ("- billing: yes~NL~- technical: not mentioned", "[billing]"),
            ("- billing: no, unrelated~NL~- technical: yes, clearly", "[technical]"),
            ("**billing** (no, unrelated)~NL~**technical** (yes)", "[technical]"),
            ("- ❌ billing, unrelated~NL~- ✅ technical", "[technical]"),
            ("billing: applies~NL~technical: does not apply", "[billing]"),
            ("Here are the labels:~NL~~NL~- billing: [0]~NL~- technical: [1]", "[technical]"),
            ("billing -> yes~NL~technical -> no", "[billing]"),
            ("- [x] billing~NL~- [ ] technical", "[billing]"),
            ("- [ ] billing~NL~- [ ] technical", "[]"),
            ("✅ billing~NL~❌ technical", "[billing]"),
            ('{"billing": true, "technical": false}', "[billing]"),
            ('{"labels": {"billing": 1, "technical": 0}}', "[billing]"),
            ('{"billing": "no", "technical": "yes", "reason": "it crashes"}', "[technical]"),
            # Other JSON, and backslashes from Markdown.
            ('["billing", []]', "[billing]"),
            ('[{"label": "billing", "reason": "the invoice, twice"}, {"label": "technical"}]', "[billing, technical]"),
            ("Here is the answer:~NL~~NL~\\[ [] \\]", "[]"),
            ('\\[ {"billing": null, "technical": null} ]', "[]"),
            ("[]~NL~~NL~The text does not mention billing.", "[]"),
        ]:
            assert value(f"ai_classify_labels({reply(text)}, {labels})::VARCHAR") == expected, text
        for text in ("bug\\_report, slow\\_query", '["bug\\_report", "slow\\_query"]'):
            named = value(f"ai_classify_labels({reply(text)}, ['bug_report', 'slow_query'])::VARCHAR")
            assert named == "[bug_report, slow_query]", (text, named)
        assert value(f"ai_classify({reply('a\\_b')}, ['a\\_b', 'a_b'])") == "a\\_b"
        # ai_classify reads the same replies when they name one label.
        for text, expected in [
            ("Here is the label:~NL~- billing: the invoice", "billing"),
            ("Based on the text, the category is: billing", "billing"),
            ("billing: no~NL~technical: yes", "technical"),
            ('{"billing": false, "technical": true}', "technical"),
            ('["billing", []]', "billing"),
            ("billing\\_issue", "billing_issue"),
        ]:
            assert value(f"ai_classify({reply(text)}, ['billing', 'technical', 'billing_issue'])") == expected, text
        for text in (
            "Billing is not the topic.",
            "billing: no~NL~technical: no",
            "None of these fits, not even: billing",
        ):
            query(f"SELECT ai_classify({reply(text)}, {labels});", error="outside the allowed label set")

        # Booleans: punctuation, markdown, quotes and a reason after the answer.
        for text, expected in [
            ("True.", True),
            ("No, it is about billing", False),
            ("**Yes**", True),
            ('"false"', False),
            ("Answer: yes", True),
        ]:
            assert value(f"ai_filter({reply(text)}, 'x')") is expected, text
        assert value(f"ai_filter({reply('Not sure')}, 'x', on_error := 'null')") is None
        # Small models only answer well when the question follows the text and asks for yes or no.
        messages = Handler.requests[-1]["messages"]
        system = "Decide whether a text meets a condition. Return only yes or no, in English."
        assert messages[0]["content"] == system, messages
        assert messages[-1]["content"].endswith(
            "\n\nCondition:\nx\n\nDoes the text meet the condition? Return only yes or no, in English."
        ), messages

        # Scores: JSON, labels and explanations are accepted; hex, exponents, ratios and ranges are not.
        for text, expected in [
            ("0.85", 0.85),
            ("**0.7** - relevant", 0.7),
            ("Relevance score: 0.50~NL~~NL~Because...", 0.5),
            ('{"score": 0.4}', 0.4),
            (".5", 0.5),
            ("0,85", 0.85),
            ("Score: 0,7 - relevant", 0.7),
            ("0, not relevant", 0),
            ("0.9 - 2 of 3 terms match", 0.9),
            ("0.8 out of 1", 0.8),
            ("0.8/1.0", 0.8),
            ("0.8/1, relevant", 0.8),
            ("0.8 (out of 1)", 0.8),
            ("I would rate the candidate as 0.95.", 0.95),
            ("I would rate the relevance as 0.8. Both texts discuss invoices.", 0.8),
            ("I would rate the relevance as 0,5, because both mention money", 0.5),
            ("I would rate the relevance as 0. The query is about delivery.", 0),
            ("I would rate the relevance to 0.10, as the texts differ", 0.1),
            ("The relevance is 0.7 out of 1. Both mention invoices.", 0.7),
            ("The relevance is 0.7 out of 1.0", 0.7),
            ("The relevance is 0.7/1.0. Both mention invoices.", 0.7),
            ("The relevance is 0.8 (out of 1).", 0.8),
            ("I would rate it as **1** (out of 1.0). Both mention invoices.", 1),
            ("I would give it a score of **0.6**", 0.6),
        ]:
            assert value(f"ai_rerank({reply(text)}, 'q')") == expected, text
        for text in (
            "0x1p-1",
            "1e-1",
            "8/10",
            "80%",
            "1.5",
            "1 %",
            "1 / 10",
            "1 out of 5",
            "0-1",
            "0 to 1",
            "0,1,1",
            "1/1,000",
            "0.8/1,5",
            "1/1e2",
            "1 (out of 10)",
            "Candidate 1 is relevant",
            "This is 1 of the best",
            "The relevance is not 1",
            "I would rate it as 8.",
            "I would rate it as 1 out of 10.",
            "I would rate it as 1 (out of 10).",
            "The relevance is 1 star",
            "The relevance is 1%.",
            "The first is 0.2, the second is 0.9",
        ):
            assert value(f"ai_rerank({reply(text)}, 'q', on_error := 'null')") is None, text

        # Text outputs are trimmed and ai_extract drops a JSON fence.
        assert value(f"ai_summarize({reply('  short summary  ~NL~')})") == "short summary"
        assert value(f"ai_extract({reply('```json~NL~{\"a\": 1}~NL~```')}, 'a')") == '{"a": 1}'

        # JSON outputs: a fence or a sentence before the JSON is removed.
        assert value(f"ai_complete_json({reply('Here is the JSON: {\"a\": 1}')})") == '{"a": 1}'
        for text in (
            '{"a": 1}~NL~~NL~Hope this helps {or not}!',
            'As shown in [1]: {"a": 1}',
            'The set {x, y} gives {"a": 1}.',
        ):
            assert value(f"ai_complete_json({reply(text)})") == '{"a": 1}', text
        assert value(f"ai_complete_json({reply('The answer is [1, 2].')})") == "[1, 2]"
        # Two answers, or a part of a value that was cut off, are errors.
        for text in ('{"a": 1} {"a": 2}', '{"a": {"b": 1}, "c":', 'Here: {"a": {"b": 1}, "c":'):
            query(f"SELECT ai_complete_json({reply(text)});", error="JSON")
        # Small mistakes that leave no doubt about the value are corrected.
        for text, expected in (
            (r'{"first\_name": "Ann\_B"}', {"first_name": "Ann_B"}),
            (r'{"a": "\*b\* \#1 it\'s \$5 R\&D"}', {"a": "*b* #1 it's $5 R&D"}),
            (r'Here is the JSON:~NL~\{"first\_name": "Ann"\}', {"first_name": "Ann"}),
            (r'{"a": "x\\_y \"z\" \u00e9\_"}', {"a": r'x\_y "z" é_'}),
            ('{"a": "one~NL~two\tthree"}', {"a": "one\ntwo\tthree"}),
            ('{"a": [1, 2,], "b": "x, }",~NL~}', {"a": [1, 2], "b": "x, }"}),
            ('{"a": 1, // the "first"~NL~ "b": "http://x" /* it is } */}', {"a": 1, "b": "http://x"}),
        ):
            assert json.loads(value(f"ai_complete_json({reply(text)})")) == expected, text
        for text in (
            r'{"a": "\d+\_x"}',
            r'{"a": "C:\Users"}',
            '{"a": 1,,}',
            "{'a': 1}",
            '{"a": 1 "b": 2}',
            '{"a": 1 /*}',
            '{"a": 1/* one */2}',
        ):
            query(f"SELECT ai_complete_json({reply(text)});", error="malformed JSON")
        for text in (r'{"score": 0.8, "why": "it\'s good"}', 'Here is the score:~NL~{"score": 0.8}'):
            assert value(f"ai_score({reply(text)}, 'q')") == 0.8, text
        schema = '{"type":"object","properties":{"a":{"type":"string"}}}'
        for text in ('Sure!~NL~```json~NL~{"a": "x"}~NL~```', 'Sure!~NL~```json~NL~{"a": "x",}~NL~```'):
            assert record(f"ai_extract_record({reply(text)}, '{schema}')") == {"a": "x"}, text

        # Schemas keep property order, follow $ref, unwrap nullable anyOf and keep mixed types as text.
        assert (
            value(
                f"""typeof(ai_extract_record({reply('{}')},
            '{{"type":"object","properties":{{"zeta":{{"type":"string"}},"alpha":{{"type":"integer"}}}}}}'))"""
            )
            == "STRUCT(zeta VARCHAR, alpha BIGINT)"
        )
        pydantic = (
            '{"$defs":{"Addr":{"type":"object","properties":{"city":{"type":"string"}}}},"type":"object",'
            '"properties":{"age":{"anyOf":[{"type":"integer"},{"type":"null"}]},"addr":{"$ref":"#/$defs/Addr"},'
            '"v":{"type":["string","integer"]},"n":{"type":["integer","number"]}}}'
        )
        assert value(f"typeof(ai_extract_record({reply('{}')}, '{pydantic}'))") == (
            "STRUCT(age BIGINT, addr STRUCT(city VARCHAR), v VARCHAR, n DOUBLE)"
        )
        answer = '{"age": null, "addr": {"city": "Paris"}, "v": 7, "n": 3}'
        assert query(
            f"SELECT r.age, r.addr.city AS city, r.v, r.n FROM (SELECT ai_extract_record({reply(answer)}, '{pydantic}') r);"
        ) == [{"age": None, "city": "Paris", "v": "7", "n": 3.0}]
        query(
            f"""SELECT ai_extract_record({reply('{"a": 99999999999999999999}')}, '{{"type":"object","properties":{{"a":{{"type":"integer"}}}}}}');""",
            error='ai_extract_record field "a" integer is out of BIGINT range',
        )

        # Deeply nested replies fail cleanly instead of overflowing the stack.
        assert value(f"ai_extract_record({reply('DEEP:30000')}, '{schema}', on_error := 'null') IS NULL") is True
        # Each level of nested objects is read once. The time once doubled with every level.
        nested = '{"type":"integer"}'
        for _ in range(60):
            nested = '{"type":"object","properties":{"a":' + nested + "}}"
        rows = query(f"DESCRIBE SELECT * FROM ai_complete_record('x', '{nested}');")
        assert rows[0]["column_type"].count("STRUCT(") == 59, rows

        # Reasoning blocks are removed; a reply cut off by max_tokens is an error, and its tokens are still logged.
        # Many chat templates put the opening tag in the prompt, so that the reply only has the closing one.
        for text, expected in [
            ("<think>hmm</think>~NL~Answer", "Answer"),
            ("[THINK]hmm[/THINK]Answer", "Answer"),
            ("hmm~NL~<~/think>~NL~~NL~Answer", "Answer"),
            ("hmm.<~/think>Answer", "Answer"),
            ("Close it with `<~/think>`.", "Close it with `</think>`."),
            ("First <think>, then <~/think>.", "First <think>, then </think>."),
            ("hmm</think>Answer", "hmm</think>Answer"),
        ]:
            assert value(f"ai_complete({reply(text)})") == expected, text
        # Without the fix, the first word of the reasoning became the label.
        assert (
            value(f"ai_classify({reply('technical? No, an invoice.~NL~<~/think>~NL~billing')}, {labels})") == "billing"
        )
        query(f"SELECT ai_complete({reply('<think>hmm')});", error="contained only reasoning and no answer")
        query(f"SELECT ai_complete({reply('LENGTH:partial')});", error="max_tokens was reached")
        rows = query(
            f"SELECT ai_complete_json({reply('not json')}, on_error := 'null') AS r; "
            "SELECT status, prompt_tokens, total_tokens FROM ai_usage();"
        )
        assert rows == [{"status": "error", "prompt_tokens": 10, "total_tokens": 15}], rows

        # Decision answers match choices ignoring case and space, and a null confidence is NULL.
        decision = '{"model":"nimble","answers":{"q0":{"type":"choice","choice":"Billing ","confidence":null}}}'
        assert record(
            f"ai_decide({reply('RAW:' + decision)}, {{team: MAP {{'billing': 'b', 'tech': 't'}}}}, provider := 'ollama')"
        ) == {"team": "billing", "team_confidence": None}

        # Generated SQL is found after prose, inside a one-line fence, after a "SQL:" label, and before an explanation.
        for text, expected in [
            ("Here is your query:~NL~```sql~NL~SELECT 42 AS answer;~NL~```~NL~It returns 42.", "SELECT 42 AS answer"),
            ("```sql SELECT 43```", "SELECT 43"),
            ("SQL: SELECT 44;~NL~~NL~This selects 44.", "SELECT 44"),
            ("SELECT 'a;b' AS s; and then some words", "SELECT 'a;b' AS s"),
            ("SELECT $$a;b$$ AS s; and then some words", "SELECT $$a;b$$ AS s"),
            ("SELECT $t$a;$$b$t$ AS s; Done.", "SELECT $t$a;$$b$t$ AS s"),
            ("SELECT 1 AS a$$b$$; and then some words", "SELECT 1 AS a$$b$$"),
            (r"SELECT E'it\'s; ok' AS s; it's done", r"SELECT E'it\'s; ok' AS s"),
            ("SELECT 1 /* a /* b */ c; d */ AS s; Done.", "SELECT 1 /* a /* b */ c; d */ AS s"),
            # Prose can start with a keyword, and an explanation can follow without a semicolon.
            ("With this schema, the query is:~NL~~NL~SELECT 45 AS v", "SELECT 45 AS v"),
            ("SELECT 46 AS v~NL~~NL~This query returns 46.", "SELECT 46 AS v"),
            ("SELECT 47 AS v~NL~~NL~**Explanation**~NL~- v is a number", "SELECT 47 AS v"),
            ("SELECT 48 AS v~NL~Note: it is a number", "SELECT 48 AS v"),
            ("SELECT 'Dear~NL~Reader.' AS v", "SELECT 'Dear\nReader.' AS v"),
            # A comment can read like prose.
            (
                "The query:~NL~SELECT count(*) AS v~NL~-- Source table:~NL~FROM range(3)~NL~This counts rows.",
                "SELECT count(*) AS v\n-- Source table:\nFROM range(3)",
            ),
            (
                "The query:~NL~SELECT count(*) AS v -- all rows:~NL~FROM range(3)",
                "SELECT count(*) AS v -- all rows:\nFROM range(3)",
            ),
            ("(Note: v is a number.)~NL~SELECT 48 AS v~NL~*This returns 48.*", "SELECT 48 AS v"),
            # The first fenced block with SQL, as a table or a plan can come before it.
            ("```~NL~id | name~NL~```~NL~```sql~NL~SELECT 49 AS v~NL~```", "SELECT 49 AS v"),
            ("LOAD json;~NL~SELECT 50 AS v;", "SELECT 50 AS v"),
            ("create a query with one row:~NL~select 51 AS v", "select 51 AS v"),
            # Some models escape SQL like Markdown. In strings, only the underscore changes.
            (r"SELECT order\_id FROM my\_orders", "SELECT order_id FROM my_orders"),
            (
                r"Here's the query:~NL~```sql~NL~SELECT COUNT(\*) FROM a\_b~NL~```~NL~It counts.",
                "SELECT COUNT(*) FROM a_b",
            ),
            (r"The query:~NL~~NL~SELECT a\_b FROM t~NL~~NL~This returns every a\_b.", "SELECT a_b FROM t"),
            (
                r"""SELECT \"Id\" FROM a\_b WHERE c = \'x\' AND d ~ '\d\*' AND e = 'new\_one' -- it's a_b""",
                r"""SELECT "Id" FROM a_b WHERE c = 'x' AND d ~ '\d\*' AND e = 'new_one' -- it's a_b""",
            ),
            (r"SELECT a\_b FROM t WHERE c LIKE '\_%' ESCAPE '\'", r"SELECT a_b FROM t WHERE c LIKE '\_%' ESCAPE '\'"),
            # Two backslashes are one in a pattern.
            (r"SELECT a\_b FROM t WHERE c ~ '\\_\_'", r"SELECT a_b FROM t WHERE c ~ '\\__'"),
            (r"SELECT a\_b FROM t WHERE c ~ \'\d\_\*\'", r"SELECT a_b FROM t WHERE c ~ '\d_\*'"),
            (r"SELECT \"a\_b\", \'it\'\'s\*\' FROM t WHERE c \> 1", r"""SELECT "a_b", 'it''s\*' FROM t WHERE c > 1"""),
            (r"SELECT a\_b, \$\$x\$\$ FROM t \-\- see a\_b", "SELECT a_b, $$x$$ FROM t -- see a_b"),
            (r"SELECT 'a\_b' AS v", r"SELECT 'a\_b' AS v"),
        ]:
            assert value(f"ai_sql({reply(text)})") == expected, text
        # The last lines of these replies are a valid query of their own.
        for text, statement in [
            ("DELETE~NL~FROM users~NL~WHERE id = 1", "DELETE"),
            ("To remove the user:~NL~~NL~DELETE~NL~FROM users~NL~WHERE id = 1;", "DELETE"),
            ("UPDATE t SET a = 1~NL~FROM x WHERE x.id = t.id", "UPDATE"),
            ("INSERT INTO t~NL~VALUES (1)", "INSERT"),
            (r"DELETE FROM my\_orders", "DELETE"),
            ("CREATE TABLE t AS~NL~SELECT 1 AS a", "CREATE"),
            ("This copies the rows:~NL~insert into t~NL~select * from x;", "INSERT"),
            ("This changes the rows:~NL~Update t set a = 1~NL~from x;", "UPDATE"),
            ("This saves the rows:~NL~copy(~NL~select * from x~NL~) to 'x.csv';", "COPY"),
        ]:
            query(f"SELECT ai_sql({reply(text)});", error=f"expected a SELECT statement, got {statement}")
        for text in [
            "SELECT a, sum(b)~NL~FRM t~NL~UNION ALL~NL~SELECT 1, 2",
            # Without its last lines, each of these would count every row.
            "The query:~NL~SELECT count(*)~NL~-- Source table:~NL~FROM t~NL~WHERE a = = 1",
            "SELECT count(*) FROM t~NL~WHERE a::~NL~INTEGER = = 1",
            "SELECT count(*) FROM t~NL~WHERE a = = 1~NL~This counts rows.",
            "SELECT count(*) FROM t~NL~Where a = = 1.",
            "SELECT count(*) FROM t WHERE a = 1~NL~And b = = {'c':~NL~2}",
            "Select count(*) From t Where a = = 1.~NL~From t",
        ]:
            query(f"SELECT ai_sql({reply(text)});", error="syntax error")
        # Without the backslashes, these are valid and search for another pattern.
        for text in [
            r"SELECT a\_b FROM t WHERE c ~ \$\$x\*y\$\$",
            r"SELECT a\_b ~/\* it's a\_b \*~/ FROM t WHERE c ~ 'x\*y' AND d = 'z'",
        ]:
            query(f"SELECT ai_sql({reply(text)});", error="Parser Error")

        # Line mode reads the line number that DuckDB writes, also when the message has another one in it.
        for message, answer, expected in [
            ('Binder Error: column "line 1" not found LINE 3: FROM x', "FROM t", (3, "FROM t")),
            ("pipeline 1 of 7 failed. LINE 2: x", "b", (2, "b")),
            ("error in line: 2", "Line 2: b", (2, "b")),
            ("syntax error on line 3", "The corrected line:~NL~FROM t~NL~The table is t.", (3, "FROM t")),
            ("syntax error LINE 3", "From t~NL~Where a = 1.", (3, "From t\nWhere a = 1.")),
            ("syntax error LINE 3", r"FROM my\_table", (3, "FROM my_table")),
        ]:
            sql = f"'SELECT a,' || chr(10) || 'b' || chr(10) || 'FROM t -- <<<{answer}>>>'"
            rows = query(
                f"SELECT line_number::INT AS n, replacement_line AS l FROM ai_fix_sql({sql}, error := '{message}');"
            )
            assert (rows[0]["n"], rows[0]["l"]) == expected, (message, rows)
        for before, answer, after, expected in [
            # The next line names the backslash as the escape character of the pattern.
            ("SELECT 1 FROM t", r"WHERE a\_b LIKE ''x\_%''", r"ESCAPE ''\''", r"WHERE a_b LIKE 'x\_%'"),
            # The line starts or ends inside a string.
            ("SELECT regexp_matches(s, ''", r"a\*b'') FROM a\_b", "", r"a\*b') FROM a_b"),
            ("SELECT", r"a\_b, c ~ ''\d\*", r"\*'' FROM t", r"a_b, c ~ '\d\*"),
        ]:
            sql = f"'{before}' || chr(10) || 'x y z' || chr(10) || '{after} -- <<<{answer}>>>'"
            rows = query(f"SELECT replacement_line AS l FROM ai_fix_sql({sql}, error := 'syntax error LINE 2: x');")
            assert rows == [{"l": expected}], rows
        # The query without the line is valid, and it would delete every filter.
        for answer in ["I cannot fix this query.", "```sql~NL~```"]:
            sql = f"'SELECT 1 AS a' || chr(10) || 'WHERE a = = 1 -- <<<{answer}>>>'"
            query(
                f"FROM ai_fix_sql({sql}, error := 'syntax error LINE 2: WHERE');",
                error="expected a corrected SQL line, got: " + answer.split("~")[0],
            )

        # dbt semantic context is rendered from the explicitly allowed model only.
        # The provider sees selected names and join metadata, never the raw manifest or another model.
        manifest = (
            '{"semantic_models":[{"name":"orders","node_relation":{"database":"memory",'
            '"schema_name":"main","alias":"ai_schema_prompt_orders"},"entities":[{"name":"order_id",'
            '"type":"primary","expr":"id"}],"dimensions":[{"name":"order_date","type":"time",'
            '"expr":"order_date"}],"measures":[{"name":"revenue","agg":"sum","expr":"amount"}]},'
            '{"name":"hidden","node_relation":{"database":"memory","schema_name":"main",'
            '"alias":"ai_schema_prompt_hidden"},"entities":[{"name":"secret_id","type":"primary"}]}],'
            '"metrics":[{"name":"order_revenue","type":"simple","type_params":{"measure":{"name":"revenue"}}}]}'
        )
        before_requests = len(Handler.requests)
        setup = "CREATE TABLE ai_schema_prompt_orders(id INT, amount INT, order_date DATE);"
        extra = ", include_tables := ['ai_schema_prompt_orders'], dbt_manifest := '" + manifest + "'"
        scoped = query(setup + "SELECT ai_sql(" + reply("SELECT 42") + extra + ") AS v;")
        assert scoped == [{"v": "SELECT 42"}], scoped
        request_text = json.dumps(Handler.requests[before_requests:])
        assert "order_revenue" in request_text and "join_keys" in request_text, request_text
        assert "CREATE TABLE" not in request_text and "sample_query" not in request_text
        assert "ai_schema_prompt_hidden" not in request_text and "semantic_models" not in request_text
        before_requests = len(Handler.requests)
        statement = "SELECT * FROM ai_query_data(" + reply("SELECT 42 AS v") + extra + ");"
        query(setup + statement * 2 + statement.replace("order_revenue", "new_revenue"))
        assert len(Handler.requests) == before_requests + 2
        assert "new_revenue" in json.dumps(Handler.requests[-1])
        query(setup + statement.replace("include_tables", "exclude_tables"), error="requires explicit include_tables")
        assert len(Handler.requests) == before_requests + 2

        rows = query(
            f"SELECT count(*) AS n FROM ai_query_data({reply('FRM nowhere')}, on_error := 'null'); "
            "SELECT status, error FROM ai_usage();"
        )
        assert rows[0]["status"] == "error" and "not a single read-only SELECT" in rows[0]["error"], rows
        assert not rows[0]["error"].startswith("{"), rows
        query(
            "SELECT * FROM ai_fix_sql('SELECT 1 <<<SELECT 2>>>', error := 'syntax error LINE 7');",
            error="points at line 7 but the query has 1 lines",
        )

        # Usage rows: unknown counts are NULL, characters are counted, and Ollama reports cached prompt tokens.
        # query() returns the last result set, so each check ends with the statement it asserts on.
        no_usage = reply('RAW:{"choices":[{"message":{"content":"é"}}]}')
        rows = query(
            f"SELECT ai_complete({no_usage}) AS r; SELECT total_tokens, estimated_cost_usd FROM ai_usage_summary();"
        )
        assert rows == [{"total_tokens": None, "estimated_cost_usd": None}], rows
        rows = query(
            f"SELECT ai_complete({no_usage}) AS r; SELECT response_chars, prompt_tokens, dimensions FROM ai_usage();"
        )
        assert rows == [{"response_chars": 1, "prompt_tokens": None, "dimensions": None}], rows
        rows = query(
            f"SELECT ai_complete({reply('hello')}, provider := 'ollama', model := 'llama3.2') AS r; "
            "SELECT prompt_tokens, cached_prompt_tokens FROM ai_usage();"
        )
        assert rows == [{"prompt_tokens": 53, "cached_prompt_tokens": 52}], rows
    finally:
        server.shutdown()
        server.server_close()
        thread.join()
    print("Output parsing smoke passed: labels, booleans, scores, JSON, schemas, decisions, SQL, usage")


if __name__ == "__main__":
    run(ROOT / "build/release/duckdb")
