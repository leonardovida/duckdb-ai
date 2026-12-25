#!/usr/bin/env python3
"""Convert OTLP/HTTP JSON trace exports to allowlisted JSONL.

This adapter deliberately has no HTTP listener and no third-party dependencies.  It
accepts OTLP JSON export objects, JSON arrays of export objects, concatenated JSON
objects, and Collector file-exporter JSONL.  Values are processed one export object
at a time, and the output is committed atomically only after the input validates.

The wire shape follows the OpenTelemetry OTLP JSON mapping.  See:
https://opentelemetry.io/docs/specs/otlp/#json-protobuf-encoding
https://opentelemetry.io/docs/specs/otel/trace/api/#span
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
from typing import Any, Dict, Iterator, Mapping, Optional, Sequence, Set, TextIO, Tuple


STATUS_CODES = {0: "unset", 1: "ok", 2: "error"}

INCLUDE_CHOICES = frozenset(
    {"question", "response", "conversation_id", "model", "agent", "version", "agent_version", "outcome"}
)

# These are intentionally explicit.  In particular, arbitrary attributes,
# headers, baggage, and events are never copied to the canonical record.
ATTRIBUTE_KEYS: Dict[str, Tuple[str, ...]] = {
    "service": ("service.name",),
    "operation": ("gen_ai.operation.name",),
    "provider": ("gen_ai.provider.name", "gen_ai.system", "ai.provider", "llm.provider", "provider.name"),
    "model": ("gen_ai.request.model", "gen_ai.response.model", "ai.model", "model.name", "model"),
    "workflow": ("agent.name", "gen_ai.agent.name", "workflow.name", "ai.workflow.name"),
    "revision": (
        "agent.version",
        "gen_ai.agent.version",
        "workflow.version",
        "workflow.revision",
        "service.version",
        "deployment.version",
        "git.commit.sha",
    ),
    "question": (
        "ai.question",
        "question",
        "input.question",
        "gen_ai.prompt",
        "gen_ai.input",
        "input",
    ),
    "response": (
        "ai.response",
        "response",
        "output.response",
        "gen_ai.completion",
        "gen_ai.output",
        "output",
    ),
    "conversation_id": (
        "conversation.id",
        "conversation_id",
        "ai.conversation.id",
        "gen_ai.conversation.id",
    ),
    "outcome": (
        "eval.passed",
        "evaluation.passed",
        "business.outcome.passed",
        "outcome.passed",
        "outcome",
        "passed",
    ),
    "input_tokens": (
        "gen_ai.usage.input_tokens",
        "gen_ai.usage.prompt_tokens",
        "ai.input_tokens",
        "llm.usage.input_tokens",
        "input_tokens",
    ),
    "output_tokens": (
        "gen_ai.usage.output_tokens",
        "gen_ai.usage.completion_tokens",
        "ai.output_tokens",
        "llm.usage.output_tokens",
        "output_tokens",
    ),
}


def _allowed_keys(include: Set[str]) -> Set[str]:
    categories = {"service", "provider", "operation", "input_tokens", "output_tokens"}
    categories.update({"agent": "workflow", "version": "revision"}.get(k, k) for k in include if k != "agent_version")
    return {key for category in categories for key in ATTRIBUTE_KEYS[category]}


MAX_ATTRIBUTE_CHARS = 32 * 1024
MAX_METADATA_CHARS = 2048
MAX_TENANT_CHARS = 128
MAX_SIGNED_BIGINT = (1 << 63) - 1
TOKEN_KEYS = frozenset(ATTRIBUTE_KEYS["input_tokens"] + ATTRIBUTE_KEYS["output_tokens"])


class AdapterError(Exception):
    """An expected, safe-to-report input or output error."""


def _safe_text(value: Any, *, limit: int = MAX_ATTRIBUTE_CHARS) -> Optional[str]:
    if not isinstance(value, str):
        return None
    if len(value) > limit:
        raise AdapterError("recognized attribute value exceeds the configured bound")
    return value if value else None


def _scalar_attribute_value(value: Any) -> Any:
    """Read only OTLP scalar AnyValue members; compound values are ignored."""
    if not isinstance(value, Mapping):
        return None
    for member in ("stringValue", "boolValue", "intValue", "doubleValue"):
        if member in value:
            scalar = value[member]
            if member == "stringValue":
                return _safe_text(scalar)
            if member == "boolValue":
                return scalar if isinstance(scalar, bool) else None
            if member == "intValue":
                return _parse_integer(scalar, max_value=MAX_SIGNED_BIGINT)
            if member == "doubleValue":
                return scalar if isinstance(scalar, (int, float)) and not isinstance(scalar, bool) else None
    return None


def _iter_attributes(container: Any, allowed: Set[str]) -> Iterator[Tuple[str, Any]]:
    if container is None:
        return
    if not isinstance(container, list):
        raise AdapterError("OTLP attributes must be an array")
    for attribute in container:
        if not isinstance(attribute, Mapping):
            raise AdapterError("OTLP attribute entry must be an object")
        key = attribute.get("key")
        if not isinstance(key, str):
            raise AdapterError("OTLP attribute key must be text")
        # Do not inspect values for keys outside the explicit allowlist.
        if key in allowed:
            yield key, _scalar_attribute_value(attribute.get("value"))


def _collect_attributes(resource: Any, span: Any, allowed: Set[str]) -> Dict[str, Any]:
    wanted: Dict[str, Any] = {}

    def collect(container: Any) -> None:
        for key, value in _iter_attributes(container, allowed):
            if key in TOKEN_KEYS and (
                not isinstance(value, int) or isinstance(value, bool) or value < 0 or value > MAX_SIGNED_BIGINT
            ):
                raise AdapterError("token count attribute must be a nonnegative signed integer")
            wanted[key] = value

    resource_attributes = resource.get("attributes") if isinstance(resource, Mapping) else None
    collect(resource_attributes)
    span_attributes = span.get("attributes") if isinstance(span, Mapping) else None
    collect(span_attributes)
    return wanted


def _first(attributes: Mapping[str, Any], category: str) -> Any:
    for key in ATTRIBUTE_KEYS[category]:
        value = attributes.get(key)
        if value is not None:
            return value
    return None


def _parse_integer(value: Any, *, max_value: int) -> Optional[int]:
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        number = value
    elif isinstance(value, str) and len(value) <= 19 and value.isascii() and value.isdigit():
        number = int(value)
    else:
        return None
    if number < 0 or number > max_value:
        return None
    return number


def _required_integer(value: Any, field: str, *, max_value: int) -> int:
    number = _parse_integer(value, max_value=max_value)
    if number is None:
        raise AdapterError(f"span {field} must be an unsigned decimal integer")
    return number


def _validate_id(value: Any, field: str, length: int, *, optional: bool = False) -> Optional[str]:
    if value is None or value == "":
        if optional:
            return None
        raise AdapterError(f"span {field} is required")
    if not isinstance(value, str) or len(value) != length:
        raise AdapterError(f"span {field} has an invalid length")
    if any(char not in "0123456789abcdefABCDEF" for char in value):
        raise AdapterError(f"span {field} is not hexadecimal") from None
    normalized = value.lower()
    if all(char == "0" for char in normalized):
        raise AdapterError(f"span {field} must not be all zero")
    return normalized


def _status(span: Mapping[str, Any]) -> str:
    status = span.get("status")
    if status is None:
        return "unset"
    if not isinstance(status, Mapping):
        raise AdapterError("span status must be an object")
    code = status.get("code", 0)
    if isinstance(code, bool) or not isinstance(code, int):
        raise AdapterError("span status code must be an integer")
    normalized = STATUS_CODES.get(code)
    if normalized is None:
        raise AdapterError("span status code is unknown")
    return normalized


def _business_outcome(value: Any) -> Optional[bool]:
    # This is deliberately separate from span status.  Only an explicit outcome
    # value can set passed; no inference is made from STATUS_CODE_OK/ERROR.
    if isinstance(value, bool):
        return value
    if isinstance(value, str):
        normalized = value.strip().lower()
        if normalized in {"true", "pass", "passed"}:
            return True
        if normalized in {"false", "fail", "failed"}:
            return False
    return None


def _hash_conversation(tenant: str, value: Any) -> Optional[str]:
    text = _safe_text(value)
    if text is None:
        return None
    scoped = tenant.encode("ascii") + b"\0" + text.encode("utf-8")
    return "sha256:" + hashlib.sha256(scoped).hexdigest()


def canonical_span(tenant: str, resource: Any, span: Any, allowed: Set[str]) -> Dict[str, Any]:
    if not isinstance(span, Mapping):
        raise AdapterError("span must be an object")
    attributes = _collect_attributes(resource, span, allowed)
    trace_id = _validate_id(span.get("traceId"), "traceId", 32)
    span_id = _validate_id(span.get("spanId"), "spanId", 16)
    parent_span_id = _validate_id(span.get("parentSpanId"), "parentSpanId", 16, optional=True)
    if parent_span_id is not None and parent_span_id == span_id:
        raise AdapterError("span parentSpanId must differ from spanId")
    start_ns = _required_integer(span.get("startTimeUnixNano"), "startTimeUnixNano", max_value=MAX_SIGNED_BIGINT)
    end_ns = _required_integer(span.get("endTimeUnixNano"), "endTimeUnixNano", max_value=MAX_SIGNED_BIGINT)
    if start_ns == 0:
        raise AdapterError("span startTimeUnixNano must be greater than zero")
    if end_ns < start_ns:
        raise AdapterError("span endTimeUnixNano precedes startTimeUnixNano")

    service = _safe_text(_first(attributes, "service"), limit=MAX_METADATA_CHARS)
    operation = _safe_text(_first(attributes, "operation"), limit=MAX_METADATA_CHARS)
    provider = _safe_text(_first(attributes, "provider"), limit=MAX_METADATA_CHARS)
    model = _safe_text(_first(attributes, "model"), limit=MAX_METADATA_CHARS)
    workflow = _safe_text(_first(attributes, "workflow"), limit=MAX_METADATA_CHARS)
    revision = _safe_text(_first(attributes, "revision"), limit=MAX_METADATA_CHARS)
    conversation_hash = _hash_conversation(tenant, _first(attributes, "conversation_id"))
    question = _safe_text(_first(attributes, "question"))
    response = _safe_text(_first(attributes, "response"))
    passed = _business_outcome(_first(attributes, "outcome"))
    input_tokens = _parse_integer(_first(attributes, "input_tokens"), max_value=MAX_SIGNED_BIGINT)
    output_tokens = _parse_integer(_first(attributes, "output_tokens"), max_value=MAX_SIGNED_BIGINT)

    return {
        "tenant": tenant,
        "trace_id": trace_id,
        "span_id": span_id,
        "parent_span_id": parent_span_id,
        "start_ns": start_ns,
        "end_ns": end_ns,
        "service": service,
        "operation": operation,
        "provider": provider,
        "model": model,
        "workflow": workflow,
        "revision": revision,
        "conversation_hash": conversation_hash,
        "input": question,
        "output": response,
        "status": _status(span),
        "passed": passed,
        "input_tokens": input_tokens,
        "output_tokens": output_tokens,
    }


def _spans_from_root(value: Any) -> Iterator[Tuple[Any, Any]]:
    """Yield (resource, span) pairs from OTLP export JSON or a single span."""
    if isinstance(value, list):
        for item in value:
            yield from _spans_from_root(item)
        return
    if not isinstance(value, Mapping):
        raise AdapterError("OTLP export value must be an object or array")
    if "resourceSpans" in value:
        resource_spans = value["resourceSpans"]
        if not isinstance(resource_spans, list):
            raise AdapterError("resourceSpans must be an array")
        for resource_span in resource_spans:
            if not isinstance(resource_span, Mapping):
                raise AdapterError("resourceSpans entry must be an object")
            resource = resource_span.get("resource") or {}
            scopes = resource_span.get("scopeSpans")
            if scopes is None:
                scopes = resource_span.get("instrumentationLibrarySpans")
            if scopes is None and "spans" in resource_span:
                scopes = [resource_span]
            if not isinstance(scopes, list):
                raise AdapterError("scopeSpans must be an array")
            for scope in scopes:
                if not isinstance(scope, Mapping) or not isinstance(scope.get("spans"), list):
                    raise AdapterError("scopeSpans entry must contain a spans array")
                for span in scope["spans"]:
                    yield resource, span
        return
    if "traceId" in value or "spanId" in value:
        yield {}, value
        return
    if "spans" in value:
        if not isinstance(value["spans"], list):
            raise AdapterError("spans must be an array")
        resource = value.get("resource") or {}
        for span in value["spans"]:
            yield resource, span
        return
    raise AdapterError("input is not an OTLP trace export")


def iter_json_values(stream: TextIO, max_record_bytes: int) -> Iterator[Any]:
    """Bound each export individually, including partial reads and UTF-8 bytes."""
    decoder = json.JSONDecoder()
    buffer = ""
    cursor = 0
    eof = False
    while True:
        while cursor < len(buffer) and buffer[cursor] in " \t\n\r":
            cursor += 1
        if cursor < len(buffer):
            try:
                value, end = decoder.raw_decode(buffer, cursor)
            except json.JSONDecodeError:
                if eof:
                    raise AdapterError("malformed JSON input") from None
            else:
                if len(buffer[cursor:end].encode("utf-8")) > max_record_bytes:
                    raise AdapterError("JSON record exceeds the configured byte bound")
                cursor = end
                yield value
                continue
        elif eof:
            return

        # Compact only at a read boundary. Grow geometrically for a single
        # large export rather than parsing the entire prefix for every 64 KiB.
        buffer = buffer[cursor:]
        cursor = 0
        size = len(buffer.encode("utf-8"))
        if size >= max_record_bytes:
            raise AdapterError("incomplete or oversized JSON record")
        chunk = stream.read(min(max(65536, len(buffer)), max_record_bytes - size))
        eof = not chunk
        buffer += chunk


def _parse_include(values: Sequence[str]) -> Set[str]:
    include: Set[str] = set()
    aliases = {
        "conversation": "conversation_id",
        "conversation-id": "conversation_id",
        "agent-version": "agent_version",
    }
    for value in values:
        for item in value.split(","):
            item = item.strip().lower()
            if not item:
                continue
            item = aliases.get(item, item)
            if item not in INCLUDE_CHOICES:
                choices = ", ".join(sorted(INCLUDE_CHOICES))
                raise AdapterError(f"unknown --include-content category; choose from {choices}")
            include.add(item)
    if "agent_version" in include:
        include.update({"agent", "version"})
    return include


def _validate_tenant(value: str) -> str:
    if not isinstance(value, str) or not value or len(value) > MAX_TENANT_CHARS:
        raise AdapterError("tenant must be non-empty and at most 128 characters")
    if any(ord(char) < 0x21 or ord(char) > 0x7E for char in value):
        raise AdapterError("tenant must contain printable ASCII only")
    return value


def _open_atomic_output(path: Path, overwrite: bool) -> Tuple[TextIO, Path]:
    parent = path.parent
    if not parent.is_dir():
        raise AdapterError("output directory does not exist")
    if path.exists() and not overwrite:
        raise AdapterError("output exists; pass --overwrite to replace it")
    handle = tempfile.NamedTemporaryFile(
        mode="w", encoding="utf-8", newline="\n", dir=parent, prefix=f".{path.name}.", suffix=".tmp", delete=False
    )
    os.chmod(handle.name, 0o600)
    return handle, Path(handle.name)


def _commit_atomic(temp_path: Path, output_path: Path, overwrite: bool) -> None:
    if overwrite:
        os.replace(temp_path, output_path)
        return
    try:
        os.link(temp_path, output_path)
    except FileExistsError:
        raise AdapterError("output appeared during conversion; refusing to overwrite") from None
    finally:
        try:
            temp_path.unlink()
        except FileNotFoundError:
            pass


def convert(
    input_stream: TextIO, output_path: Path, tenant: str, include: Set[str], *, max_record_bytes: int, overwrite: bool
) -> int:
    allowed = _allowed_keys(include)
    handle, temp_path = _open_atomic_output(output_path, overwrite)
    count = 0
    try:
        with handle:
            for value in iter_json_values(input_stream, max_record_bytes):
                for resource, span in _spans_from_root(value):
                    canonical = canonical_span(tenant, resource, span, allowed)
                    handle.write(json.dumps(canonical, ensure_ascii=False, separators=(",", ":")))
                    handle.write("\n")
                    count += 1
            handle.flush()
            os.fsync(handle.fileno())
        _commit_atomic(temp_path, output_path, overwrite)
    except Exception:
        try:
            temp_path.unlink()
        except FileNotFoundError:
            pass
        raise
    return count


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    parser.add_argument("--tenant", required=True, help="operator-supplied tenant identifier")
    parser.add_argument("--input", default="-", help="OTLP JSON/JSONL input path, or - for stdin")
    parser.add_argument("--output", required=True, help="canonical JSONL output path")
    parser.add_argument(
        "--include-content",
        action="append",
        default=[],
        metavar="CATEGORY[,CATEGORY...]",
        help="explicit allowlist: question,response,conversation_id,model,agent_version,outcome",
    )
    parser.add_argument(
        "--max-record-bytes", type=int, default=4 * 1024 * 1024, help="maximum buffered JSON record size"
    )
    parser.add_argument("--overwrite", action="store_true", help="atomically replace an existing output")
    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)
    try:
        tenant = _validate_tenant(args.tenant)
        if args.max_record_bytes < 1024 or args.max_record_bytes > 64 * 1024 * 1024:
            raise AdapterError("max-record-bytes must be between 1024 and 67108864")
        include = _parse_include(args.include_content)
        input_handle: TextIO
        close_input = False
        if args.input == "-":
            # JSON is UTF-8. The default for a pipe on Windows is a code page such as cp1252.
            sys.stdin.reconfigure(encoding="utf-8")
            input_handle = sys.stdin
        else:
            if Path(args.input).resolve() == Path(args.output).resolve():
                raise AdapterError("input and output must be separate files")
            input_handle = open(args.input, "r", encoding="utf-8", newline="")
            close_input = True
        try:
            count = convert(
                input_handle,
                Path(args.output),
                tenant,
                include,
                max_record_bytes=args.max_record_bytes,
                overwrite=args.overwrite,
            )
        finally:
            if close_input:
                input_handle.close()
    except (ValueError, RecursionError):
        print("otlp_to_jsonl: error: invalid or excessively nested JSON", file=sys.stderr)
        return 2
    except (AdapterError, OSError) as error:
        print(f"otlp_to_jsonl: error: {error}", file=sys.stderr)
        return 2
    print(f"converted {count} spans", file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
