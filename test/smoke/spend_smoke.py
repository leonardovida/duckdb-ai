#!/usr/bin/env python3
"""Exercise shared reservations, retries and token reconciliation using a local mock."""

import argparse
import ctypes
import os
import subprocess
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from batch_cache_smoke import Mock

ROOT = Path(__file__).resolve().parents[2]


def run(duckdb):
    mock = Mock()
    env = {k: v for k, v in os.environ.items() if not k.startswith(("DUCKDB_AI_", "OPENAI_"))}
    env.update(OPENAI_BASE_URL=mock.url, OPENAI_API_KEY="mock", DUCKDB_AGENT_MODE="0")

    def query(sql):
        mock.requests.clear()
        shell = subprocess.run(
            [str(duckdb), "-init", os.devnull, "-batch", "-bail", "-csv", "-noheader"],
            env=env,
            input="SET duckdb_ai_provider='openai';" + sql,
            text=True,
            capture_output=True,
            timeout=30,
        )
        assert shell.returncode == 0, shell.stderr
        return shell.stdout.strip().splitlines()

    try:
        # The provider reports one token per input, even when the reservation estimate is larger.
        result = query(
            """
            SET duckdb_ai_budget_usd=1;
            SELECT count(ai_embed('longer text ' || i, model:='text-embedding-3-small', cache:=true)) FROM range(3) t(i);
            SELECT round(reported_usd*1e9), estimated_usd, in_flight FROM ai_budget();
            SET duckdb_ai_budget_usd=0;
            SELECT count(ai_embed('longer text ' || i, model:='text-embedding-3-small', cache:=true)) FROM range(3) t(i);
            SELECT ai_embed('miss',model:='text-embedding-3-small',return_result:=true).error LIKE '%budget_usd%';
            SELECT * FROM ai_clear_usage();
            RESET duckdb_ai_budget_usd;
            SET duckdb_ai_budget_usd=1;
            SELECT round(reported_usd*1e9), rejected FROM ai_budget();
        """
        )
        assert result == ["3", "60.0,0.0,0", "3", "true", "true", "60.0,1"], result
        assert len(mock.requests) == 1
        result = query(
            """
            SET duckdb_ai_budget_usd=1;
            SELECT ai_decide('ok',{a:'Yes?'},provider:='openai').a;
            SELECT round(reported_usd*1e6), in_flight FROM ai_budget();
            SET duckdb_ai_budget_usd=0.0000005;
            SELECT round(overrun_usd*1e7), remaining_usd FROM ai_budget();
            SELECT ai_complete('blocked',model:='unknown',input_token_price_per_million:=0,
                output_token_price_per_million:=0,return_result:=true).error LIKE '%priced model%';
        """
        )
        assert result == ["0.1", "1.0,0", "5.0,0.0", "true"], result
        assert len(mock.requests) == 1
        result = query(
            """
            SET duckdb_ai_budget_usd=1;
            SELECT ai_complete('outage',model:='gpt-6-luna',retry_count:=1,retry_backoff_ms:=0,on_error:='null') IS NULL;
            SELECT ai_complete('no usage',model:='gpt-6-luna');
            SELECT unconfirmed, estimated_usd > 0, in_flight, reserved_usd FROM ai_budget();
        """
        )
        assert result == ["true", "no usage", "3,true,0,0.0"], result
        assert len(mock.requests) == 3
    finally:
        mock.close()


def concurrent(library):
    mock = Mock()
    db = ctypes.CDLL(str(library.resolve()))
    ptr = ctypes.c_void_p
    db.duckdb_open.argtypes = [ctypes.c_char_p, ctypes.POINTER(ptr)]
    db.duckdb_connect.argtypes = [ptr, ctypes.POINTER(ptr)]
    db.duckdb_query.argtypes = [ptr, ctypes.c_char_p, ptr]
    db.duckdb_disconnect.argtypes = [ctypes.POINTER(ptr)]
    db.duckdb_close.argtypes = [ctypes.POINTER(ptr)]
    handle = ptr()
    connections = []

    def sql(index, statement):
        return db.duckdb_query(connections[index], statement.encode(), None)

    try:
        assert db.duckdb_open(None, ctypes.byref(handle)) == 0
        for _ in range(2):
            con = ptr()
            assert db.duckdb_connect(handle, ctypes.byref(con)) == 0
            connections.append(con)
        assert (
            sql(
                0,
                f"""LOAD ai; CREATE SECRET shared_key (TYPE duckdb_ai, AI_PROVIDER 'openai',
            MODEL 'text-embedding-3-small', BASE_URL '{mock.url}', API_KEY 'mock');
            SET duckdb_ai_budget_usd=0.00000004;""",
            )
            == 0
        )
        with ThreadPoolExecutor(max_workers=1) as pool:
            try:
                owner = pool.submit(sql, 0, "SELECT ai_embed('blocked',secret:='shared_key');")
                assert mock.arrived.wait(5)
                assert (
                    sql(1, "SELECT IF(in_flight=1 AND reserved_usd>0,1,error('not reserved')) FROM ai_budget();") == 0
                )
                assert sql(1, "SELECT ai_embed('x',secret:='shared_key');") != 0
                assert len(mock.requests) == 1
            finally:
                mock.release.set()
            assert owner.result(timeout=10) == 0
        assert sql(1, "SELECT ai_embed('x',secret:='shared_key');") == 0
        assert (
            sql(
                1,
                "SELECT IF(in_flight=0 AND rejected=1 AND remaining_usd=0,1,error('wrong balance')) FROM ai_budget();",
            )
            == 0
        )
        assert len(mock.requests) == 2
    finally:
        for con in connections:
            db.duckdb_disconnect(ctypes.byref(con))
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
        concurrent(args.library)
    print("Shared budget smoke passed")
