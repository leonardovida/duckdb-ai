#!/usr/bin/env python3
"""ai_chat_start returns before the answer is there, and ai_chat_read gets the text in pieces with separate statements."""

import argparse
import contextlib
import ctypes
import os
import resource
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from chat_smoke import ANSWER, WORDS
from connection_reuse_smoke import allow_open_files
from tenants_smoke import Database, fails

FIRST = WORDS[0]


class Chats(Database):
    def start(self, options="", connection=None, variable="chat"):
        self.run(
            f"""CREATE OR REPLACE TABLE {variable} AS
                FROM ai_chat_start([{{role: 'user', content: 'Hi'}}], retry_count := 0{options})""",
            connection,
        )
        self.run(f"SET VARIABLE {variable} = (SELECT chat_id FROM {variable})", connection)

    def read(self, position, expected, connection=None, function="ai_chat_read", variable="chat"):
        """Reads once and compares the row."""
        options = f", position := {position}" if function == "ai_chat_read" else ""
        self.run(f"CREATE OR REPLACE TABLE got AS FROM {function}(getvariable('{variable}'){options})", connection)
        self.holds(f"(SELECT (text, position, finished) FROM got) = {expected}", connection)


def pieces(library):
    with Chats(library) as db:
        db.server.gate.clear()
        started = time.monotonic()
        db.start()
        db.read(0, f"('{FIRST}', 1, false)")
        assert db.server.active == 1, "the first text arrived after the answer was complete"
        assert time.monotonic() - started < 5
        db.holds("(SELECT (provider, model, error) FROM got) = ('openai', 'gpt-5.6-luna', NULL)")
        # The next read waits for more text.
        with ThreadPoolExecutor(1) as pool:
            reader = pool.submit(db.run, "FROM ai_chat_read(getvariable('chat'), position := 1)")
            time.sleep(0.5)
            assert not reader.done(), "a read without new text returned at once"
            db.server.gate.set()
            assert reader.result() == 1
        while not db.run("FROM ai_chat_read(getvariable('chat'), position := 1) WHERE finished"):
            pass
        db.read(0, f"('{ANSWER}', 4, true)")
        db.read(2, f"('{WORDS[2]}{WORDS[3]}', 4, true)")
        db.read(4, "('', 4, true)")
        db.holds("(SELECT count(*) FROM ai_usage() WHERE function_name = 'ai_chat_start' AND http_status = 200) = 1")
        with fails("has no position 5 yet"):
            db.run("FROM ai_chat_read(getvariable('chat'), position := 5)")
        with fails("position must be 0"):
            db.run("FROM ai_chat_read(getvariable('chat'), position := -1)")
        for function in ("ai_chat_read", "ai_chat_cancel"):
            with fails(f"{function}: there is no answer with this chat_id"):
                db.run(f"FROM {function}('missing')")

        # Prepared statements take the ID and the position as parameters.
        db.run(
            "PREPARE next AS SELECT 1 FROM ai_chat_read($chat, position := $position) WHERE finished AND text = 'today.'"
        )
        assert db.run("EXECUTE next(chat := getvariable('chat'), position := 3)") == 1


def many_readers(library):
    """Readers that wait do not take the threads of other queries."""
    with Chats(library) as db, ThreadPoolExecutor(16) as pool:
        db.run("SET threads = 2")
        db.server.gate.clear()
        clients = [db.connect() for _ in range(16)]
        for number, client in enumerate(clients):
            db.start(connection=client, variable=f"chat_{number}")
        read = "FROM ai_chat_read(getvariable('chat_{}'), position := {})"
        for number, client in enumerate(clients):
            db.run(read.format(number, 0), client)
        waiting = [pool.submit(db.run, read.format(*job), client) for job, client in zip(enumerate([1] * 16), clients)]
        time.sleep(0.3)
        started = time.monotonic()
        db.run("SELECT sum(i) FROM range(1000000) t(i)")
        assert time.monotonic() - started < 2, "a query waited for the readers"
        assert not any(reader.done() for reader in waiting)
        db.server.gate.set()
        assert all(reader.result() == 1 for reader in waiting)


