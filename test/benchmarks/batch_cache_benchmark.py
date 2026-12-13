#!/usr/bin/env python3
"""Compare model-bound work and output checksums on two release shells using loopback only."""

import argparse
import json
import os
import statistics
import subprocess
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path


class Provider(BaseHTTPRequestHandler):
    sizes = []

    def log_message(self, *_):
        pass

    def do_POST(self):
        size = int(self.headers["Content-Length"])
        body = json.loads(self.rfile.read(size))
        time.sleep(0.002)
        if self.path.endswith("/embeddings"):
            texts = body["input"]
            texts = texts if isinstance(texts, list) else [texts]
            self.sizes.append((len(texts), size))
            response = {"data": [{"index": i, "embedding": [int(t), 1.0]} for i, t in enumerate(texts)]}
        else:
            questions = body["questions"]
            packed = body["input"].startswith("{")
            records = json.loads(body["input"]) if packed else {"q0": body["input"]}
            self.sizes.append((len(records), size))
            answers = []
            for question in reversed(questions):
                key = question["name"]
                text = records[key.split("q")[0] if packed else key]
                answers.append({"type": "predicate", "name": key, "probability": int(text) % 2})
            response = {"model": body["model"], "answers": answers}
        encoded = json.dumps(response).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(encoded)))
        self.end_headers()
        self.wfile.write(encoded)


def measure(binary, env, expression, rows, warm):
    Provider.sizes.clear()
    seed = f"CREATE TEMP TABLE seed AS SELECT {expression} v FROM range(16) t(i);" if warm else ""
    sql = f"""
        SET threads=1;
        SET duckdb_ai_max_concurrent_requests=4;
        {seed}
        CREATE TEMP TABLE timer AS SELECT epoch_ns(current_timestamp) t;
        SELECT count(v), bit_xor(hash(i,v)) FROM (SELECT i, {expression} AS v FROM range({rows}) t(i));
        SELECT (epoch_ns(current_timestamp)-t)/1000000.0 FROM timer;
    """
    result = subprocess.run(
        [str(binary.resolve()), "-batch", "-bail", "-csv", "-noheader", "-init", os.devnull],
        input=sql,
        capture_output=True,
        text=True,
        timeout=60,
        env=env,
    )
    if result.returncode:
        raise RuntimeError(result.stderr)
    checksum, elapsed = result.stdout.splitlines()
    assert checksum.startswith(f"{rows},"), checksum
    sizes = Provider.sizes
    if warm:
        assert sizes and sizes[0][0] == 16, sizes
        sizes = sizes[1:]
    return {
        "result": checksum,
        "ms": float(elapsed),
        "requests": len(sizes),
        "inputs": sum(n for n, _ in sizes),
        "request_bytes": sum(size for _, size in sizes),
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", type=Path, required=True)
    parser.add_argument("--after", type=Path, required=True)
    parser.add_argument("--repetitions", type=int, default=5)
    args = parser.parse_args()
    if args.repetitions < 1:
        parser.error("repetitions must be positive")
    server = ThreadingHTTPServer(("127.0.0.1", 0), Provider)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_"))}
    env.update(
        DUCKDB_AGENT_MODE="0",
        DUCKDB_AI_ALLOWED_HOSTS="127.0.0.1",
        OPENAI_API_KEY="mock",
        OPENAI_BASE_URL=f"http://127.0.0.1:{server.server_port}/v1",
    )
    decisions = "ai_decide(i, {odd:'Is it odd?'}, provider := 'openai', batch_size := 16"
    try:
        for name, rows, expression in (
            ("repeated_embeddings", 2048, "ai_embed(i % 16, provider := 'openai', cache := true)"),
            ("warm_embeddings", 2048, "ai_embed(i % 16, provider := 'openai', cache := true)"),
            ("unique_embeddings", 2048, "ai_embed(i, provider := 'openai', cache := true)"),
            ("packed_decisions", 128, decisions + "{extra}).odd"),
        ):
            runs = {"before": [], "after": []}
            for repeat in range(args.repetitions):
                order = ("after", "before") if repeat % 2 else ("before", "after")
                for label in order:
                    extra = ", pack_rows := true" if label == "after" else ""
                    runs[label].append(
                        measure(
                            getattr(args, label),
                            env,
                            expression.replace("{extra}", extra),
                            rows,
                            name == "warm_embeddings",
                        )
                    )
            assert len({r["result"] for group in runs.values() for r in group}) == 1, runs
            medians = {label: statistics.median(r["ms"] for r in group) for label, group in runs.items()}
            print(json.dumps({"workload": name, "median_ms": medians, "runs": runs}), flush=True)
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


if __name__ == "__main__":
    main()
