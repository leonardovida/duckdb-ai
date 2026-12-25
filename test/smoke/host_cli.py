#!/usr/bin/env python3
"""Put the official DuckDB CLI at build/release/duckdb, so that the smoke suites test a built extension file with it.

    pip install duckdb-cli==2.0.1
    python3 test/smoke/host_cli.py --extension ai.duckdb_extension
    python3 test/smoke/run_all.py --no-library
"""

import argparse
import os
import shlex
import subprocess
import sys
from importlib.util import find_spec
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--extension", type=Path, required=True)
    args = parser.parse_args()
    package = find_spec("duckdb_cli")
    if not package:
        parser.error("install the official CLI first: pip install duckdb-cli")
    # The package's own launcher would not pass a signal on to the CLI.
    host = Path(package.origin).with_name("duckdb.exe" if os.name == "nt" else "duckdb")
    load = "LOAD '" + args.extension.resolve(strict=True).as_posix().replace("'", "''") + "';"
    target = ROOT / "build/release/duckdb"
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists():
        parser.error(f"{target} exists. This script is for a checkout without a build")
    if os.name == "nt":
        literal = lambda value: 'L"' + str(value).replace("\\", "\\\\").replace('"', '\\"') + '"'
        source = Path(__file__).with_name("windows_launcher.c")
        defines = [f"-DHOST={literal(host)}", f"-DLOAD={literal(load)}"]
        built = target.with_suffix(".exe")
        subprocess.run(["gcc", "-O1", *defines, str(source), "-o", str(built)], check=True)
        # Windows also starts a program without the ending, which is the name that the suites use.
        built.rename(target)
    else:
        command = " ".join(shlex.quote(value) for value in (str(host), "-unsigned", "-cmd", load))
        target.write_text(f'#!/bin/sh\nexec {command} "$@"\n')
        target.chmod(0o755)
    query = "SELECT version() AS duckdb, extension_version AS ai FROM duckdb_extensions() WHERE extension_name = 'ai'"
    subprocess.run([str(target), "-batch", "-c", query], env={**os.environ, "DUCKDB_AGENT_MODE": "0"}, check=True)


if __name__ == "__main__":
    sys.exit(main())
