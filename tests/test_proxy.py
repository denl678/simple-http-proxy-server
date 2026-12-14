import concurrent.futures
import http.server
import os
import socket
import subprocess
import tempfile
import threading
import time
import unittest


BINARY_BODY = b"\x00image-data\xffwith-binary-bytes"


class OriginHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        if self.path == "/slow":
            time.sleep(0.7)
        elif self.path == "/timeout":
            time.sleep(11)

        if self.path == "/image":
            body = BINARY_BODY
            content_type = "application/octet-stream"
        elif self.path == "/headers":
            body = b"present" if self.headers.get("X-Hop") else b"removed"
            content_type = "text/plain"
        elif self.path == "/page":
            body = b"<h1>Proxy test</h1>"
            content_type = "text/html"
        else:
            body = b"ok"
            content_type = "text/plain"

        self.send_response(200)
        self.send_header("Content-Type", content_type)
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


class ProxyIntegrationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.origin = http.server.ThreadingHTTPServer(
            ("127.0.0.1", 0), OriginHandler
        )
        cls.origin_port = cls.origin.server_address[1]
        cls.origin_thread = threading.Thread(
            target=cls.origin.serve_forever, daemon=True
        )
        cls.origin_thread.start()

        cls.proxy_port = unused_port()
        cls.proxy_log = tempfile.TemporaryFile(mode="w+t")
        proxy_binary = os.environ.get("PROXY_BIN", "./proxy")
        cls.proxy = subprocess.Popen(
            [proxy_binary, str(cls.proxy_port)],
            stdout=cls.proxy_log,
            stderr=subprocess.PIPE,
            text=True,
        )
        deadline = time.monotonic() + 3
        while time.monotonic() < deadline:
            if cls.proxy.poll() is not None:
                raise RuntimeError(f"proxy exited: {cls.proxy.stderr.read()}")
            try:
                with socket.create_connection(
                    ("127.0.0.1", cls.proxy_port), timeout=0.2
                ):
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
        cls.proxy_log.seek(0)
        logs = cls.proxy_log.read()
        cls.proxy_log.close()
        if "status=200" not in logs or "status=504" not in logs:
            raise AssertionError(f"missing expected request logs:\n{logs}")

    @classmethod
    def proxy_request(cls, request):
        with socket.create_connection(
            ("127.0.0.1", cls.proxy_port), timeout=15
        ) as client:
            client.sendall(request)
            chunks = []
            while True:
                chunk = client.recv(4096)
                if not chunk:
                    return b"".join(chunks)
                chunks.append(chunk)

    @classmethod
    def get(cls, path, extra_headers=b""):
        request = (
            f"GET http://127.0.0.1:{cls.origin_port}{path} HTTP/1.1\r\n"
            f"Host: 127.0.0.1:{cls.origin_port}\r\n"
        ).encode() + extra_headers + b"\r\n"
        return cls.proxy_request(request)

    def test_html_response(self):
        response = self.get("/page")
        self.assertTrue(response.startswith(b"HTTP/1.1 200"))
        self.assertTrue(response.endswith(b"<h1>Proxy test</h1>"))

    def test_binary_body_is_preserved(self):
        response = self.get("/image")
        self.assertTrue(response.startswith(b"HTTP/1.1 200"))
        self.assertTrue(response.endswith(BINARY_BODY))

    def test_connection_nominated_headers_are_removed(self):
        response = self.get(
            "/headers",
            b"Connection: keep-alive, X-Hop\r\nX-Hop: private\r\n",
        )
        self.assertTrue(response.endswith(b"removed"))

    def test_invalid_and_unsupported_requests(self):
        malformed = self.proxy_request(
            b"GET /relative HTTP/1.1\r\nHost: localhost\r\n\r\n"
        )
        unsupported = self.proxy_request(
            b"POST http://127.0.0.1/ HTTP/1.1\r\nHost: localhost\r\n\r\n"
        )
        http_10 = self.proxy_request(
            f"GET http://127.0.0.1:{self.origin_port}/page HTTP/1.0\r\n\r\n".encode()
        )
        self.assertTrue(malformed.startswith(b"HTTP/1.1 400"))
        self.assertTrue(unsupported.startswith(b"HTTP/1.1 501"))
        self.assertTrue(http_10.startswith(b"HTTP/1.1 200"))

    def test_unreachable_origin(self):
        dead_port = unused_port()
        response = self.proxy_request(
            f"GET http://127.0.0.1:{dead_port}/ HTTP/1.1\r\n"
            "Host: localhost\r\n\r\n".encode()
        )
        self.assertTrue(response.startswith(b"HTTP/1.1 502"))

    def test_three_clients_run_concurrently(self):
        start = time.monotonic()
        with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
            responses = list(pool.map(lambda _: self.get("/slow"), range(3)))
        elapsed = time.monotonic() - start
        self.assertTrue(all(r.startswith(b"HTTP/1.1 200") for r in responses))
        self.assertLess(elapsed, 1.5)

    def test_slow_origin_times_out(self):
        start = time.monotonic()
        response = self.get("/timeout")
        elapsed = time.monotonic() - start
        self.assertTrue(response.startswith(b"HTTP/1.1 504"))
        self.assertGreaterEqual(elapsed, 8)
        self.assertLess(elapsed, 12)


if __name__ == "__main__":
    unittest.main()