#!/usr/bin/env python3
"""Run the deterministic smoke suites in parallel against a local build. No suite uses the network.

    python3 test/smoke/run_all.py                    # everything, like `make smoke`
    python3 test/smoke/run_all.py quickstart spend   # only these suites
    python3 test/smoke/run_all.py --list
    python3 test/smoke/run_all.py --extension ai.duckdb_extension   # in the CLI of `pip install duckdb-cli`
"""

import argparse
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path

import host_cli

ROOT = Path(__file__).resolve().parents[2]
DUCKDB = ROOT / "build/release/duckdb"
LIBRARY = ROOT / "build/release/src" / ("libduckdb.dylib" if sys.platform == "darwin" else "libduckdb.so")

# Slowest first, so a long suite never starts last. Each name is test/smoke/<name>_smoke.py.
SUITES = [
    "transport_retry",
    "reliability",
    "mock_provider",
    "execution_deadline",
    "jev_batch_evaluation",
    "evals",
    "resumable_enrichment",
    "repository_regression",
    "repository_pass2",
    "extension_upload",
    "output_parsing",
    "schema_reference",
    "batch_cache",
    "trace_evals",
    "async_jobs",
    "decision_providers",
    "native_types",
    "jev_typed",
    "jev_provider",
    "provider_api",
    "response_lookup",
    "json_escaping",
    "token_budget",
    "volatile_offset",
    "embedding_batches",
    "repository_pass3",
    "chaining",
    "error_messages",
    "connection_reuse",
    "retry_defaults",
    "usage_tags",
    "usage_logs",
    "enrich",
    "chat",
    "failover",
    "fair_workers",
    "tenants",
    "enrich_jobs",
    "chat_reads",
    "docs_coverage",
    "quickstart",
    "spend",
    "quack_server",
    "otlp",
    "accuracy_gate",
    "provider_rules",
    "sql_assistant",
    "reply_languages",
]
# These drive several connections of one database through the C API.
LIBRARY_SUITES = {
    "evals",
    "batch_cache",
    "spend",
    "reliability",
    "usage_tags",
    "enrich",
    "enrich_jobs",
    "chat",
    "chat_reads",
    "failover",
    "fair_workers",
    "tenants",
}
# These assert on elapsed time, so they run alone after the others.
TIMED_SUITES = {"execution_deadline", "failover", "fair_workers"}
# Left out with --extension: these need libduckdb, assert on elapsed time or only test a release script.
LOCAL_SUITES = {"enrich_jobs", "chat_reads", "fair_workers", "tenants", "extension_upload"} | TIMED_SUITES
# Not part of the default run: it needs a separate sanitizer build.
SEPARATE_SUITES = {"sanitizer"}
# Each mock server looks up the name of 127.0.0.1 when it starts, which takes 35 seconds on GitHub's Macs. With Python's
# queue of 5 connections, some of many simultaneous requests wait a second.
RUN_WITH_FAST_SERVERS = """
import os, runpy, socket, socketserver, sys
socket.getfqdn = str
socketserver.TCPServer.request_queue_size = 128
del sys.argv[0]
sys.path[0] = os.path.dirname(sys.argv[0])
runpy.run_path(sys.argv[0], run_name="__main__")
"""


def run_suite(name, library):
    command = [sys.executable, "-c", RUN_WITH_FAST_SERVERS, str(ROOT / f"test/smoke/{name}_smoke.py")]
    if library and name in LIBRARY_SUITES:
        command += ["--library", str(library)]
    # A coding agent's environment switches the DuckDB CLI to another output format.
    env = {**os.environ, "DUCKDB_AGENT_MODE": "0"}
    start = time.monotonic()
    result = subprocess.run(
        command, cwd=ROOT, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False
    )
    return name, result.returncode, time.monotonic() - start, result.stdout


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("suites", nargs="*", metavar="suite", help="suite names; default is all of them")
    parser.add_argument("--list", action="store_true", help="print the suite names and exit")
    default_jobs = max(2, min(6, (os.cpu_count() or 2) // 2))
    parser.add_argument("-j", "--jobs", type=int, default=default_jobs, help=f"parallel suites ({default_jobs})")
    parser.add_argument("--extension", type=Path, help="test this extension file instead of the local build")
    args = parser.parse_args()

    on_disk = {path.name[: -len("_smoke.py")] for path in (ROOT / "test/smoke").glob("*_smoke.py")}
    unlisted = on_disk - set(SUITES) - SEPARATE_SUITES
    if unlisted:
        parser.error(f"add these suites to SUITES in run_all.py: {', '.join(sorted(unlisted))}")
    if args.list:
        print("\n".join(SUITES))
        return 0
    unknown = set(args.suites) - set(SUITES)
    if unknown:
        parser.error(f"unknown suites: {', '.join(sorted(unknown))}. Use --list to see the names")
    if args.extension:
        host_cli.install(DUCKDB, args.extension)
    elif not DUCKDB.exists():
        parser.error("build/release/duckdb does not exist; run `GEN=ninja make release` first")

    selected = [name for name in SUITES if not args.suites or name in args.suites]
    if args.extension:
        selected = [name for name in selected if name not in LOCAL_SUITES]
    library = None if args.extension else LIBRARY
    failures = []
    start = time.monotonic()

    def report(name, code, seconds, output):
        print(f"{'ok    ' if code == 0 else 'FAILED'} {name} ({seconds:.1f}s)", flush=True)
        if code != 0:
            failures.append(name)
            print(output.rstrip(), flush=True)

    with ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        parallel = [name for name in selected if name not in TIMED_SUITES]
        for future in as_completed([pool.submit(run_suite, name, library) for name in parallel]):
            report(*future.result())
    for name in selected:
        if name in TIMED_SUITES:
            report(*run_suite(name, library))
    print(f"{len(selected) - len(failures)} of {len(selected)} smoke suites passed in {time.monotonic() - start:.0f}s")
    if failures:
        print(f"Rerun the failures: python3 test/smoke/run_all.py {' '.join(sorted(failures))}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
