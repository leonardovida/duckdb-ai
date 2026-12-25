"""Runs a built extension file in the official DuckDB CLI, for `run_all.py --extension`."""

import os
import shlex
import subprocess
from importlib.util import find_spec
from pathlib import Path


def install(target, extension):
    """Write a launcher to target that starts the CLI of `pip install duckdb-cli` and loads the extension."""
    package = find_spec("duckdb_cli")
    if not package:
        raise SystemExit("install the official CLI of the same DuckDB version first: pip install duckdb-cli==...")
    # The package's own launcher does not pass signals on to the CLI.
    host = Path(package.origin).with_name("duckdb.exe" if os.name == "nt" else "duckdb")
    load = "LOAD '" + extension.resolve(strict=True).as_posix().replace("'", "''") + "';"
    if target.exists() and target.stat().st_size > 1_000_000:
        raise SystemExit(f"{target} is a local build, which --extension would replace. Use a checkout without one")
    target.parent.mkdir(parents=True, exist_ok=True)
    if os.name == "nt":
        source = Path(__file__).with_name("windows_launcher.c")
        built = target.with_suffix(".exe")
        defines = [f"-DHOST={c_string(host)}", f"-DLOAD={c_string(load)}"]
        subprocess.run(["gcc", "-O1", *defines, str(source), "-o", str(built)], check=True)
        # The suites start the CLI without the ending, which Windows accepts.
        built.replace(target)
    else:
        command = " ".join(shlex.quote(value) for value in (str(host), "-unsigned", "-cmd", load))
        target.write_text(f'#!/bin/sh\nexec {command} "$@"\n')
        target.chmod(0o755)
    query = "SELECT version() AS duckdb, extension_version AS ai FROM duckdb_extensions() WHERE extension_name = 'ai'"
    subprocess.run([str(target), "-batch", "-c", query], env={**os.environ, "DUCKDB_AGENT_MODE": "0"}, check=True)


def c_string(value):
    return 'L"' + str(value).replace("\\", "\\\\").replace('"', '\\"') + '"'
