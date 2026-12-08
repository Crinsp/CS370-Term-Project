"""dashboard/httpd.py (issue #94): the dashboard's server has a bounded
number of worker threads and a timeout on every connection, unlike
Werkzeug's development server."""
import os
import shutil
import socket
import ssl
import subprocess
import tempfile
import threading
import time
import unittest

from dashboard.httpd import BoundedWSGIServer


def hello_app(environ, start_response):
    start_response("200 OK", [("Content-Type", "text/plain")])
    return [b"hello"]


class BoundedServerCase(unittest.TestCase):
    def start(self, **kw):
        server = BoundedWSGIServer("127.0.0.1", 0, hello_app, **kw)
        t = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05},
                             daemon=True)
        t.start()

        def stop():
            server.shutdown()
            t.join(timeout=5)
        self.addCleanup(stop)
        return server

    def connect(self, server):
        s = socket.create_connection(("127.0.0.1", server.port), timeout=5)
        self.addCleanup(s.close)
        return s

    def get(self, server) -> bytes:
        s = self.connect(server)
        s.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
        return _read_all(s)


def _read_all(s) -> bytes:
    data = b""
    while True:
        chunk = s.recv(4096)
        if not chunk:
            return data
        data += chunk


class BoundedWSGIServerTests(BoundedServerCase):
    def test_serves_a_request_and_closes_the_connection(self):
        server = self.start()
        resp = self.get(server)  # _read_all only returns once the server closes
        self.assertTrue(resp.startswith(b"HTTP/1.0 200"), resp[:40])
        self.assertTrue(resp.endswith(b"hello"))

    def test_a_silent_client_is_cut_off_after_the_timeout(self):
        server = self.start(timeout_s=0.3)
        s = self.connect(server)
        start = time.monotonic()
        _read_all(s)  # returns when the server gives up on us
        self.assertLess(time.monotonic() - start, 3.0)

    def test_connections_beyond_max_threads_are_dropped_and_counted(self):
        server = self.start(max_threads=2, timeout_s=2.0, queue_wait_s=0.1)
        idle = [self.connect(server), self.connect(server)]  # hold both slots
        time.sleep(0.2)
        third = self.connect(server)
        third.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
        # Closed without an answer: a clean EOF, or a reset because the
        # server closed it with our request unread.
        try:
            answer = _read_all(third)
        except ConnectionResetError:
            answer = b""
        self.assertEqual(answer, b"")
        self.assertEqual(server.counters()[0], 1)
        for s in idle:
            s.close()

    def test_slots_come_back_once_connections_end(self):
        server = self.start(max_threads=1, timeout_s=0.3, queue_wait_s=1.0)
        idle = self.connect(server)  # holds the only slot until its timeout
        self.assertTrue(self.get(server).startswith(b"HTTP/1.0 200"))  # waits, then served
        idle.close()
        for _ in range(5):
            self.assertTrue(self.get(server).startswith(b"HTTP/1.0 200"))
        self.assertEqual(server.counters()[0], 0)


def make_cert(directory: str) -> tuple[str, str]:
    """A throwaway self-signed pair for 127.0.0.1, the way deploy.sh makes one."""
    cert, key = os.path.join(directory, "cert.pem"), os.path.join(directory, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt",
                    "ec_paramgen_curve:P-256", "-nodes", "-days", "1", "-subj", "/CN=localhost",
                    "-keyout", key, "-out", cert], check=True, capture_output=True)
    return cert, key


def client_context() -> ssl.SSLContext:
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE  # self-signed, like the Pi's
    return ctx


@unittest.skipUnless(shutil.which("openssl"), "needs openssl to make a test certificate")
class TlsTests(BoundedServerCase):
    """Issue #96: HTTPS, with the handshake done per connection in a worker
    under the timeout, not in accept() on the serving thread."""

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        cert, key = make_cert(tmp.name)
        self.tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.tls.load_cert_chain(cert, key)

    def https_get(self, server) -> bytes:
        raw = socket.create_connection(("127.0.0.1", server.port), timeout=5)
        with client_context().wrap_socket(raw, server_hostname="localhost") as s:
            s.sendall(b"GET / HTTP/1.1\r\nHost: localhost\r\n\r\n")
            return _read_all(s)

    def test_serves_https(self):
        server = self.start(tls=self.tls)
        resp = self.https_get(server)
        self.assertTrue(resp.startswith(b"HTTP/1.0 200"), resp[:40])
        self.assertTrue(resp.endswith(b"hello"))

    def test_a_stalled_handshake_does_not_block_other_clients(self):
        server = self.start(tls=self.tls, timeout_s=5.0)
        stalled = self.connect(server)  # connects, never says a word
        start = time.monotonic()
        self.assertTrue(self.https_get(server).startswith(b"HTTP/1.0 200"))
        self.assertLess(time.monotonic() - start, 2.0)
        stalled.close()

    def test_plain_http_to_the_tls_port_is_a_counted_error_not_a_crash(self):
        server = self.start(tls=self.tls, timeout_s=1.0)
        try:
            self.get(server)
        except ConnectionResetError:
            pass
        deadline = time.monotonic() + 3
        while server.counters()[1] == 0 and time.monotonic() < deadline:
            time.sleep(0.05)
        self.assertEqual(server.counters()[1], 1)
        self.assertTrue(self.https_get(server).startswith(b"HTTP/1.0 200"))


if __name__ == "__main__":
    unittest.main()
