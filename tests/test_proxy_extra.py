"""Extra integration tests for the simple HTTP proxy.

Covers behaviours mentioned in README.md that the base test-suite does not:
  * CONNECT must be rejected (501 Not Implemented)
  * standard hop-by-hop headers (Proxy-Connection, Keep-Alive, ...) are stripped
  * a missing Host header is synthesised by the proxy
  * binary payloads survive relay byte-for-byte (larger than one 8 KiB chunk)
  * more than MAX_CLIENTS (64) concurrent clients -> excess get 503
  * query strings and fragments in the request target
Run with:  PROXY_BIN=./proxy python3 -m unittest tests.test_proxy_extra -v
"""

import concurrent.futures
import http.server
import os
import socket
import subprocess
import tempfile
import threading
import time
import unittest


LARGE_BINARY = bytes(range(256)) * 128  # 32 KiB of deterministic binary data


class OriginHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        if self.path.startswith("/echoheader"):
            name = self.path.split("?", 1)[1].split("=", 1)[-1]
            value = self.headers.get(name)
            body = (value if value is not None else "missing").encode()
        elif self.path.startswith("/echoquery"):
            body = self.path.encode()
        elif self.path == "/large":
            body = LARGE_BINARY
        else:
            body = b"ok"
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def log_message(self, *_):
        pass


def unused_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


class ExtraProxyTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.origin = http.server.ThreadingHTTPServer(("127.0.0.1", 0),
                                                     OriginHandler)
        cls.origin_port = cls.origin.server_address[1]
        cls.origin_thread = threading.Thread(target=cls.origin.serve_forever,
                                             daemon=True)
        cls.origin_thread.start()

        cls.proxy_port = unused_port()
        cls.proxy_log = tempfile.TemporaryFile(mode="w+t")
        proxy_binary = os.environ.get("PROXY_BIN", "./proxy")
        cls.proxy = subprocess.Popen([proxy_binary, str(cls.proxy_port)],
                                     stdout=cls.proxy_log,
                                     stderr=subprocess.PIPE,
                                     text=True)
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if cls.proxy.poll() is not None:
                raise RuntimeError(f"proxy exited: {cls.proxy.stderr.read()}")
            try:
                with socket.create_connection(("127.0.0.1", cls.proxy_port),
                                              timeout=0.2):
                    break
            except OSError:
                time.sleep(0.02)
        else:
            raise RuntimeError("proxy did not start")

    @classmethod
    def tearDownClass(cls):
        cls.proxy.terminate()
        cls.proxy.wait(timeout=3)
        cls.origin.shutdown()
        cls.origin.server_close()

    @staticmethod
    def raw_request(raw, timeout=15):
        # The proxy answers 503 immediately and closes; a lingering peer can
        # make the final FIN arrive as RST, so treat reset/timeout after we
        # already have data as end-of-response.
        with socket.create_connection(("127.0.0.1", ExtraProxyTests.proxy_port),
                                      timeout=timeout) as client:
            client.sendall(raw)
            chunks = []
            while True:
                try:
                    chunk = client.recv(65536)
                except socket.timeout:
                    break
                except ConnectionResetError:
                    if chunks:
                        break
                    raise
                if not chunk:
                    break
                chunks.append(chunk)
            return b"".join(chunks)

    @classmethod
    def get(cls, path, extra_headers=b""):
        request = (
            f"GET http://127.0.0.1:{cls.origin_port}{path} HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{cls.origin_port}\r\n"
        ).encode() + extra_headers + b"\r\n"
        return cls.raw_request(request)

    def split_body(self, response):
        head, _, body = response.partition(b"\r\n\r\n")
        return head, body

    def test_connect_is_rejected(self):
        response = self.raw_request(
            f"CONNECT example.com:80 HTTP/1.1\r\nHost: example.com\r\n\r\n"
            .encode())
        self.assertTrue(response.startswith(b"HTTP/1.1 501"),
                        f"expected 501 for CONNECT, got {response[:40]!r}")

    def test_standard_hop_by_hop_headers_are_stripped(self):
        response = self.get(
            "/echoheader?Proxy-Connection",
            b"Proxy-Connection: keep-alive\r\nKeep-Alive: timeout=5\r\n",
        )
        _, body = self.split_body(response)
        self.assertEqual(body, b"missing",
                         "Proxy-Connection should have been removed upstream")

    def test_missing_host_header_is_synthesised(self):
        origin = self.origin_port
        request = (
            f"GET http://localhost:{origin}/echoheader?Host HTTP/1.1\r\n"
            "\r\n"
        ).encode()
        response = self.raw_request(request)
        head, body = self.split_body(response)
        self.assertTrue(head.startswith(b"HTTP/1.1 200"), head)
        self.assertEqual(body, f"localhost:{origin}".encode(),
                         "proxy should add a Host header when absent")

    def test_large_binary_body_is_preserved(self):
        response = self.get("/large")
        head, body = self.split_body(response)
        self.assertTrue(head.startswith(b"HTTP/1.1 200"))
        self.assertEqual(len(body), len(LARGE_BINARY),
                         "body length mismatch across 8 KiB chunk relay")
        self.assertEqual(body, LARGE_BINARY, "binary payload corrupted in relay")

    def test_query_string_forwarded_and_fragment_dropped(self):
        response = self.get("/echoquery?a=1&b=2#frag")
        _, body = self.split_body(response)
        self.assertEqual(body, b"/echoquery?a=1&b=2",
                         "query must survive, fragment must be stripped")

    def test_overloaded_proxy_returns_503(self):
        # MAX_CLIENTS is 64 per README. Hold all 64 worker slots busy with
        # half-open (incomplete header) requests, then send one well-formed
        # probe request: it must be answered 503 Service Unavailable.
        holders = []
        try:
            for _ in range(64):
                sock = socket.create_connection(("127.0.0.1", self.proxy_port),
                                                timeout=10)
                sock.sendall(b"GET http://127.0.0.1:1/ HTTP/1.1\r\nHost: x\r\n")
                holders.append(sock)
            time.sleep(0.2)  # let the proxy accept and spawn all workers

            probe = self.raw_request(
                f"GET http://127.0.0.1:{self.origin_port}/ HTTP/1.1\r\n"
                "Host: x\r\n\r\n".encode(), timeout=5)
            self.assertTrue(probe.startswith(b"HTTP/1.1 503"),
                            f"expected 503 when all 64 slots busy, "
                            f"got {probe[:40]!r}")
        finally:
            for sock in holders:
                sock.close()

    def test_three_concurrent_clients_extra(self):
        # Independent 3-client concurrency check (README requirement).
        def fetch(_):
            return self.get("/")

        start = time.monotonic()
        with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
            responses = list(pool.map(fetch, range(3)))
        elapsed = time.monotonic() - start
        for response in responses:
            head, body = self.split_body(response)
            self.assertTrue(head.startswith(b"HTTP/1.1 200"))
            self.assertEqual(body, b"ok")
        self.assertLess(elapsed, 5)


if __name__ == "__main__":
    unittest.main()
