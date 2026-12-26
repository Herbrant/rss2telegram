"""A fake RSS server and Telegram Bot API for the integration tests.

Run it directly (python3 tests/mock_server.py [port]) to try the bot by hand:
POST /items?title=... adds a news item, GET /sent lists the messages received.
"""

import json
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlsplit
from xml.sax.saxutils import escape


class Mock:
    def __init__(self, host="127.0.0.1", port=0):
        self.lock = threading.Lock()
        self.items = []  # newest first
        self.sent = []  # accepted messages, as dicts
        self.attempts = []  # (time, form) of every sendMessage call
        self.replies = []  # scripted (status, body) replies, used in order
        self.send_delay = 0  # seconds between accepting a message and replying
        self.description = ""  # of every item
        self.chat_reply = (200, {"ok": True, "result": {}})
        self.feed_status = []  # status of every feed reply
        mock = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def reply(self, status, body=b"", headers=()):
                self.send_response(status)
                for name, value in headers:
                    self.send_header(name, value)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                try:
                    self.wfile.write(body)
                except ConnectionError:  # the bot refuses oversized replies
                    self.close_connection = True

            def do_GET(self):
                with mock.lock:
                    if self.path == "/sent":
                        self.reply(200, json.dumps(mock.sent, indent=1).encode())
                        return
                    body = mock.feed_xml()
                    etag = '"%d"' % len(mock.items)
                    unchanged = self.headers.get("If-None-Match") == etag
                    mock.feed_status.append(304 if unchanged else 200)
                if unchanged:
                    self.send_response(304)
                    self.end_headers()
                else:
                    self.reply(200, body, [("ETag", etag)])

            def do_POST(self):
                data = self.rfile.read(int(self.headers.get("Content-Length", 0))).decode()
                url = urlsplit(self.path)
                if url.path == "/items":
                    mock.add(parse_qs(url.query)["title"][0])
                    self.reply(200)
                    return
                form = {k: v[0] for k, v in parse_qs(data).items()}
                delay = 0
                with mock.lock:
                    if url.path.endswith("/getChat"):
                        status, body = mock.chat_reply
                    else:
                        delay = mock.send_delay
                        mock.attempts.append((time.monotonic(), form))
                        status, body = mock.replies.pop(0) if mock.replies else (200, {"ok": True})
                        if status == 200:
                            mock.sent.append(form)
                time.sleep(delay)
                self.reply(status, json.dumps(body).encode())

        self.server = ThreadingHTTPServer((host, port), Handler)
        self.server.daemon_threads = True
        self.port = self.server.server_address[1]

    def start(self):
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def stop(self):
        self.server.shutdown()
        self.server.server_close()

    def add(self, *titles):
        with self.lock:
            for title in titles:
                self.items.insert(0, title)

    def titles(self):
        with self.lock:
            return [m["text"].split("\n")[0] for m in self.sent]

    def feed_xml(self):
        items = "".join(
            "<item><title>%s</title><guid isPermaLink='false'>%s</guid>"
            "<link>https://example.com/%d</link><description>%s</description></item>"
            % (escape(t), escape(t), len(self.items) - i, escape(self.description))
            for i, t in enumerate(self.items)
        )
        return (
            "<?xml version='1.0'?><rss version='2.0'><channel><title>Mock</title>%s"
            "</channel></rss>" % items
        ).encode()


if __name__ == "__main__":
    server = Mock("127.0.0.1", int(sys.argv[1]) if len(sys.argv) > 1 else 8099)
    server.add("Old one", "Old two")
    server.server.serve_forever()
