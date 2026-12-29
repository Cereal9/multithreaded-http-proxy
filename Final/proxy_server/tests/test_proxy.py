#!/usr/bin/env python3
"""End-to-end tests for http_proxy. Standard library only.

    make integration-test                       # tests ./http_proxy
    python3 tests/test_proxy.py ./http_proxy_asan

Starts the given proxy binary on :8080 and small origin servers on free ports,
then talks to the proxy over raw sockets.
"""
import http.server
import signal
import socket
import subprocess
import sys
import threading
import time
import unittest

PROXY = ("127.0.0.1", 8080)
PROXY_BINARY = "./http_proxy"
WORKERS = 4


class OriginHandler(http.server.BaseHTTPRequestHandler):
    """Records each request, and echoes the size of any body."""

    def reply(self, body):
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def record(self, body=b""):
        self.server.requests.append({
            "path": self.path,
            "version": self.request_version,
            "headers": {k.lower(): v for k, v in self.headers.items()},
            "body": body,
        })

    def do_GET(self):
        self.record()
        self.reply(b"hello")

    def do_POST(self):
        self.connection.settimeout(5)
        body = self.rfile.read(int(self.headers.get("Content-Length", 0)))
        self.record(body)
        self.reply(str(len(body)).encode())

    def log_message(self, *args):
        pass


class KeepAliveHandler(OriginHandler):
    protocol_version = "HTTP/1.1"  # keeps connections open by default


class QuietServer(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def handle_error(self, request, client_address):
        pass


def start_origin(handler):
    server = QuietServer(("127.0.0.1", 0), handler)
    server.requests = []
    threading.Thread(target=server.serve_forever, daemon=True).start()
    return server


def read_all(sock):
    data = b""
    while True:
        chunk = sock.recv(65536)
        if not chunk:
            return data
        data += chunk


def exchange(request, timeout=20):
    """Sends raw bytes to the proxy and returns everything it sends back."""
    with socket.create_connection(PROXY, timeout=timeout) as sock:
        sock.sendall(request)
        return read_all(sock)


def status_of(response):
    return int(response.split(b" ", 2)[1])


class ProxyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.proxy = subprocess.Popen([PROXY_BINARY, str(WORKERS)],
                                     stdout=subprocess.DEVNULL)
        for _ in range(100):
            if cls.proxy.poll() is not None:
                raise RuntimeError("the proxy exited early; is port 8080 in use?")
            try:
                socket.create_connection(PROXY, timeout=1).close()
                break
            except OSError:
                time.sleep(0.1)
        cls.origin = start_origin(OriginHandler)
        cls.keep_alive_origin = start_origin(KeepAliveHandler)

    @classmethod
    def tearDownClass(cls):
        cls.proxy.send_signal(signal.SIGINT)
        code = cls.proxy.wait(timeout=30)
        cls.origin.shutdown()
        cls.keep_alive_origin.shutdown()
        # A sanitizer build exits non-zero when it finds a problem.
        if code != 0:
            raise AssertionError(f"the proxy exited with status {code}")

    def setUp(self):
        self.origin.requests.clear()
        self.keep_alive_origin.requests.clear()

    def url(self, origin, path="/"):
        return f"http://127.0.0.1:{origin.server_port}{path}"

    def request(self, method, url, headers=(), body=b""):
        lines = [f"{method} {url} HTTP/1.1", "Host: test", *headers, "", ""]
        return "\r\n".join(lines).encode() + body

    # --- basics ---------------------------------------------------------

    def test_get(self):
        response = exchange(self.request("GET", self.url(self.origin, "/a?b=c")))
        self.assertEqual(status_of(response), 200)
        self.assertTrue(response.endswith(b"hello"))
        self.assertEqual(self.origin.requests[0]["path"], "/a?b=c")

    def test_status_page(self):
        response = exchange(b"GET /proxy-status HTTP/1.1\r\nHost: test\r\n\r\n")
        self.assertEqual(status_of(response), 200)

    def test_origin_down_gets_502(self):
        with socket.socket() as unused:
            unused.bind(("127.0.0.1", 0))
            url = f"http://127.0.0.1:{unused.getsockname()[1]}/"
            self.assertEqual(status_of(exchange(self.request("GET", url))), 502)

    def test_malformed_request_line_gets_400(self):
        for line in (b"GET", b"GET http://x/", b"GET http://x/ FTP/1.1",
                     b"GET /relative HTTP/1.1", b"GET http://x/ HTTP/1.1 extra"):
            with self.subTest(line=line):
                self.assertEqual(status_of(exchange(line + b"\r\n\r\n")), 400)
    # --- issue #3: long URLs --------------------------------------------

    def test_long_url_gets_414(self):
        url = self.url(self.origin, "/" + "a" * 3000)
        self.assertEqual(status_of(exchange(self.request("GET", url))), 414)
        self.assertEqual(self.origin.requests, [])

    def test_longest_allowed_url_is_forwarded_whole(self):
        base = self.url(self.origin)
        path = "/" + "a" * (2047 - len(base))
        response = exchange(self.request("GET", self.url(self.origin, path)))
        self.assertEqual(status_of(response), 200)
        self.assertEqual(self.origin.requests[0]["path"], path)
        self.assertEqual(self.origin.requests[0]["version"], "HTTP/1.1")
    # --- issue #2: keep-alive origins -----------------------------------

    def test_keep_alive_origin_does_not_hold_the_worker(self):
        start = time.monotonic()
        response = exchange(self.request(
            "GET", self.url(self.keep_alive_origin),
            ["proxy-connection: keep-alive", "Connection: keep-alive",
             "Keep-Alive: timeout=5", "X-Kept: yes"]))
        self.assertLess(time.monotonic() - start, 3)
        self.assertTrue(response.endswith(b"hello"))

        headers = self.keep_alive_origin.requests[0]["headers"]
        self.assertEqual(headers["connection"], "close")
        self.assertNotIn("proxy-connection", headers)
        self.assertNotIn("keep-alive", headers)
        self.assertEqual(headers["x-kept"], "yes")
        self.assertEqual(headers["host"], "test")

if __name__ == "__main__":
    if len(sys.argv) > 1:
        PROXY_BINARY = sys.argv.pop(1)
    unittest.main()
