#!/usr/bin/env python3
"""log_tags attributes usage in ai_usage(), per call, per connection and from the environment."""

import argparse
import ctypes
import os
import subprocess
from pathlib import Path

from batch_cache_smoke import Mock

ROOT = Path(__file__).resolve().parents[2]


def run(duckdb):
    mock = Mock()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_"))}
    env.update(OPENAI_BASE_URL=mock.url, OPENAI_API_KEY="mock", DUCKDB_AGENT_MODE="0")

    def query(sql, **extra):
        shell = subprocess.run(
            [str(duckdb), "-init", os.devnull, "-batch", "-bail", "-csv", "-noheader", "-nullvalue", "NULL"],
            env={**env, **extra},
            input="SET duckdb_ai_provider='openai';" + sql,
            text=True,
            capture_output=True,
            timeout=30,
            check=False,
        )
        assert shell.returncode == 0, shell.stderr
        return shell.stdout.strip().splitlines()

    try:
        result = query(
            """
            CREATE TEMP TABLE r AS SELECT ai_complete('a', log_tags := 'customer=1') x;
            SET duckdb_ai_log_tags = 'customer=2';
            CREATE TEMP TABLE e AS SELECT ai_embed('t' || i) v FROM range(3) t(i);
            CREATE TEMP TABLE f AS SELECT ai_complete('a', base_url := 'http://127.0.0.1:1', on_error := 'null') x;
            RESET duckdb_ai_log_tags;
            CREATE TEMP TABLE n AS SELECT ai_complete('b') x;
            SELECT coalesce(tags, 'none') t, count(*), count(*) FILTER (status = 'error')
            FROM ai_usage() GROUP BY ALL ORDER BY t;
            SELECT count(ai_count_tokens('local')) FROM range(1);
            SELECT tags FROM ai_usage() WHERE provider = 'local' LIMIT 1;
            """
        )
        assert result[:3] == ["customer=1,1,0", "customer=2,4,1", "none,1,0"], result
        # A reused reply is attributed to the caller that asked for it, not to the one that paid.
        result = query(
            """
            SET duckdb_ai_cache = true;
            CREATE TEMP TABLE a AS SELECT ai_complete('same', log_tags := 'customer=1') x;
            CREATE TEMP TABLE b AS SELECT ai_complete('same', log_tags := 'customer=2') x;
            SELECT tags, cache_hit FROM ai_usage() ORDER BY event_id;
            """
        )
        assert result == ["customer=1,false", "customer=2,true"], result
        # Windows has its own encoding for environment variables.
        result = query(
            "CREATE TEMP TABLE a AS SELECT ai_complete('x') x;"
            "SELECT tags = 'team=M' || chr(252) || 'ller ' || chr(26481) FROM ai_usage();",
            DUCKDB_AI_LOG_TAGS="team=M\u00fcller \u6771",
        )
        assert result == ["true"], result
        columns = query("SELECT column_name FROM (DESCRIBE FROM ai_usage());")
        assert columns[-2:] == ["tags", "tenant"], "saved SELECT * snapshots rely on new columns being last"
    finally:
        mock.close()


def connections(library):
    """Two connections of one database, as in a connection pool, keep their own tags."""
    mock = Mock()
    db = ctypes.CDLL(str(library.resolve()))
    ptr = ctypes.c_void_p
    db.duckdb_open.argtypes = [ctypes.c_char_p, ctypes.POINTER(ptr)]
    db.duckdb_connect.argtypes = [ptr, ctypes.POINTER(ptr)]
    db.duckdb_query.argtypes = [ptr, ctypes.c_char_p, ptr]
    db.duckdb_disconnect.argtypes = [ctypes.POINTER(ptr)]
    db.duckdb_close.argtypes = [ctypes.POINTER(ptr)]
    handle, first, second = ptr(), ptr(), ptr()
    try:
        assert db.duckdb_open(None, ctypes.byref(handle)) == 0
        for connection in (first, second):
            assert db.duckdb_connect(handle, ctypes.byref(connection)) == 0

        def sql(connection, statement):
            assert db.duckdb_query(connection, statement.encode(), None) == 0, statement

        sql(
            first,
            f"""LOAD ai; CREATE SECRET k (TYPE duckdb_ai, AI_PROVIDER 'openai', MODEL 'text-embedding-3-small',
            BASE_URL '{mock.url}', API_KEY 'mock');""",
        )
        sql(first, "SET SESSION duckdb_ai_log_tags = 'customer=1';")
        sql(second, "SET SESSION duckdb_ai_log_tags = 'customer=2';")
        sql(first, "SELECT ai_embed('x', secret := 'k');")
        sql(second, "SELECT ai_embed('y', secret := 'k');")
        sql(
            first,
            "SELECT IF(list(tags ORDER BY event_id) = ['customer=1', 'customer=2'], 1, error('mixed tags')) "
            "FROM ai_usage();",
        )
    finally:
        for connection in (first, second):
            if connection:
                db.duckdb_disconnect(ctypes.byref(connection))
        if handle:
            db.duckdb_close(ctypes.byref(handle))
        mock.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--duckdb", type=Path, default=ROOT / "build/release/duckdb")
    parser.add_argument("--library", type=Path)
    args = parser.parse_args()
    run(args.duckdb)
    if args.library:
        connections(args.library)
    print("usage tags smoke passed")
