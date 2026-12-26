"""Runs the real programs against a temporary PostgreSQL cluster and a fake Telegram.

Usage: python3 tests/integration.py <bot> <PostgreSQL bin directory> <importer>
"""

import json
import os
import shutil
import signal
import socket
import sqlite3
import subprocess
import sys
import tempfile
import time
import zlib
from concurrent.futures import ThreadPoolExecutor, as_completed

from mock_server import Mock

BOT, PG_BIN, IMPORTER = sys.argv[1:4]
TOKEN = "123:SECRET-token"


class Postgres:
    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix="r2t-", dir="/tmp")  # short path for the socket
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        self.ctl("initdb", "-A", "trust", "-U", "bot", "-E", "UTF8", "--no-sync", tool=True)
        self.start()

    def ctl(self, *args, tool=False):
        command = [os.path.join(PG_BIN, args[0] if tool else "pg_ctl"), "-D", self.dir + "/data"]
        subprocess.run(
            command + list(args[1:] if tool else args),
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

    def start(self):
        self.ctl(
            "-w",
            "-l",
            self.dir + "/log",
            "-o",
            "-p %d -k %s -c listen_addresses=127.0.0.1 -c fsync=off" % (self.port, self.dir),
            "start",
        )

    def stop(self):
        self.ctl("-w", "-m", "immediate", "stop")

    def sql(self, statement, db="postgres"):
        return subprocess.run(
            [
                os.path.join(PG_BIN, "psql"),
                "-h",
                self.dir,
                "-p",
                str(self.port),
                "-U",
                "bot",
                "-d",
                db,
                "-Atqc",
                statement,
            ],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.strip()

    def destroy(self):
        try:
            self.stop()
        finally:
            shutil.rmtree(self.dir, ignore_errors=True)


class Bot:
    def __init__(self, mock, database, **env):
        self.log = tempfile.TemporaryFile("w+")
        full = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
        full.update(
            TELEGRAM_BOT_TOKEN=TOKEN,
            TELEGRAM_CHAT_ID="@news",
            POLL_INTERVAL="1",
            MESSAGE_TEMPLATE="{title}\\n{link}",
            DATABASE_URL=database,
            FEED_URL="http://127.0.0.1:%d/rss" % mock.port,
            TELEGRAM_API_URL="http://127.0.0.1:%d/" % mock.port,
        )
        full.update(env)
        self.process = subprocess.Popen([BOT], env=full, stderr=self.log)

    def output(self):
        self.log.seek(0)
        return self.log.read()

    def stop(self):
        started = time.monotonic()
        self.process.send_signal(signal.SIGTERM)
        code = self.process.wait(timeout=10)
        return code, time.monotonic() - started


def wait_for(condition, what, timeout=25):
    deadline = time.monotonic() + timeout
    while not condition():
        assert time.monotonic() < deadline, "timed out waiting for: " + what
        time.sleep(0.05)


def settle(mock, polls=2):
    """Waits until the feed has been polled a few more times."""
    target = len(mock.feed_status) + polls
    wait_for(lambda: len(mock.feed_status) >= target, "feed polls")


class Scenario:
    def __init__(self, postgres, name):
        self.postgres, self.bots, self.mock = postgres, [], Mock()
        self.mock.start()
        postgres.sql("CREATE DATABASE " + name)
        self.name = name
        self.database = "postgresql://bot@127.0.0.1:%d/%s" % (postgres.port, name)

    def bot(self, **env):
        self.bots.append(Bot(self.mock, self.database, **env))
        return self.bots[-1]

    def ready_bot(self, **env):
        bot = self.bot(**env)
        wait_for(lambda: 304 in self.mock.feed_status, "first complete cycle")
        return bot

    def stop_all(self):
        for bot in self.bots:
            if bot.process.poll() is None:
                code, seconds = bot.stop()
                assert code == 0, "exit code %d" % code
                assert seconds < 3, "took %.1f s to stop" % seconds
        self.bots = []


def first_run_is_silent_then_new_items_once(s):
    s.mock.add("a", "b", "c")
    s.ready_bot()
    assert s.mock.titles() == []
    s.mock.add("d", "e")
    wait_for(lambda: len(s.mock.sent) == 2, "two messages")
    assert s.mock.titles() == ["d", "e"], s.mock.titles()
    assert s.mock.attempts[1][0] - s.mock.attempts[0][0] >= 2.9, "messages sent too fast"
    settle(s.mock)
    s.stop_all()
    s.mock.add("f")
    s.bot()
    wait_for(lambda: len(s.mock.sent) == 3, "the item added while stopped")
    settle(s.mock, 3)
    assert s.mock.titles() == ["d", "e", "f"], s.mock.titles()


def initial_posts(s):
    s.mock.add("a", "b", "c", "d")
    s.bot(INITIAL_POSTS="2")
    wait_for(lambda: len(s.mock.sent) == 2, "two messages")
    settle(s.mock, 3)
    assert s.mock.titles() == ["c", "d"], s.mock.titles()


def initial_posts_with_a_repeated_item(s):
    s.mock.add("a", "b", "a")
    s.bot(INITIAL_POSTS="1")
    wait_for(lambda: s.mock.sent, "a message")
    settle(s.mock, 3)
    assert s.mock.titles() == ["a"], s.mock.titles()


def message_fields(s):
    s.mock.add("a & <b>")
    s.bot(
        INITIAL_POSTS="1",
        MESSAGE_TEMPLATE="<b>{title}</b>\\n{description}\\n{feed}",
        DISABLE_PREVIEW="true",
        DISABLE_NOTIFICATION="1",
        TELEGRAM_THREAD_ID="7",
    )
    wait_for(lambda: s.mock.sent, "a message")
    assert s.mock.sent[0] == {
        "chat_id": "@news",
        "parse_mode": "HTML",
        "message_thread_id": "7",
        "text": "<b>a &amp;</b>\n\nMock",
        "disable_notification": "true",
        "link_preview_options": '{"is_disabled":true}',
    }, s.mock.sent[0]


def rate_limit(s):
    s.ready_bot()
    s.mock.replies = [
        (429, {"ok": False, "description": "Too Many Requests", "parameters": {"retry_after": 2}})
    ]
    s.mock.add("a")
    wait_for(lambda: s.mock.sent, "a message")
    assert s.mock.attempts[1][0] - s.mock.attempts[0][0] >= 1.9
    settle(s.mock, 3)
    assert s.mock.titles() == ["a"]


def bad_html_falls_back_to_plain_text(s):
    s.ready_bot()
    s.mock.replies = [(400, {"ok": False, "description": "Bad Request: can't parse entities"})]
    s.mock.add("a & b")
    wait_for(lambda: s.mock.sent, "a message")
    assert s.mock.sent[0]["text"] == "a & b\n\nhttps://example.com/1", s.mock.sent[0]
    assert "parse_mode" not in s.mock.sent[0]


def long_message_keeps_the_template(s):
    s.mock.description = "\U0001f600 & " * 1000
    s.mock.add("a")
    bot = s.bot(
        INITIAL_POSTS="1", DESCRIPTION_MAX_LENGTH="3000", MESSAGE_TEMPLATE="{description}" * 2
    )
    wait_for(lambda: s.mock.sent, "a message")
    message = s.mock.sent[0]
    assert message.get("parse_mode") == "HTML"
    length = len(message["text"].replace("&amp;", "&").encode("utf-16-le")) // 2
    assert 1000 < length <= 4096, length
    assert "ERROR" not in bot.output(), bot.output()


def unsendable_item_does_not_block_the_others(s):
    bot = s.ready_bot()
    refusal = (400, {"ok": False, "description": "Bad Request: message text is empty"})
    s.mock.replies = [refusal, refusal]
    s.mock.add("invisible", "a")
    wait_for(lambda: s.mock.sent, "a message")
    settle(s.mock, 3)
    assert s.mock.titles() == ["a"], s.mock.titles()
    assert len(s.mock.attempts) == 3, "tried again"
    assert "Skipped an item" in bot.output(), bot.output()


def message_in_flight_is_recorded_when_stopping(s):
    s.ready_bot()
    s.mock.send_delay = 0.5
    s.mock.add("a")
    wait_for(lambda: s.mock.sent, "a message")
    s.stop_all()  # before Telegram replies
    s.bot()
    settle(s.mock, 3)
    assert s.mock.titles() == ["a"], s.mock.titles()


def stops_quickly_if_telegram_does_not_reply(s):
    s.ready_bot()
    s.mock.send_delay = 8
    s.mock.add("a")
    wait_for(lambda: s.mock.sent, "a message")
    s.stop_all()  # checks the time and the exit code


def failures_lose_nothing(s):
    s.ready_bot()
    # First item accepted, second refused: the cycle stops and later resumes.
    s.mock.replies = [
        (200, {"ok": True}),
        (502, {"ok": False}),
        (403, {"ok": False, "description": "Forbidden: bot was kicked"}),
    ]
    s.mock.add("a", "b", "c")
    wait_for(lambda: len(s.mock.sent) == 3, "three messages", 40)
    settle(s.mock, 3)
    assert s.mock.titles() == ["a", "b", "c"], s.mock.titles()
    assert len(s.mock.attempts) == 5


def second_copy_stands_by(s):
    first = s.ready_bot()
    second = s.bot()
    wait_for(lambda: "standing by" in second.output(), "standby message")
    s.mock.add("a")
    wait_for(lambda: s.mock.sent, "a message")
    settle(s.mock, 4)
    assert s.mock.titles() == ["a"], s.mock.titles()
    first.stop()
    s.mock.add("b")
    wait_for(lambda: len(s.mock.sent) == 2, "takeover")
    settle(s.mock, 3)
    assert s.mock.titles() == ["a", "b"], s.mock.titles()


def concurrent_first_start(s):
    s.mock.add("a")
    chats = ["@chat%d" % i for i in range(6)]
    for chat in chats:
        s.bot(TELEGRAM_CHAT_ID=chat, INITIAL_POSTS="1")
    wait_for(lambda: len(s.mock.sent) == 6, "one message per chat")
    assert sorted(m["chat_id"] for m in s.mock.sent) == chats
    for bot in s.bots:
        assert "ERROR" not in bot.output(), bot.output()


def database_outage(s):
    bot = s.ready_bot()
    s.postgres.stop()
    try:
        s.mock.add("a")
        wait_for(lambda: "Trying the database again" in bot.output(), "a retry")
        assert s.mock.sent == []
    finally:
        s.postgres.start()
    wait_for(lambda: s.mock.sent, "a message")
    settle(s.mock, 3)
    assert s.mock.titles() == ["a"], s.mock.titles()


def failed_write_is_retried_before_sending_more(s):
    bot = s.ready_bot()
    # The first write after a send fails, on a connection that is healthy.
    s.postgres.sql(
        "CREATE SEQUENCE tries; CREATE FUNCTION fail() RETURNS trigger LANGUAGE plpgsql AS "
        "$$BEGIN IF nextval('tries') = 1 THEN RAISE 'disk full'; END IF; RETURN NEW; END$$;"
        "CREATE TRIGGER t BEFORE INSERT ON rss2telegram.items FOR EACH ROW EXECUTE FUNCTION fail()",
        s.name,
    )
    s.mock.add("a", "b")
    wait_for(lambda: len(s.mock.sent) >= 2, "two messages")
    settle(s.mock, 3)
    assert "disk full" in bot.output()
    assert s.mock.titles() == ["a", "b"], s.mock.titles()


def retention(s):
    s.mock.add("listed")
    s.ready_bot(RETENTION_DAYS="30")
    s.postgres.sql(
        "INSERT INTO rss2telegram.items SELECT id, 'gone' FROM rss2telegram.feeds;"
        "UPDATE rss2telegram.items SET last_seen_at = now() - interval '40 days'",
        s.name,
    )
    s.mock.add("a")
    wait_for(lambda: s.mock.sent, "a message")
    settle(s.mock, 3)
    assert s.mock.titles() == ["a"], s.mock.titles()
    rows = s.postgres.sql(
        "SELECT count(*), min(last_seen_at) > now() - interval '1 hour' FROM rss2telegram.items",
        s.name,
    )
    assert rows == "2|t", rows


def stops_quickly_while_waiting(s):
    bot = s.ready_bot()
    s.mock.replies = [(429, {"ok": False, "parameters": {"retry_after": 600}})]
    s.mock.add("a")
    wait_for(lambda: "Rate limited" in bot.output(), "rate limiting")
    s.stop_all()  # checks the time and the exit code


def absurd_rate_limit_is_capped(s):
    bot = s.ready_bot()
    s.mock.replies = [(429, {"ok": False, "parameters": {"retry_after": 10**20}})]
    s.mock.add("a")
    wait_for(lambda: "Rate limited" in bot.output(), "rate limiting")
    time.sleep(1)
    assert len(s.mock.attempts) == 1, "did not wait"
    assert "waiting 86400 s" in bot.output(), bot.output()


def oversized_feed_is_refused(s):
    bot = s.ready_bot()
    s.mock.add("x" * (17 * 1024 * 1024))
    wait_for(lambda: "Response larger than 16 MB" in bot.output(), "the size limit")
    with s.mock.lock:
        s.mock.items.clear()
    s.mock.add("a")
    wait_for(lambda: s.mock.sent, "a message")
    assert s.mock.titles() == ["a"], "published the oversized item"


def wrong_token_exits(s):
    s.mock.chat_reply = (401, {"ok": False, "error_code": 401, "description": "Unauthorized"})
    bot = s.bot()
    assert bot.process.wait(timeout=10) == 1
    assert "Telegram replied 401: Unauthorized" in bot.output(), bot.output()


def secrets_stay_out_of_the_log(s):
    bot = s.bot(DATABASE_URL="postgres//bot:hunter2@h/d")
    assert bot.process.wait(timeout=10) == 1
    unescaped = s.bot(DATABASE_URL="postgresql://bot:x@hunter2@127.0.0.1:1/d")
    assert unescaped.process.wait(timeout=10) == 1
    unreachable = s.bot(
        DATABASE_URL="postgresql://bot:hunter2@127.0.0.1:1/d", TELEGRAM_API_URL="http://127.0.0.1:1"
    )
    wait_for(lambda: "Trying the database again" in unreachable.output(), "a retry")
    for log in (bot.output(), unescaped.output(), unreachable.output()):
        assert "hunter2" not in log and "SECRET" not in log, log


class RSStT:
    """The parts of an RSS-to-Telegram-Bot database that the importer reads."""

    def __init__(self):
        self.dir = tempfile.mkdtemp(prefix="r2t-rsstt ?#%")  # characters special in URIs
        self.path = os.path.join(self.dir, "db.sqlite3")
        self.db = sqlite3.connect(self.path)
        self.db.executescript(
            "PRAGMA journal_mode = WAL;"
            "CREATE TABLE feed (id INTEGER PRIMARY KEY, link TEXT, title TEXT, entry_hashes TEXT);"
            "CREATE TABLE user (id INTEGER PRIMARY KEY, interval INT, notify INT, link_preview INT);"
            "CREATE TABLE sub (id INTEGER PRIMARY KEY, state INT, user_id INT, feed_id INT,"
            " interval INT, notify INT, link_preview INT);"
            "CREATE TABLE option (key TEXT, value TEXT);"
        )

    def add(self, table, *values):
        marks = ",".join("?" * len(values))
        self.db.execute("INSERT INTO %s VALUES (%s)" % (table, marks), values)

    def feed(self, number, url, titles):
        hashes = [hex(zlib.crc32(t.encode()))[2:] for t in titles]  # as RSStT computes them
        self.add("feed", number, url, "Feed %d" % number, json.dumps(hashes) if hashes else None)

    def sub(self, chat, feed, state=1, interval=None, notify=-100, preview=-100):
        self.add("sub", None, state, chat, feed, interval, notify, preview)

    def close(self):
        self.db.commit()
        self.db.close()  # also empties the write-ahead log

    def run(self, s):
        """Runs the importer on a read-only folder, like the documented command."""
        os.chmod(self.dir, 0o500)
        try:
            env = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
            env["DATABASE_URL"] = s.database.replace("bot@", "bot:hunter2@")
            result = subprocess.run(
                [IMPORTER, self.path], env=env, capture_output=True, text=True, timeout=30
            )
        finally:
            os.chmod(self.dir, 0o700)
            shutil.rmtree(self.dir)
        assert "Sanitizer" not in result.stderr and "runtime error" not in result.stderr, result
        assert "hunter2" not in result.stderr and "://" not in result.stderr, result.stderr
        return result


def import_from_rsstt(s):
    # A CRC32 that starts with zero, because RSStT does not pad it.
    short = next(t for t in map(str, range(1000)) if zlib.crc32(t.encode()) < 1 << 24)
    s.mock.add("a", "caff\u00e8", short, "new")
    url = "http://127.0.0.1:%d/rss" % s.mock.port
    old = RSStT()
    old.feed(1, url, ["gone", "a", "caff\u00e8", short])
    old.feed(2, url + "?key=$x", ["a"])
    old.add("user", -1001, None, 1, 0)
    old.add("user", 42, 30, 0, -1)
    old.add("option", "default_interval", "7")
    old.sub(-1001, 1)
    old.sub(42, 1)
    old.sub(42, 2, state=0)
    old.sub(-1001, 2, interval=20000, notify=0, preview=-1)
    old.close()
    result = old.run(s)
    assert result.returncode == 0, result.stderr
    assert result.stdout == (
        "# Settings for each bot, to copy into its own .env\n\n"
        "# RSStT feed 1: Feed 1\nTELEGRAM_CHAT_ID=-1001\nFEED_URL=%s\nPOLL_INTERVAL=420\n\n"
        "# RSStT feed 1: Feed 1\nTELEGRAM_CHAT_ID=42\nFEED_URL=%s\nPOLL_INTERVAL=1800\n"
        "DISABLE_NOTIFICATION=true\nDISABLE_PREVIEW=true\n\n"
        "# RSStT feed 2: Feed 2\nTELEGRAM_CHAT_ID=-1001\nFEED_URL='%s?key=$x'\n"
        "POLL_INTERVAL=604800\nDISABLE_NOTIFICATION=true\nDISABLE_PREVIEW=true\n" % (url, url, url)
    ), result.stdout
    pairs = "SELECT count(*), count(initialized_at) FROM rss2telegram.feeds"
    assert s.postgres.sql(pairs, s.name) == "3|3"

    s.bot(TELEGRAM_CHAT_ID="-1001")
    s.bot(TELEGRAM_CHAT_ID="42")
    wait_for(lambda: len(s.mock.sent) == 2, "one message per chat")
    settle(s.mock, 4)
    assert s.mock.titles() == ["new", "new"], s.mock.titles()
    assert sorted(m["chat_id"] for m in s.mock.sent) == ["-1001", "42"]


def import_without_matches_stays_silent(s):
    s.mock.add("a", "b")
    old = RSStT()
    old.feed(1, "http://127.0.0.1:%d/rss" % s.mock.port, ["other"])
    old.feed(2, "http://127.0.0.1:%d/2" % s.mock.port, [])
    old.add("user", 42, None, 1, 0)
    old.sub(42, 1)
    old.sub(42, 2)
    old.close()
    result = old.run(s)
    assert result.returncode == 0, result.stderr
    assert result.stderr.count("RSStT knows none of the 2 items") == 2, result.stderr
    s.ready_bot(TELEGRAM_CHAT_ID="42")
    assert s.mock.sent == []
    s.mock.add("c")
    wait_for(lambda: s.mock.sent, "a message")
    assert s.mock.titles() == ["c"], s.mock.titles()


def import_reads_the_write_ahead_log(s):
    s.mock.add("a", "b")
    old = RSStT()
    old.feed(1, "http://127.0.0.1:%d/rss" % s.mock.port, ["a"])
    old.add("user", 42, None, 1, 0)
    old.sub(42, 1)
    old.db.commit()
    assert os.path.getsize(old.path + "-wal") > 0
    # A copy, as left by an RSStT that was killed.
    killed = RSStT()
    killed.close()
    for suffix in ("", "-wal", "-shm"):
        shutil.copy(old.path + suffix, killed.path + suffix)
    old.close()
    shutil.rmtree(old.dir)
    result = killed.run(s)
    assert result.returncode == 0, result.stderr
    assert "1 items already published, 1 left to publish" in result.stderr, result.stderr


def import_reports_failures(s):
    s.mock.add("a")
    s.ready_bot(TELEGRAM_CHAT_ID="42")
    old = RSStT()
    old.feed(1, "http://127.0.0.1:1/rss", ["a"])
    old.feed(2, "ftp://127.0.0.1/rss", ["a"])
    old.feed(3, "http://127.0.0.1:%d/rss" % s.mock.port, ["a"])
    old.add("user", 42, None, 1, 0)
    old.add("user", 43, None, 1, 0)
    for feed in (1, 2, 3):
        old.sub(42, feed)
    old.sub(43, 3)
    old.close()
    result = old.run(s)
    assert result.returncode == 1, result.stderr
    assert "Feed 1, chat 42: not imported" in result.stderr, result.stderr
    assert "Feed 2, chat 42: not imported" in result.stderr, result.stderr
    assert "A bot is already publishing" in result.stderr, result.stderr
    assert "Feed 3, chat 42: not imported" in result.stderr, result.stderr
    assert "Feed 3, chat 43: 1 items already published" in result.stderr, result.stderr
    assert "4 active subscriptions, 3 not imported" in result.stderr, result.stderr

    empty = RSStT()
    empty.db.execute("DROP TABLE sub")
    empty.close()
    result = empty.run(s)
    assert result.returncode == 1 and "upgrade RSStT" in result.stderr, result.stderr


SCENARIOS = [
    first_run_is_silent_then_new_items_once,
    initial_posts,
    initial_posts_with_a_repeated_item,
    message_fields,
    long_message_keeps_the_template,
    rate_limit,
    bad_html_falls_back_to_plain_text,
    unsendable_item_does_not_block_the_others,
    message_in_flight_is_recorded_when_stopping,
    stops_quickly_if_telegram_does_not_reply,
    failures_lose_nothing,
    second_copy_stands_by,
    concurrent_first_start,
    database_outage,
    failed_write_is_retried_before_sending_more,
    retention,
    stops_quickly_while_waiting,
    absurd_rate_limit_is_capped,
    oversized_feed_is_refused,
    wrong_token_exits,
    secrets_stay_out_of_the_log,
    import_from_rsstt,
    import_without_matches_stays_silent,
    import_reads_the_write_ahead_log,
    import_reports_failures,
]


def run_scenario(postgres, number, scenario):
    """Returns None on success, otherwise a report."""
    s = Scenario(postgres, "test%d" % number)
    bots = []
    try:
        scenario(s)
        bots = list(s.bots)
        s.stop_all()
        for bot in bots:
            assert "Sanitizer" not in bot.output() and "runtime error" not in bot.output()
        return None
    except Exception as error:
        report = repr(error)
        for bot in s.bots or bots:
            if bot.process.poll() is None:
                bot.process.kill()
                bot.process.wait()
            report += "\n    " + bot.output().replace("\n", "\n    ")
        return report
    finally:
        s.mock.stop()


def main():
    # The outage scenario restarts its server, so it does not share it.
    shared, private = Postgres(), Postgres()
    failed = 0
    try:
        with ThreadPoolExecutor(max_workers=5) as pool:
            running = {
                pool.submit(
                    run_scenario,
                    private if scenario is database_outage else shared,
                    number,
                    scenario,
                ): scenario.__name__
                for number, scenario in enumerate(SCENARIOS)
            }
            for future in as_completed(running):
                report = future.result()
                failed += report is not None
                print(
                    "ok    " if report is None else "FAILED",
                    running[future],
                    report or "",
                    flush=True,
                )
    finally:
        shared.destroy()
        private.destroy()
    print("%d scenarios, %d failed" % (len(SCENARIOS), failed))
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