def time_limit(library):
    """A read without new text returns before max_execution_time stops it, so that the client can go on."""
    with Chats(library) as db, ThreadPoolExecutor(3) as pool:
        db.server.gate.clear()
        db.start()
        db.read(0, f"('{FIRST}', 1, false)")

        def read(seconds):
            client = db.connect()
            db.run("SET VARIABLE chat = (SELECT chat_id FROM chat)", client)
            db.run(f"SET max_execution_time = {seconds * 1000}", client)
            started = time.monotonic()
            rows = "ai_chat_read(getvariable('chat'), position := 1)"
            db.holds(f"(SELECT (text, position, finished) FROM {rows}) = ('', 1, false)", client)
            return time.monotonic() - started

        limits = [3, 1, 2]
        for seconds, took in zip(limits, pool.map(read, limits)):
            assert 0.3 * seconds < took < seconds, (seconds, took)
        db.server.gate.set()


def cancelled(library):
    with Chats(library) as db:
        db.server.gate.clear()
        db.start()
        db.read(0, f"('{FIRST}', 1, false)")
        other = db.connect()
        db.run("SET VARIABLE chat = (SELECT chat_id FROM chat)", other)
        with ThreadPoolExecutor(1) as pool:
            reader = pool.submit(db.run, "FROM ai_chat_read(getvariable('chat'), position := 1) WHERE finished", other)
            time.sleep(0.2)
            started = time.monotonic()
            db.read(0, f"('{FIRST}', 1, true)", function="ai_chat_cancel")
            assert time.monotonic() - started < 5, "the cancel waited for the answer"
            assert reader.result() == 1, "the reader did not see the end"
        db.read(1, "('', 1, true)")
        db.read(0, f"('{FIRST}', 1, true)", function="ai_chat_cancel")
        # The provider notices when it writes the next words, unless it writes them all at once.
        db.server.pause = 0.2
        db.server.gate.set()
        assert db.server.disconnected.wait(5), "the request went on"


def file_limit(library):
    """A process that can open no more files says so, and does not blame the server."""
    limits = resource.getrlimit(resource.RLIMIT_NOFILE)
    held = []
    with Chats(library) as db, ThreadPoolExecutor(1) as pool:
        resource.setrlimit(resource.RLIMIT_NOFILE, (128, limits[1]))
        try:
            with contextlib.suppress(OSError):
                while True:
                    held.append(os.open(os.devnull, os.O_RDONLY))
            with fails("too many open files"):
                db.run("SELECT ai_complete('Hi', retry_count := 0)")
            db.start()
            with fails('for example with "ulimit -n 4096"'):
                db.run("FROM ai_chat_read(getvariable('chat'))")
            # A retry can find a free one.
            answer = pool.submit(db.run, "SELECT ai_complete('Hi')")
            time.sleep(0.3)
            assert not answer.done(), "the call was not tried again"
        finally:
            for file in held:
                os.close(file)
            resource.setrlimit(resource.RLIMIT_NOFILE, limits)
        assert answer.result() == 1


def many_files(library):
    """A request also works in a process with 1,100 open files. Apple's libcurl cannot do that, and says so."""
    question = "SELECT ai_complete('Hi', retry_count := 0)"
    with Chats(library) as db:
        held = [os.open(os.devnull, os.O_RDONLY) for _ in range(1100)]
        try:
            db.run(question)
        except AssertionError as error:
            assert "too many open files" in str(error) and "use a build with libcurl 8.11 or later" in str(error), error
        finally:
            for file in held:
                os.close(file)
        db.run(question)


