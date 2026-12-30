#!/usr/bin/env python3
"""End-to-end tests for http_proxy. Standard library only.

    make integration-test                       # tests ./http_proxy
    python3 tests/test_proxy.py ./http_proxy_asan

Starts the given proxy binary and small origin servers, all on free ports, then
talks to the proxy over raw sockets.
"""
import contextlib
import http.server
import os
import re
import resource
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

PROXY_BINARY = "./http_proxy"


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


class Proxy:
    """A running proxy. Its stderr goes to a file, so it can't fill a pipe."""

    def __init__(self, *args, workers=4, preexec_fn=None, stdout=subprocess.DEVNULL):
        self.log = tempfile.TemporaryFile("w+")
        self.process = subprocess.Popen(
            [PROXY_BINARY, "-p", "0", *args, str(workers)],
            stdout=stdout, stderr=self.log, preexec_fn=preexec_fn)
        for _ in range(100):
            match = re.search(r"Listening on (\S+) port (\d+)", self.read_log())
            if match:
                self.address = (match[1], int(match[2]))
                return
            if self.process.poll() is not None:
                break
            time.sleep(0.05)
        self.process.kill()
        raise RuntimeError("the proxy did not start:\n" + self.read_log())

    def read_log(self):
        # pread, since the proxy shares this file's offset.
        return os.pread(self.log.fileno(), 1 << 22, 0).decode(errors="replace")

    def connect(self, timeout=20):
        return socket.create_connection(self.address, timeout=timeout)

    def cpu_seconds(self):
        with open(f"/proc/{self.process.pid}/stat") as stat:
            fields = stat.read().rsplit(")", 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")

    def stop(self, sig=signal.SIGINT):
        """Stops the proxy and returns how long that took."""
        start = time.monotonic()
        self.process.send_signal(sig)
        try:
            code = self.process.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
            raise
        # A sanitizer build exits non-zero when it finds a problem.
        if code != 0:
            raise AssertionError(f"the proxy exited with status {code}:\n" + self.read_log())
        self.log.close()
        return time.monotonic() - start


@contextlib.contextmanager
def running_proxy(*args, **kwargs):
    proxy = Proxy(*args, **kwargs)
    try:
        yield proxy
    finally:
        if proxy.process.returncode is None:
            proxy.stop()


def exchange(proxy, request, timeout=20):
    """Sends raw bytes to the proxy and returns everything it sends back."""
    with proxy.connect(timeout) as sock:
        sock.sendall(request)
        return read_all(sock)


def status_of(response):
    return int(response.split(b" ", 2)[1])


class ProxyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.proxy = Proxy()
        cls.origin = start_origin(OriginHandler)
        cls.keep_alive_origin = start_origin(KeepAliveHandler)

    @classmethod
    def tearDownClass(cls):
        cls.origin.shutdown()
        cls.keep_alive_origin.shutdown()
        cls.proxy.stop()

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
        response = exchange(self.proxy, self.request("GET", self.url(self.origin, "/a?b=c")))
        self.assertEqual(status_of(response), 200)
        self.assertTrue(response.endswith(b"hello"))
        self.assertEqual(self.origin.requests[0]["path"], "/a?b=c")

    def test_status_page(self):
        response = exchange(self.proxy, b"GET /proxy-status HTTP/1.1\r\nHost: test\r\n\r\n")
        self.assertEqual(status_of(response), 200)

    def test_origin_down_gets_502(self):
        with socket.socket() as unused:
            unused.bind(("127.0.0.1", 0))
            url = f"http://127.0.0.1:{unused.getsockname()[1]}/"
            self.assertEqual(status_of(exchange(self.proxy, self.request("GET", url))), 502)

    def test_origin_closing_without_a_response_gets_502(self):
        with socket.create_server(("127.0.0.1", 0)) as listener:
            def hang_up():
                conn, _ = listener.accept()
                with conn:
                    # Read the whole request, so close() sends a normal FIN
                    # rather than a reset.
                    data = b""
                    while not data.endswith(b"\r\n\r\n"):
                        chunk = conn.recv(4096)
                        if not chunk:
                            break
                        data += chunk

            threading.Thread(target=hang_up, daemon=True).start()
            url = f"http://127.0.0.1:{listener.getsockname()[1]}/"
            response = exchange(self.proxy, self.request("GET", url))
        self.assertTrue(response.startswith(b"HTTP/1.1 502 "), response)

    def test_malformed_request_line_gets_400(self):
        for line in (b"GET", b"GET http://x/", b"GET http://x/ FTP/1.1",
                     b"GET /relative HTTP/1.1", b"GET http://x/ HTTP/1.1 extra"):
            with self.subTest(line=line):
                request = line + b"\r\nHost: test\r\n\r\n"
                self.assertEqual(status_of(exchange(self.proxy, request)), 400)

    # --- issue #3: long URLs --------------------------------------------

    def test_long_url_gets_414(self):
        url = self.url(self.origin, "/" + "a" * 3000)
        self.assertEqual(status_of(exchange(self.proxy, self.request("GET", url))), 414)
        self.assertEqual(self.origin.requests, [])

    def test_longest_allowed_url_is_forwarded_whole(self):
        base = self.url(self.origin)
        path = "/" + "a" * (2047 - len(base))
        response = exchange(self.proxy, self.request("GET", self.url(self.origin, path)))
        self.assertEqual(status_of(response), 200)
        self.assertEqual(self.origin.requests[0]["path"], path)
        self.assertEqual(self.origin.requests[0]["version"], "HTTP/1.1")

    # --- issue #2: keep-alive origins -----------------------------------

    def test_keep_alive_origin_does_not_hold_the_worker(self):
        start = time.monotonic()
        response = exchange(self.proxy, self.request(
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

    def test_host_header_is_replaced_with_the_url_host(self):
        exchange(self.proxy, self.request("GET", self.url(self.origin)))
        self.assertEqual(self.origin.requests[0]["headers"]["host"],
                         f"127.0.0.1:{self.origin.server_port}")

    # --- issue #1: request bodies ---------------------------------------

    def post(self, origin, body, headers=()):
        return self.request("POST", self.url(origin),
                            [f"Content-Length: {len(body)}", *headers], body)

    def test_large_body_arrives_whole(self):
        body = bytes(range(256)) * 4096  # 1 MiB, including NUL bytes
        response = exchange(self.proxy, self.post(self.origin, body))
        self.assertEqual(status_of(response), 200)
        self.assertEqual(self.origin.requests[0]["body"], body)

    def test_body_sent_after_the_headers(self):
        request = self.post(self.origin, b"0123456789")
        with self.proxy.connect() as sock:
            sock.sendall(request[:-10])
            time.sleep(0.3)
            sock.sendall(b"01234")
            time.sleep(0.3)
            sock.sendall(b"56789")
            self.assertEqual(status_of(read_all(sock)), 200)
        self.assertEqual(self.origin.requests[0]["body"], b"0123456789")

    def test_expect_100_continue(self):
        body = b"x" * 5000
        request = self.post(self.keep_alive_origin, body, ["Expect: 100-continue"])
        with self.proxy.connect(5) as sock:
            sock.sendall(request[:-len(body)])
            interim = b"HTTP/1.1 100 Continue\r\n\r\n"
            self.assertEqual(sock.recv(len(interim), socket.MSG_WAITALL), interim)
            sock.sendall(body)
            self.assertEqual(status_of(read_all(sock)), 200)
        self.assertEqual(self.keep_alive_origin.requests[0]["body"], body)

    def test_chunked_request_gets_501(self):
        request = self.request("POST", self.url(self.origin),
                               ["Transfer-Encoding: chunked"], b"5\r\nhello\r\n0\r\n\r\n")
        self.assertEqual(status_of(exchange(self.proxy, request)), 501)

    def test_bad_content_length_gets_400(self):
        for values in (["-1"], ["abc"], [""], ["9" * 40], ["5", "6"]):
            with self.subTest(values=values):
                headers = [f"Content-Length: {v}" for v in values]
                request = self.request("POST", self.url(self.origin), headers)
                self.assertEqual(status_of(exchange(self.proxy, request)), 400)

    def test_large_body_to_dead_origin_still_gets_502(self):
        with socket.socket() as unused:
            unused.bind(("127.0.0.1", 0))
            url = f"http://127.0.0.1:{unused.getsockname()[1]}/"
            body = b"x" * 200000
            request = self.request("POST", url, [f"Content-Length: {len(body)}"], body)
            for _ in range(20):
                self.assertEqual(status_of(exchange(self.proxy, request)), 502)

    # --- strict parsing (more cases in test_http_request.c) ----------------

    def test_ambiguous_framing_is_not_forwarded(self):
        for header in ("Content-Length : 5", "Transfer-Encoding : chunked",
                       "X: a\nContent-Length: 5", "X: a\0b"):
            with self.subTest(header=header):
                request = self.request("POST", self.url(self.origin), [header], b"hello")
                self.assertEqual(status_of(exchange(self.proxy, request)), 400)
        self.assertEqual(self.origin.requests, [])

    @unittest.skipUnless(socket.has_dualstack_ipv6(), "needs IPv6")
    def test_ipv6_literal(self):
        class Server6(QuietServer):
            address_family = socket.AF_INET6
        server = Server6(("::1", 0), OriginHandler)
        server.requests = []
        threading.Thread(target=server.serve_forever, daemon=True).start()
        url = f"http://[::1]:{server.server_port}/"
        self.assertEqual(status_of(exchange(self.proxy, self.request("GET", url))), 200)
        server.shutdown()
        server.server_close()


def drip(sock, stop):
    """Sends one byte at a time, always well inside the proxy's timeout."""
    try:
        while not stop.wait(0.3):
            sock.sendall(b"a")
    except OSError:
        pass


class OverloadTest(unittest.TestCase):
    """Clients that try to use up the proxy. Each test gets its own proxy."""

    STATUS = b"GET /proxy-status HTTP/1.1\r\nHost: test\r\n\r\n"

    @contextlib.contextmanager
    def dripping_clients(self, proxy, count, start):
        stop = threading.Event()
        socks = [proxy.connect() for _ in range(count)]
        threads = [threading.Thread(target=drip, args=(sock, stop)) for sock in socks]
        for sock, thread in zip(socks, threads):
            sock.sendall(start)
            thread.start()
        time.sleep(0.2)
        try:
            yield socks
        finally:
            stop.set()
            for sock, thread in zip(socks, threads):
                thread.join()
                sock.close()

    def test_dripped_headers_do_not_hold_the_workers(self):
        with running_proxy("-t", "2", workers=2) as proxy:
            start = b"GET http://x/ HTTP/1.1\r\nX: "
            with self.dripping_clients(proxy, 2, start):
                began = time.monotonic()
                self.assertEqual(status_of(exchange(proxy, self.STATUS)), 200)
                self.assertLess(time.monotonic() - began, 6)

    def test_dripped_body_does_not_hold_the_worker(self):
        with socket.create_server(("127.0.0.1", 0)) as origin:
            port = origin.getsockname()[1]
            start = (f"POST http://127.0.0.1:{port}/ HTTP/1.1\r\nHost: x\r\n"
                     "Content-Length: 1000\r\n\r\n").encode()
            with running_proxy("-t", "2", workers=1) as proxy:
                with self.dripping_clients(proxy, 1, start) as socks:
                    self.assertEqual(status_of(exchange(proxy, self.STATUS)), 200)
                    self.assertEqual(status_of(socks[0].recv(4096)), 408)

    def test_dripped_response_does_not_hold_the_worker(self):
        with socket.create_server(("127.0.0.1", 0)) as origin:
            def serve():
                conn, _ = origin.accept()
                with conn:
                    conn.recv(4096)
                    conn.sendall(b"HTTP/1.1 200 OK\r\n\r\n")
                    drip(conn, threading.Event())  # until the proxy hangs up
            thread = threading.Thread(target=serve)
            thread.start()
            url = f"http://127.0.0.1:{origin.getsockname()[1]}/"
            with running_proxy("-t", "2", workers=1) as proxy:
                began = time.monotonic()
                exchange(proxy, f"GET {url} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
                self.assertLess(time.monotonic() - began, 5)
            thread.join(10)
            self.assertFalse(thread.is_alive())

    def test_slow_but_steady_response_is_not_cut_off(self):
        # Takes longer than the timeout in total, at an acceptable rate.
        with socket.create_server(("127.0.0.1", 0)) as origin:
            def serve():
                conn, _ = origin.accept()
                with conn:
                    conn.recv(4096)
                    conn.sendall(b"HTTP/1.1 200 OK\r\n\r\n")
                    for _ in range(8):
                        conn.sendall(b"x" * 2000)
                        time.sleep(0.4)
            threading.Thread(target=serve, daemon=True).start()
            url = f"http://127.0.0.1:{origin.getsockname()[1]}/"
            with running_proxy("-t", "1", workers=1) as proxy:
                response = exchange(proxy, f"GET {url} HTTP/1.1\r\nHost: x\r\n\r\n".encode())
        self.assertEqual(response.count(b"x"), 16000)

    def test_shutdown_is_not_held_up_by_a_slow_client(self):
        with running_proxy("-t", "60", workers=1) as proxy:
            with self.dripping_clients(proxy, 1, b"GET http://x/ HTTP/1.1\r\nX: "):
                self.assertLess(proxy.stop(signal.SIGTERM), 9)

    def test_full_queue_gets_503(self):
        with running_proxy("-q", "2", "-t", "30", workers=1) as proxy:
            held = [proxy.connect()]  # occupies the only worker
            time.sleep(0.3)
            held += [proxy.connect() for _ in range(2)]  # fill the queue
            time.sleep(0.3)
            began = time.monotonic()
            for _ in range(20):
                with proxy.connect() as sock:
                    self.assertEqual(status_of(read_all(sock)), 503)
            self.assertLess(time.monotonic() - began, 2)
            for sock in held:
                sock.close()
            time.sleep(0.3)
            self.assertEqual(status_of(exchange(proxy, self.STATUS)), 200)  # recovered

    def test_running_out_of_descriptors_does_not_spin(self):
        def limit():
            resource.setrlimit(resource.RLIMIT_NOFILE, (16, 16))
        with running_proxy("-t", "30", workers=1, preexec_fn=limit) as proxy:
            socks = [proxy.connect() for _ in range(30)]
            time.sleep(0.3)
            before = proxy.cpu_seconds()
            time.sleep(1)
            self.assertLess(proxy.cpu_seconds() - before, 0.2)
            self.assertLess(proxy.read_log().count("accept"), 5)
            for sock in socks:
                sock.close()
            time.sleep(0.5)
            self.assertEqual(status_of(exchange(proxy, self.STATUS)), 200)  # recovered


class ExposureTest(unittest.TestCase):
    def test_listens_on_loopback_by_default(self):
        with running_proxy(workers=1) as proxy:
            self.assertEqual(proxy.address[0], "127.0.0.1")

    def test_status_page_is_off_when_exposed(self):
        with running_proxy("-b", "0.0.0.0", workers=2) as proxy:
            self.assertIn("WARNING", proxy.read_log())
            local = ("127.0.0.1", proxy.address[1])
            proxy.address = local
            self.assertEqual(status_of(exchange(proxy, OverloadTest.STATUS)), 403)
            # Nor by asking the proxy to fetch its own status page.
            looped = (f"GET http://127.0.0.1:{local[1]}/proxy-status HTTP/1.1\r\n"
                      "Host: x\r\n\r\n").encode()
            self.assertEqual(status_of(exchange(proxy, looped)), 403)

    def test_help(self):
        result = subprocess.run([PROXY_BINARY, "-h"], capture_output=True, timeout=10)
        self.assertEqual(result.returncode, 0)
        self.assertIn(b"Usage:", result.stdout)

    def test_bad_options_are_rejected(self):
        for args in ([], ["0"], ["21"], ["4x"], ["4", "5"], ["-p", "65536", "4"],
                     ["-q", "0", "4"], ["-t", "0", "4"], ["-b", "not-an-ip", "4"]):
            with self.subTest(args=args):
                result = subprocess.run([PROXY_BINARY, *args], capture_output=True, timeout=10)
                self.assertEqual(result.returncode, 1)


class LogTest(unittest.TestCase):
    def test_log_lines_are_written_as_they_happen(self):
        with tempfile.TemporaryFile() as log, running_proxy(workers=1, stdout=log) as proxy:
            exchange(proxy, OverloadTest.STATUS)
            exchange(proxy, OverloadTest.STATUS)  # the one worker logged the first by now
            self.assertIn(b"Served /proxy-status\n", os.pread(log.fileno(), 4096, 0))

    def test_losing_the_log_reader_does_not_stop_the_proxy(self):
        reader, writer = os.pipe()
        with running_proxy(workers=1, stdout=writer) as proxy:
            os.close(writer)
            os.close(reader)
            for _ in range(3):
                self.assertEqual(status_of(exchange(proxy, OverloadTest.STATUS)), 200)


if __name__ == "__main__":
    if len(sys.argv) > 1:
        PROXY_BINARY = sys.argv.pop(1)
    unittest.main()
