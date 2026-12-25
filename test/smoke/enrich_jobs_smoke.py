#!/usr/bin/env python3
"""ai_enrich with background := true: a job outlives its client, shows its progress and keeps every saved answer."""

import argparse
import ctypes
import os
import tempfile
import time
from pathlib import Path

from tenants_smoke import Database, fails

LIST = "FROM ai_enrich_jobs()"


def enrich(target, source="many", background=True, options=""):
    job = ", background := true" if background else ""
    return (
        f"FROM ai_enrich('{source}', key := 'id', input := 'body', target := '{target}', "
        f"task := 'summarize'{job}{options})"
    )


class Jobs(Database):
    def __init__(self, library, mode="ok", rows=40):
        super().__init__(library, mode)
        self.run(f"CREATE TABLE many AS SELECT i AS id, 'text ' || i AS body FROM range({rows}) t(i)")

    def wait(self, condition, seconds=20):
        end = time.monotonic() + seconds
        while not self.run(f"{LIST} WHERE {condition}"):
            assert time.monotonic() < end, f"no job where {condition}"
            time.sleep(0.02)

    def cancel(self, target, connection=None):
        self.run(f"SET VARIABLE job = (SELECT job_id {LIST} WHERE target LIKE '%{target}%')", connection)
        return self.run("FROM ai_enrich_cancel(getvariable('job'))", connection)

    def disconnect(self, connection):
        self.client.connections.remove(connection)
        self.client.db.duckdb_disconnect(ctypes.byref(connection))


def outlives_its_client(library):
    with Jobs(library, "slow") as db:
        client = db.connect()
        # The job has the settings, variables and search path of its client.
        db.run("CREATE SCHEMA team", client)
        db.run("USE team", client)
        db.run("SET VARIABLE prefix = 'Ticket: '", client)
        db.run("CREATE VIEW tickets AS SELECT id, getvariable('prefix') || body AS body FROM memory.main.many", client)
        started = time.monotonic()
        assert db.run(enrich("labels", "tickets"), client) == 1
        assert time.monotonic() - started < 1, "the statement waited for the calls"
        db.disconnect(client)
        db.wait("status = 'running' AND calls = 40 AND remaining = 40 AND finished_at IS NULL")
        db.wait("status = 'running' AND finished_calls BETWEEN 1 AND 39")
        db.wait(
            "status = 'done' AND finished_calls = 40 AND succeeded = 40 AND remaining = 0 AND finished_at > started_at"
        )
        db.holds("(SELECT count(value) FROM team.labels) = 40")
        assert all("Ticket: text" in str(call) for call in db.server.calls), db.server.calls[0]
        # A finished table needs no calls, and says so.
        db.run(enrich("team.labels", "team.tickets").replace("FROM", "SELECT status FROM", 1))
        db.wait("status = 'done' AND calls = 0 AND provider = 'openai' AND model IS NOT NULL")


def one_job_for_each_table(library):
    with Jobs(library, "slow") as db:
        db.run("CREATE SCHEMA team")
        db.run(enrich("labels"))
        for name in ("labels", "main.labels", "memory.main.LABELS"):
            with fails("is already writing to memory.main.labels"):
                db.run(enrich(name))
        db.run(enrich("team.labels"))
        # A statement waits for the job, and then finds nothing to do.
        db.run(enrich("labels", background=False))
        assert len(db.server.calls) <= 80, len(db.server.calls)
        db.wait("target LIKE '%team%' AND status = 'done'")
        assert len(db.server.calls) == 80, len(db.server.calls)
        assert db.run(LIST) == 2


