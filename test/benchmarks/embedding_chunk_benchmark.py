#!/usr/bin/env python3
"""Compare two linked DuckDB shells on the same SQL and loopback embedding provider."""

import argparse
import json
import os
import statistics
import subprocess
import threading
from http.server import ThreadingHTTPServer
from pathlib import Path

from ai_runtime_benchmark import BenchmarkProviderHandler

# Check the actual results, including the association between each row and its vector.
WORKLOADS = {
    "mixed_models": """
        SELECT count(v), bit_xor(hash(i, v))
        FROM (SELECT i, ai_embed('text-' || i, IF(i % 2 = 0, 'model-a', 'model-b')) v
              FROM range(512) t(i));
    """,
    "fixed_ascii": """
        SELECT count(*), bit_xor(hash(chunk_id, start_offset, end_offset, chunk))
        FROM ai_generate_chunks(repeat('abcdefghij', 1000000), strategy := 'fixed',
                                chunk_size := 100, overlap_percent := 20);
    """,
    "recursive_unicode": """
        SELECT count(*), bit_xor(hash(chunk_id, start_offset, end_offset, chunk))
        FROM ai_generate_chunks(repeat('Één zin. 🙂 ', 250000), strategy := 'recursive',
                                chunk_size := 120, overlap_percent := 10);
    """,
}


def measure(binary, sql, env):
    BenchmarkProviderHandler.reset()
    result = subprocess.run(
        [str(binary), "-batch", "-bail", "-csv", "-noheader", "-init", os.devnull],
        input=(
            "SET threads=1; SET duckdb_ai_provider='openai'; SET duckdb_ai_max_concurrent_requests=4;"
            "CREATE TEMP TABLE clock_start AS SELECT epoch_ns(current_timestamp) t;"
            + sql
            + "SELECT (epoch_ns(current_timestamp) - t) / 1000000.0 FROM clock_start;"
        ),
        env=env,
        text=True,
        capture_output=True,
        timeout=60,
    )
    if result.returncode:
        raise RuntimeError(result.stderr)
    checksum, elapsed = result.stdout.splitlines()
    sizes = BenchmarkProviderHandler.snapshot()
    return {"result": checksum, "ms": float(elapsed), "requests": len(sizes), "inputs": sum(sizes)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--before", required=True, type=Path)
    parser.add_argument("--after", required=True, type=Path)
    parser.add_argument("--repetitions", type=int, default=5)
    args = parser.parse_args()
    if args.repetitions < 1:
        parser.error("repetitions must be positive")
    server = ThreadingHTTPServer(("127.0.0.1", 0), BenchmarkProviderHandler)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_"))}
    env.update(
        OPENAI_API_KEY="benchmark-dummy",
        OPENAI_BASE_URL=f"http://127.0.0.1:{server.server_port}",
        DUCKDB_AI_ALLOWED_HOSTS="127.0.0.1",
    )
    try:
        for name, sql in WORKLOADS.items():
            runs = {"before": [], "after": []}
            for repeat in range(args.repetitions):
                order = ("after", "before") if repeat % 2 else ("before", "after")
                for label in order:
                    runs[label].append(measure(getattr(args, label).resolve(), sql, env))
            assert len({r["result"] for group in runs.values() for r in group}) == 1, runs
            if name == "mixed_models":
                assert all(r["inputs"] == 512 and r["result"].startswith("512,") for g in runs.values() for r in g)
            medians = {label: statistics.median(r["ms"] for r in group) for label, group in runs.items()}
            print(json.dumps({"workload": name, "median_ms": medians, "runs": runs}), flush=True)
    finally:
        server.shutdown()
        server.server_close()
        thread.join(timeout=5)


if __name__ == "__main__":
    main()
