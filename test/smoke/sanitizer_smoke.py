#!/usr/bin/env python3
"""Run owned-code ASan/UBSan regressions using an uninstrumented DuckDB host."""

import argparse
import os
import shlex
import subprocess
import tempfile
from pathlib import Path

from batch_cache_smoke import run as batch_cache
from evals_smoke import run as evals
from repository_regression_smoke import run as regressions
from repository_pass2_smoke import run as pass2
from response_lookup_smoke import run as response_lookups
from token_budget_smoke import run as token_budgets
from jev_typed_smoke import run as typed_jev
from transport_retry_smoke import run as transport_retries
from json_escaping_smoke import run as json_escaping
from schema_reference_smoke import run as schema_references

# Keep the DuckDB CLI on its default box output when a coding agent runs these tests.
os.environ["DUCKDB_AGENT_MODE"] = "0"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, required=True)
    parser.add_argument("--extension", type=Path, required=True)
    args = parser.parse_args()
    runtime = subprocess.check_output(["gcc", "-print-file-name=libasan.so"], text=True).strip()
    if not Path(runtime).is_file():
        raise RuntimeError("GCC AddressSanitizer runtime is unavailable")
    load = "LOAD '" + str(args.extension.resolve()).replace("'", "''") + "';"
    with tempfile.TemporaryDirectory(prefix="ai-sanitizer-") as directory:
        wrapper = Path(directory) / "duckdb"
        command = [
            "env",
            "LD_PRELOAD=" + runtime,
            "ASAN_OPTIONS=detect_leaks=1:halt_on_error=1",
            "UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1",
            str(args.duckdb.resolve()),
            "-unsigned",
            "-cmd",
            load,
        ]
        wrapper.write_text("#!/bin/sh\nexec " + " ".join(shlex.quote(value) for value in command) + ' "$@"\n')
        wrapper.chmod(0o700)
        batch_cache(wrapper)
        evals(wrapper)
        regressions(wrapper)
        pass2(wrapper)
        response_lookups(wrapper)
        token_budgets(wrapper)
        typed_jev(wrapper)
        transport_retries(wrapper)
        json_escaping(wrapper)
        # A function needs several times more stack here.
        schema_references(wrapper, small_stack=False)
        subprocess.run(
            ["python3", str(Path(__file__).with_name("reliability_smoke.py")), "--duckdb", str(wrapper)], check=True
        )
    print("owned C++ ASan/UBSan checks passed")


if __name__ == "__main__":
    main()