def errors(library):
    conversation = "[{role: 'user', content: 'Hi'}]"
    with Chats(library, "cut") as db:
        # What is wrong with the request is an error of ai_chat_start.
        for arguments, message in (
            (f"{conversation}, secret_name := 'missing'", "missing"),
            ("[{role: 'robot', content: 'Hi'}]", 'has the role "robot"'),
            ("[{text: 'Hi'}]", "ai_chat_start expects a list of messages"),
            ("NULL", "needs a conversation"),
        ):
            with fails(message):
                db.run(f"FROM ai_chat_start({arguments})")
        assert not db.server.calls, db.server.calls
        # What goes wrong later is an error of ai_chat_read.
        db.start(", provider := 'gemini'")
        with fails("requires an API key"):
            db.run("FROM ai_chat_read(getvariable('chat'))")
        # The text before an error is not lost.
        db.start()
        db.read(0, f"('{FIRST}', 1, false)")
        for _ in range(2):
            with fails("partial file"):
                db.run("FROM ai_chat_read(getvariable('chat'), position := 1)")
        # Cancelling an answer that already failed does not hide the error.
        db.read(0, f"('{FIRST}', 1, true)", function="ai_chat_cancel")
        with fails("partial file"):
            db.run("FROM ai_chat_read(getvariable('chat'), position := 1)")
        db.start(", on_error := 'capture'")
        while not db.run("FROM ai_chat_read(getvariable('chat')) WHERE finished"):
            pass
        db.run("CREATE OR REPLACE TABLE got AS FROM ai_chat_read(getvariable('chat'))")
        db.holds(f"(SELECT text = '{FIRST}' AND contains(error, 'partial file') FROM got)")


def closes(library):
    """An open answer does not keep the database open."""
    with Chats(library, "stall") as db:
        db.start()
        time.sleep(0.2)
        started = time.monotonic()
    assert time.monotonic() - started < 5, "the database waited for the answer"


def outlives_its_client(library):
    with Chats(library) as db:
        db.server.gate.clear()
        client = db.connect()
        db.start(connection=client)
        db.client.connections.remove(client)
        db.client.db.duckdb_disconnect(ctypes.byref(client))
        db.server.gate.set()
        db.run("SET VARIABLE chat = (SELECT chat_id FROM chat)")
        while not db.run("FROM ai_chat_read(getvariable('chat')) WHERE finished"):
            pass
        db.read(0, f"('{ANSWER}', 4, true)")


def tenants(library):
    with Chats(library) as db:
        acme, other = db.connect("acme"), db.connect("other")
        with fails('belongs to the tenant "acme"'):
            db.start(", tenant := 'other'", acme)
        db.start(connection=acme)
        db.run("SET VARIABLE chat = (SELECT chat_id FROM chat)", other)
        db.run("SET VARIABLE chat = (SELECT chat_id FROM chat)")
        for function in ("ai_chat_read", "ai_chat_cancel"):
            with fails("there is no answer"):
                db.run(f"FROM {function}(getvariable('chat'))", other)
        while not db.run("FROM ai_chat_read(getvariable('chat')) WHERE finished", acme):
            pass
        assert db.run("FROM ai_chat_read(getvariable('chat'))") == 1
        db.holds("(SELECT list(tenant) FROM ai_usage()) = ['acme']")


def limit(library):
    """One tenant that opens too many answers does not keep others from starting one."""
    with Chats(library) as db:
        db.server.gate.clear()
        # An answer that waits for its turn counts too, and needs no open files.
        db.run("SET GLOBAL duckdb_ai_max_concurrent_requests = 8")
        acme = db.connect("acme")
        for _ in range(256):
            db.start(connection=acme)
        with fails("ai_chat_start: 256 answers are already being written"):
            db.start(connection=acme)
        db.start(variable="mine")
        db.run("CALL ai_chat_cancel(getvariable('chat'))", acme)
        db.start(connection=acme)
        db.server.gate.set()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--library", type=Path, required=True)
    args = parser.parse_args()
    # The database reads its defaults from the environment of this process.
    for name in [name for name in os.environ if name.startswith("DUCKDB_AI_")]:
        del os.environ[name]
    allow_open_files(4096)
    checks = (
        pieces,
        many_readers,
        time_limit,
        cancelled,
        file_limit,
        many_files,
        errors,
        closes,
        outlives_its_client,
        tenants,
    )
    for check in (*checks, limit):
        started = time.monotonic()
        check(args.library)
        print(f"ok {check.__name__} ({time.monotonic() - started:.1f}s)", flush=True)
    print("chat_reads smoke passed")
