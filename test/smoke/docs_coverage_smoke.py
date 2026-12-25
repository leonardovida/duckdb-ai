#!/usr/bin/env python3
"""Check that every registered ai_* function and duckdb_ai_* setting is documented, and that every example binds."""

import argparse
import json
import os
import subprocess
import tempfile
from pathlib import Path

# Keep the DuckDB CLI on its default box output when a coding agent runs these tests.
os.environ["DUCKDB_AGENT_MODE"] = "0"

ROOT = Path(__file__).resolve().parents[2]
REFERENCE = ROOT / "docs/functions.md"
# The tables that the examples read.
TABLES = """
CREATE TABLE tickets(id INTEGER, body VARCHAR, message VARCHAR);
CREATE TABLE reviews(product VARCHAR, body VARCHAR, review VARCHAR);
CREATE TABLE docs(id INTEGER, title VARCHAR, body VARCHAR);
CREATE TABLE messages(conversation_id INTEGER, turn INTEGER, role VARCHAR, content VARCHAR);
CREATE TABLE sales(region VARCHAR, amount INTEGER);
CREATE TABLE answers(input VARCHAR, actual VARCHAR, expected VARCHAR);
CREATE TABLE outcomes(candidate VARCHAR, case_id INTEGER, trial INTEGER, passed BOOLEAN);
CREATE TABLE predictions(sample_id INTEGER, provider VARCHAR, model VARCHAR, batch_size INTEGER, actual BOOLEAN,
                         probability DOUBLE, cost_usd DOUBLE);
CREATE TABLE saved_classifier AS SELECT ai_build_classifier(review, ['positive', 'negative']) AS classifier FROM reviews;
CREATE TABLE triage(case_id INTEGER, input VARCHAR, expected VARCHAR);
CREATE TABLE evaluation AS FROM ai_eval('triage', models := ['ollama/llama3.2']);
"""


def execute(duckdb, sql, cwd=ROOT):
    result = subprocess.run(
        [str(duckdb), "-batch", "-bail", "-json", "-init", os.devnull],
        input="LOAD ai;" + sql,
        text=True,
        capture_output=True,
        timeout=60,
        cwd=cwd,
    )
    assert result.returncode == 0, result.stderr
    return result.stdout


def query(duckdb, sql):
    return [row["name"] for row in json.loads(execute(duckdb, sql) or "[]")]


def check_examples(duckdb):
    """Binds every example of duckdb_functions(). No provider is called."""
    examples = query(
        duckdb,
        "SELECT DISTINCT unnest(examples) AS name FROM duckdb_functions() WHERE starts_with(function_name, 'ai_') "
        "ORDER BY name;",
    )
    # The pragmas create the tables of the other examples. ai_query_data sends its request while it binds.
    script = TABLES + "".join(sql for sql in examples if sql.startswith("PRAGMA"))
    for sql in examples:
        if not sql.startswith("PRAGMA") and "ai_query_data(" not in sql:
            setup, _, statement = sql.rstrip(";").rpartition(";")
            script += f"{setup};\nEXPLAIN {statement};\n"
    with tempfile.TemporaryDirectory() as directory:
        (Path(directory) / "document.pdf").write_bytes(b"%PDF-1.7")
        (Path(directory) / "spans.jsonl").write_text("")
        execute(duckdb, script, directory)
    return len(examples)


def run(duckdb):
    reference = REFERENCE.read_text()
    functions = query(
        duckdb,
        "SELECT DISTINCT function_name AS name FROM duckdb_functions() "
        "WHERE starts_with(function_name, 'ai_') ORDER BY 1;",
    )
    settings = query(
        duckdb,
        "SELECT name FROM duckdb_settings() WHERE starts_with(name, 'duckdb_ai') ORDER BY 1;",
    )
    assert functions and settings, (functions, settings)
    missing = [
        f"function {name}" for name in functions if f"`{name}(" not in reference and f"`PRAGMA {name}`" not in reference
    ]
    missing += [f"setting {name}" for name in settings if f"`{name}`" not in reference]
    assert not missing, f"Not documented in {REFERENCE.relative_to(ROOT)}: " + ", ".join(missing)
    examples = check_examples(duckdb)
    print(f"Docs coverage smoke passed ({len(functions)} functions, {len(settings)} settings, {examples} examples)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    run(parser.parse_args().duckdb.resolve())
