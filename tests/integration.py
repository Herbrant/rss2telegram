"""Runs the real bot against a temporary PostgreSQL cluster and a fake Telegram.

Usage: python3 tests/integration.py <bot binary> <PostgreSQL bin directory>
"""

import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor, as_completed

from mock_server import Mock

BOT, PG_BIN = sys.argv[1], sys.argv[2]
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
    unreachable = s.bot(
        DATABASE_URL="postgresql://bot:hunter2@127.0.0.1:1/d", TELEGRAM_API_URL="http://127.0.0.1:1"
    )
    wait_for(lambda: "Trying the database again" in unreachable.output(), "a retry")
    for log in (bot.output(), unreachable.output()):
        assert "hunter2" not in log and "SECRET" not in log, log


SCENARIOS = [
    first_run_is_silent_then_new_items_once,
    initial_posts,
    message_fields,
    rate_limit,
    bad_html_falls_back_to_plain_text,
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
