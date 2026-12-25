#!/usr/bin/env python3
"""Queries of one database share the provider workers and the request slots: a long job does not hold up a short one."""

import argparse
import os
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from chat_smoke import ChatServer, Client

# The mock answers after 0.3 seconds.
ANSWER_SECONDS = 0.3
ASK = "SELECT ai_complete('{} ' || i{}) FROM range({}) t(i);"


class Database:
    """One database with a mock provider and any number of connections."""

    def __init__(self, library, settings=""):
        self.server = ChatServer()
        self.client = Client(library)
        for sql in ("LOAD ai", "SET allow_persistent_secrets = false", *filter(None, settings.split(";"))):
            self.client.run(sql)
        self.client.run(
            f"""CREATE SECRET s (TYPE duckdb_ai, AI_PROVIDER 'openai', MODEL 'm', API_KEY 'k',
            BASE_URL '{self.server.url}/slow/v1')"""
        )
        self.client.run("SET GLOBAL duckdb_ai_provider = 'openai'")

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.client.close()
        self.server.close()

    def connect(self, tenant=None):
        connection = self.client.connect()
        if tenant:
            self.client.run(f"SET duckdb_ai_tenant = '{tenant}'", connection)
        return connection

    def seconds(self, sql, connection):
        started = time.monotonic()
        self.client.run(sql, connection)
        return time.monotonic() - started

    def calls(self, text):
        """How many requests with this text the provider received."""
        return sum(text in str(call[2]) for call in list(self.server.calls))

    def wait_for_calls(self, text, count):
        deadline = time.monotonic() + 20
        while self.calls(text) < count:
            assert time.monotonic() < deadline, (text, self.calls(text))
            time.sleep(0.01)


def next_to_a_long_job(library):
    with Database(library) as db, ThreadPoolExecutor(8) as pool:
        job = pool.submit(db.seconds, ASK.format("job", "", 96), db.connect())
        db.wait_for_calls("job", 8)
        # 16 questions on 8 workers take 2 rounds, also while another query keeps its own workers busy.
        elapsed = db.seconds(ASK.format("short", "", 16), db.connect())
        assert not job.done() and elapsed < 4 * ANSWER_SECONDS, elapsed
        # The job keeps its own speed: 96 questions take 12 rounds.
        assert job.result() < 17 * ANSWER_SECONDS, job.result()
        assert 8 < db.server.peak <= 16, db.server.peak

        # One query does not get more workers because it runs on several connections of its own.
        db.server.peak = 0
        db.client.run("CREATE TABLE src AS SELECT i AS id, 'row ' || i AS body FROM range(64) t(i)")
        db.client.run("FROM ai_enrich('src', key := 'id', input := 'body', target := 'out', task := 'summarize')")
        assert db.calls("row") == 64 and db.server.peak == 8, (db.calls("row"), db.server.peak)


def with_request_slots(library):
    """All queries together stay within the limit, and they take turns at the free slots."""
    settings = "SET GLOBAL duckdb_ai_max_concurrent_requests = 4"
    with Database(library, settings) as db, ThreadPoolExecutor(8) as pool:
        jobs = [pool.submit(db.seconds, ASK.format(f"job {n}", "", 24), db.connect()) for n in range(3)]
        for n in range(3):
            db.wait_for_calls(f"job {n}", 2)
        # A single question waits for the next free slot, not for the requests that the jobs already queued.
        elapsed = db.seconds(ASK.format("short", "", 1), db.connect())
        assert elapsed < 3 * ANSWER_SECONDS, elapsed
        # Equal jobs end at about the same time instead of one after the other.
        seconds = [job.result() for job in jobs]
        assert min(seconds) > 0.7 * max(seconds), seconds
        assert db.server.peak == 4, db.server.peak


def with_tenants(library):
    settings = "SET GLOBAL duckdb_ai_tenant_max_concurrent_requests = 8"
    with Database(library, settings) as db, ThreadPoolExecutor(16) as pool:
        # 12 queries of one tenant could use all 64 workers to wait for the 8 slots of that tenant.
        jobs = [pool.submit(db.seconds, ASK.format("busy", "", 8), db.connect("busy")) for _ in range(12)]
        db.wait_for_calls("busy", 8)
        elapsed = db.seconds(ASK.format("quiet", "", 16), db.connect("quiet"))
        assert not all(job.done() for job in jobs) and elapsed < 4 * ANSWER_SECONDS, elapsed
        for job in jobs:
            job.result()
        assert db.server.peak <= 16, db.server.peak

        # Requests without max_concurrent_requests do not use up the slots of the requests that have it.
        job = pool.submit(db.seconds, ASK.format("open", "", 64), db.connect("busy"))
        db.wait_for_calls("open", 8)
        limited = ASK.format("limited", ", max_concurrent_requests := 2", 4)
        elapsed = db.seconds(limited, db.connect("quiet"))
        assert not job.done() and elapsed < 4 * ANSWER_SECONDS, elapsed
        job.result()

    # The limit of the tenant also raises the number of workers over the default of 8.
    settings = "SET GLOBAL duckdb_ai_tenant_max_concurrent_requests = 32"
    with Database(library, settings) as db:
        elapsed = db.seconds(ASK.format("wide", "", 32), db.connect("wide"))
        assert elapsed < 3 * ANSWER_SECONDS and db.server.peak > 16, (elapsed, db.server.peak)


def failures(library):
    """A failed or cancelled query leaves its workers and its place in the queue to the others."""
    settings = "SET GLOBAL duckdb_ai_max_concurrent_requests = 2"
    with Database(library, settings) as db, ThreadPoolExecutor(8) as pool:
        job = pool.submit(db.seconds, ASK.format("job", "", 16), db.connect())
        db.wait_for_calls("job", 2)
        late = [
            pool.submit(db.seconds, ASK.format("late", ", deadline_ms := 100, retry_count := 0", 8), db.connect())
            for _ in range(3)
        ]
        for query in late:
            assert "deadline_ms" in str(query.exception()), query
        assert db.seconds(ASK.format("next", "", 2), db.connect()) < 5 * ANSWER_SECONDS
        assert job.result() < 12 * ANSWER_SECONDS, job.result()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--library", type=Path, required=True)
    args = parser.parse_args()
    # The database reads its defaults from the environment of this process.
    for name in [name for name in os.environ if name.startswith("DUCKDB_AI_")]:
        del os.environ[name]
    for check in (next_to_a_long_job, with_request_slots, with_tenants, failures):
        check(args.library)
        print("ok", check.__name__)
    print("fair workers smoke passed")
