#!/usr/bin/env python3
"""Check the local OTLP adapter without a provider or collector process."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


ADAPTER = Path(__file__).resolve().parents[2] / "examples/otlp_to_jsonl.py"


def _sample_export() -> dict:
    return {
        "resourceSpans": [
            {
                "resource": {
                    "attributes": [
                        {"key": "service.name", "value": {"stringValue": "eval-runner"}},
                        {"key": "gen_ai.system", "value": {"stringValue": "openai"}},
                        {"key": "service.version", "value": {"stringValue": "2026.12"}},
                        {"key": "authorization", "value": {"stringValue": "must-not-leak"}},
                    ]
                },
                "scopeSpans": [
                    {
                        "spans": [
                            {
                                "traceId": "0123456789abcdef0123456789abcdef",
                                "spanId": "0123456789abcdef",
                                "startTimeUnixNano": "1700000000000000000",
                                "endTimeUnixNano": "1700000000000000100",
                                "name": "answer",
                                "status": {"code": 1},
                                "attributes": [
                                    {"key": "gen_ai.request.model", "value": {"stringValue": "gpt-test"}},
                                    {"key": "gen_ai.operation.name", "value": {"stringValue": "safe-operation"}},
                                    {"key": "agent.name", "value": {"stringValue": "qa-agent"}},
                                    {"key": "agent.version", "value": {"stringValue": "r7"}},
                                    {"key": "question", "value": {"stringValue": "sanitized question"}},
                                    {"key": "response", "value": {"stringValue": "sanitized response"}},
                                    {"key": "conversation.id", "value": {"stringValue": "conversation-42"}},
                                    {"key": "eval.passed", "value": {"boolValue": True}},
                                    {"key": "gen_ai.usage.input_tokens", "value": {"intValue": "12"}},
                                    {"key": "gen_ai.usage.output_tokens", "value": {"intValue": "7"}},
                                ],
                            },
                            {
                                "traceId": "fedcba9876543210fedcba9876543210",
                                "spanId": "fedcba9876543210",
                                "parentSpanId": "0123456789abcdef",
                                "startTimeUnixNano": "1700000000000000200",
                                "endTimeUnixNano": "1700000000000000300",
                                "name": "failed-tool",
                                "status": {"code": 2},
                                "attributes": [],
                            },
                        ]
                    }
                ],
            }
        ]
    }


def _run(adapter: Path, payload: str, *extra: str):
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        source = root / "input.json"
        output = root / "output.jsonl"
        source.write_text(payload, encoding="utf-8")
        command = [
            sys.executable,
            str(adapter),
            "--tenant",
            "tenant-a",
            "--input",
            str(source),
            "--output",
            str(output),
            *extra,
        ]
        result = subprocess.run(command, capture_output=True, text=True, check=False)
        output_text = output.read_text(encoding="utf-8") if output.exists() else None
        return result, output_text


def test_content_and_mapping(adapter: Path) -> None:
    result, output_text = _run(
        adapter,
        json.dumps(_sample_export()),
        "--include-content",
        "question,response,conversation_id,model,agent,version,outcome",
    )
    assert result.returncode == 0, result.stderr
    assert output_text is not None
    rows = [json.loads(line) for line in output_text.splitlines()]
    assert len(rows) == 2
    first = rows[0]
    assert list(first) == [
        "tenant",
        "trace_id",
        "span_id",
        "parent_span_id",
        "start_ns",
        "end_ns",
        "service",
        "operation",
        "provider",
        "model",
        "workflow",
        "revision",
        "conversation_hash",
        "input",
        "output",
        "status",
        "passed",
        "input_tokens",
        "output_tokens",
    ]
    assert first["tenant"] == "tenant-a"
    assert first["model"] == "gpt-test"
    assert first["workflow"] == "qa-agent"
    assert first["revision"] == "r7"
    assert first["operation"] == "safe-operation"
    assert first["conversation_hash"] == "sha256:" + hashlib.sha256(b"tenant-a\0conversation-42").hexdigest()
    assert first["input"] == "sanitized question"
    assert first["output"] == "sanitized response"
    assert first["passed"] is True
    assert first["status"] == "ok"
    assert first["input_tokens"] == 12 and first["output_tokens"] == 7
    assert rows[1]["status"] == "error" and rows[1]["passed"] is None
    serialized = output_text
    assert "must-not-leak" not in serialized
    assert "conversation-42" not in serialized


def test_default_is_metadata_only(adapter: Path) -> None:
    result, output_text = _run(adapter, json.dumps(_sample_export()))
    assert result.returncode == 0, result.stderr
    assert output_text is not None
    row = json.loads(output_text.splitlines()[0])
    assert row["service"] == "eval-runner" and row["provider"] == "openai"
    assert row["model"] is None and row["workflow"] is None and row["revision"] is None
    assert row["input"] is None and row["output"] is None and row["conversation_hash"] is None
    assert row["passed"] is None


def test_jsonl_and_atomic_failure(adapter: Path) -> None:
    lines = json.dumps(_sample_export()) + "\n" + json.dumps(_sample_export()) + "\n"
    result, output_text = _run(adapter, lines)
    assert result.returncode == 0, result.stderr
    assert output_text is not None and len(output_text.splitlines()) == 4
    bad = json.dumps({"resourceSpans": [{"scopeSpans": [{"spans": [{"traceId": "bad"}]}]}]})
    result, output_text = _run(adapter, bad)
    assert result.returncode != 0
    assert output_text is None


def _minimal_export(
    *,
    trace_id: str = "01" * 16,
    span_id: str = "02" * 8,
    parent_span_id=None,
    status_code=0,
    start="1700000000000000000",
    end="1700000000000000001",
    attributes=None,
) -> dict:
    span = {
        "traceId": trace_id,
        "spanId": span_id,
        "startTimeUnixNano": start,
        "endTimeUnixNano": end,
        "name": "untrusted freeform span name",
        "status": {"code": status_code},
        "attributes": attributes or [],
    }
    if parent_span_id is not None:
        span["parentSpanId"] = parent_span_id
    return {"resourceSpans": [{"scopeSpans": [{"spans": [span]}]}]}


def test_stdin_is_utf8(adapter: Path) -> None:
    text = "Grüße für 5 €"
    payload = _minimal_export(attributes=[{"key": "question", "value": {"stringValue": text}}])
    with tempfile.TemporaryDirectory() as directory:
        output = Path(directory) / "output.jsonl"
        result = subprocess.run(
            [sys.executable, str(adapter), "--tenant", "t", "--output", str(output), "--include-content", "question"],
            input=json.dumps(payload, ensure_ascii=False).encode("utf-8"),
            capture_output=True,
            check=False,
            # The encoding of a pipe on Windows.
            env={**os.environ, "PYTHONIOENCODING": "cp1252"},
        )
        assert result.returncode == 0, result.stderr
        assert json.loads(output.read_text(encoding="utf-8"))["input"] == text


def test_strict_validation_and_object_bound(adapter: Path) -> None:
    invalid_payloads = [
        _minimal_export(trace_id="０" + "1" * 31),
        _minimal_export(span_id="03" * 8, parent_span_id="03" * 8),
        _minimal_export(status_code=True),
        _minimal_export(status_code="STATUS_CODE_OK"),
        _minimal_export(status_code=3),
        _minimal_export(status_code=1.0),
        _minimal_export(start=str(1 << 63)),
        _minimal_export(attributes=[{"key": "gen_ai.usage.input_tokens", "value": {"intValue": "-1"}}]),
    ]
    for payload in invalid_payloads:
        result, output_text = _run(adapter, json.dumps(payload))
        assert result.returncode != 0
        assert output_text is None
        assert "traceId" not in result.stderr or "012345" not in result.stderr

    # Two individually valid values exceed the bound together in one read. The
    # parser must bound each JSON value, not the unread chunk as a whole.
    payload = json.dumps(_minimal_export()) * 8
    assert len(payload) > 1024
    result, output_text = _run(adapter, payload, "--max-record-bytes", "1024")
    assert result.returncode == 0, result.stderr
    assert output_text is not None and len(output_text.splitlines()) == 8

    result, output_text = _run(adapter, json.dumps(_minimal_export()))
    assert result.returncode == 0, result.stderr
    assert output_text is not None
    row = json.loads(output_text)
    assert row["operation"] is None and row["status"] == "unset"
    large = _minimal_export(attributes=[{"key": "ai.question", "value": {"stringValue": "é" * 40000}}])
    result, output_text = _run(adapter, json.dumps(large))
    assert result.returncode == 0 and json.loads(output_text)["input"] is None
    result, output_text = _run(adapter, json.dumps(large, ensure_ascii=False), "--max-record-bytes", "60000")
    assert result.returncode != 0 and not output_text and "Traceback" not in result.stderr
    result, output_text = _run(adapter, payload + "{")
    assert result.returncode != 0 and output_text is None


def main() -> int:
    adapter = ADAPTER
    test_content_and_mapping(adapter)
    test_default_is_metadata_only(adapter)
    test_jsonl_and_atomic_failure(adapter)
    test_stdin_is_utf8(adapter)
    test_strict_validation_and_object_bound(adapter)
    print("otlp smoke tests passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