def cancelled(library):
    with Jobs(library, "slow", rows=400) as db:
        db.run(enrich("labels"))
        db.wait("finished_calls > 0")
        started = time.monotonic()
        assert db.cancel("labels") == 1
        assert time.monotonic() - started < 3, "the cancel waited for all calls"
        calls = len(db.server.calls)
        db.holds(f"(SELECT status = 'cancelled' AND remaining = 400 - succeeded AND error IS NULL {LIST})")
        db.holds(f"(SELECT count(value) FROM labels) = (SELECT succeeded {LIST})")
        # A second cancel changes nothing.
        db.cancel("labels")
        db.holds(f"(SELECT status {LIST}) = 'cancelled'")
        assert len(db.server.calls) == calls, "a cancelled job sent more calls"
        # The next run continues.
        db.run("CREATE TABLE plan AS " + enrich("labels", background=False, options=", dry_run := true"))
        db.holds(f"(SELECT up_to_date FROM plan) = (SELECT succeeded {LIST})")
        with fails('There is no ai_enrich job "missing"'):
            db.run("CALL ai_enrich_cancel('missing')")


def errors(library):
    with Jobs(library, "401") as db:
        # What is wrong with the request belongs to the statement.
        for sql, message in (
            (enrich("labels", "missing"), "missing does not exist"),
            (enrich("labels", options=", dry_run := true"), "Remove background := true"),
            (enrich("labels", options=", provider := 'gemini'"), "requires an API key"),
        ):
            with fails(message):
                db.run(sql)
        db.run("BEGIN")
        with fails("outside a transaction"):
            db.run(enrich("labels"))
        db.run("ROLLBACK")
        assert db.run(LIST) == 0
        # What the provider answers belongs to the job.
        db.run(enrich("labels"))
        db.wait("status = 'failed' AND contains(error, 'HTTP 401')")


def closes(library):
    """The last connection ends the jobs, keeps their answers and leaves the database file in order."""
    with tempfile.TemporaryDirectory() as folder:
        with Jobs(library, "slow", rows=400) as db:
            db.run(f"ATTACH '{folder}/jobs.db' AS file")
            db.run(enrich("file.labels"))
            db.wait("finished_calls > 0")
            started = time.monotonic()
        assert time.monotonic() - started < 5, "the database closed too late"
        with Jobs(library) as db:
            db.run(f"ATTACH '{folder}/jobs.db' AS file")
            db.holds("(SELECT count(value) FROM file.labels) BETWEEN 1 AND 399")


def tenants(library):
    with Jobs(library, "slow", rows=400) as db:
        acme, other = db.connect("acme"), db.connect("other")
        db.run(enrich("acme_labels"), acme)
        db.run(enrich("other_labels"), other)
        db.run(enrich("labels"))
        for connection, count in ((acme, 1), (other, 1), (None, 3)):
            assert db.run(LIST, connection) == count
        db.holds(f"(SELECT tenant {LIST}) = 'acme'", acme)
        db.run(f"CREATE TABLE ids AS SELECT job_id {LIST} WHERE tenant = 'other'")
        db.run("SET VARIABLE job = (SELECT job_id FROM ids)", acme)
        with fails("There is no ai_enrich job"):
            db.run("FROM ai_enrich_cancel(getvariable('job'))", acme)
        db.wait("tenant = 'acme' AND finished_calls > 0")
        assert db.cancel("acme_labels", acme) == 1
        db.holds("(SELECT count(*) FROM ai_usage()) > 0", acme)
        db.holds("(SELECT list(DISTINCT tenant) FROM ai_usage()) = ['acme']", acme)
        for target in ("other_labels", '"labels"'):
            db.cancel(target)


def limit(library):
    with Jobs(library, "slow", rows=400) as db:
        db.run("SET GLOBAL duckdb_ai_max_concurrent_requests = 1")
        for number in range(64):
            db.run(enrich(f"labels_{number}"))
        with fails("64 background jobs are already running"):
            db.run(enrich("labels"))
        # Another tenant has its own limit.
        db.run(enrich("acme_labels"), db.connect("acme"))
        db.cancel("labels_63")
        db.run(enrich("labels"))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--library", type=Path, required=True)
    args = parser.parse_args()
    # The database reads its defaults from the environment of this process.
    for name in [name for name in os.environ if name.startswith("DUCKDB_AI_")]:
        del os.environ[name]
    for check in (outlives_its_client, one_job_for_each_table, cancelled, errors, closes, tenants, limit):
        started = time.monotonic()
        check(args.library)
        print(f"ok {check.__name__} ({time.monotonic() - started:.1f}s)", flush=True)
    print("enrich_jobs smoke passed")
