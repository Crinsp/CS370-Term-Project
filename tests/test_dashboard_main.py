"""dashboard/__main__.py: the supervisability requirements in CLAUDE.md
(clean exit codes, logged syscall failures, a heartbeat within 60s of
start, a clean exit on SIGTERM). Runs the real `python -m dashboard`
process rather than importing main() directly, since the behavior under
test is signal handling and process exit codes.
"""
import os
import selectors
import shutil
import signal
import socket
import ssl
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.error
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    """Stops urllib from following the redirect after a successful login,
    so the test can read that response's own headers (the Set-Cookie)."""

    def redirect_request(self, *a, **kw):
        return None


def _free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def _run(env: dict, timeout: float = 10) -> subprocess.CompletedProcess:
    full_env = {"PATH": os.environ.get("PATH", "")}
    full_env.update(env)
    return subprocess.run([sys.executable, "-m", "dashboard"], cwd=REPO, env=full_env,
                           capture_output=True, text=True, timeout=timeout)


def _wait_for_line(stream, timeout: float) -> str:
    sel = selectors.DefaultSelector()
    sel.register(stream, selectors.EVENT_READ)
    deadline = time.monotonic() + timeout
    try:
        while time.monotonic() < deadline:
            if sel.select(timeout=max(0.0, deadline - time.monotonic())):
                line = stream.readline()
                if line:
                    return line
        raise TimeoutError("no output within timeout")
    finally:
        sel.close()


class StartupFailureTests(unittest.TestCase):
    """Every startup syscall/parse failure gets a defined nonzero exit and
    a logged dashboard: ... line, instead of a raw traceback."""

    def test_missing_password_exits_1_with_a_logged_reason(self):
        result = _run({})
        self.assertEqual(result.returncode, 1)
        self.assertIn("dashboard:", result.stderr)

    def test_bad_port_exits_1_with_a_logged_reason(self):
        result = _run({"CS370_DASHBOARD_PASSWORD": "x-long-enough-pw", "CS370_DASHBOARD_PORT": "notanumber"})
        self.assertEqual(result.returncode, 1)
        self.assertIn("dashboard:", result.stderr)
        self.assertIn("CS370_DASHBOARD_PORT", result.stderr)

    def test_port_already_in_use_exits_1_with_a_logged_reason(self):
        # werkzeug's own BaseWSGIServer catches the bind OSError itself,
        # prints a clear message and calls sys.exit(1) before it ever
        # reaches our try/except around make_server() -- this covers the
        # "cannot bind" branch for the one OSError werkzeug doesn't let
        # propagate; it is still a clean, logged, nonzero exit.
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as hog:
            hog.bind(("127.0.0.1", 0))
            hog.listen(1)
            port = hog.getsockname()[1]
            result = _run({"CS370_DASHBOARD_PASSWORD": "x-long-enough-pw", "CS370_DASHBOARD_HOST": "127.0.0.1",
                            "CS370_DASHBOARD_PORT": str(port)})
        self.assertEqual(result.returncode, 1)
        self.assertIn("in use", result.stderr)


class RunningProcessTests(unittest.TestCase):
    def setUp(self):
        self.port = _free_port()
        self.proc = subprocess.Popen(
            [sys.executable, "-m", "dashboard"], cwd=REPO,
            env={"PATH": os.environ.get("PATH", ""), "CS370_DASHBOARD_PASSWORD": "x-long-enough-pw",
                 "CS370_DASHBOARD_HOST": "127.0.0.1", "CS370_DASHBOARD_PORT": str(self.port)},
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.addCleanup(self._cleanup)

    def _cleanup(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait(timeout=5)
        self.proc.stdout.close()
        self.proc.stderr.close()

    def test_heartbeat_within_60s_of_start(self):
        line = _wait_for_line(self.proc.stdout, timeout=10)
        self.assertIn("dashboard alive", line)
        # 48h soak: memory in every heartbeat, not just event counts.
        self.assertIn("rss_kb=", line)

    def test_sigusr1_prints_a_heartbeat_now(self):
        _wait_for_line(self.proc.stdout, timeout=10)  # the start-up one
        self.proc.send_signal(signal.SIGUSR1)
        line = _wait_for_line(self.proc.stdout, timeout=10)
        self.assertIn("dashboard alive", line)

    def test_sigterm_exits_cleanly_with_code_0(self):
        _wait_for_line(self.proc.stdout, timeout=10)  # wait until it's actually serving
        self.proc.send_signal(signal.SIGTERM)
        returncode = self.proc.wait(timeout=10)
        self.assertEqual(returncode, 0)

    def test_plain_http_cookie_is_not_marked_secure(self):
        # The counterpart to TlsConfigTests.test_serves_https_with_a_secure_cookie:
        # SESSION_COOKIE_SECURE must stay off when nothing asked for TLS, or a
        # plain-HTTP dev/test setup would send a cookie no plain-HTTP request
        # can ever return.
        _wait_for_line(self.proc.stdout, timeout=10)
        req = urllib.request.Request(f"http://127.0.0.1:{self.port}/login", method="POST",
                                     data=b"password=x-long-enough-pw")
        opener = urllib.request.build_opener(_NoRedirect())
        try:
            resp = opener.open(req, timeout=10)
        except urllib.error.HTTPError as e:  # the 302 after a correct login
            resp = e
        self.assertEqual(resp.status, 302)
        cookie = resp.headers.get("Set-Cookie", "")
        self.assertNotIn("Secure", cookie)


class TlsConfigTests(unittest.TestCase):
    """Issue #96: CS370_DASHBOARD_TLS_CERT/_KEY. A misconfiguration exits 1
    with a logged reason instead of silently serving plain HTTP."""

    def test_only_one_tls_variable_exits_1(self):
        result = _run({"CS370_DASHBOARD_PASSWORD": "x-long-enough-pw",
                       "CS370_DASHBOARD_TLS_CERT": "/nonexistent/cert.pem"})
        self.assertEqual(result.returncode, 1)
        self.assertIn("TLS", result.stderr)

    def test_unloadable_files_exit_1(self):
        result = _run({"CS370_DASHBOARD_PASSWORD": "x-long-enough-pw",
                       "CS370_DASHBOARD_TLS_CERT": "/nonexistent/cert.pem",
                       "CS370_DASHBOARD_TLS_KEY": "/nonexistent/key.pem"})
        self.assertEqual(result.returncode, 1)
        self.assertIn("dashboard: TLS:", result.stderr)

    @unittest.skipUnless(shutil.which("openssl"), "needs openssl to make a test certificate")
    def test_serves_https_with_a_secure_cookie(self):
        from tests.test_dashboard_httpd import client_context, make_cert
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        cert, key = make_cert(tmp.name)
        port = _free_port()
        proc = subprocess.Popen(
            [sys.executable, "-m", "dashboard"], cwd=REPO,
            env={"PATH": os.environ.get("PATH", ""), "CS370_DASHBOARD_PASSWORD": "x-long-enough-pw",
                 "CS370_DASHBOARD_HOST": "127.0.0.1", "CS370_DASHBOARD_PORT": str(port),
                 "CS370_DASHBOARD_TLS_CERT": cert, "CS370_DASHBOARD_TLS_KEY": key},
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

        def cleanup():
            proc.terminate()
            proc.wait(timeout=10)
            proc.stdout.close()
            proc.stderr.close()
        self.addCleanup(cleanup)
        self.assertIn("https", _wait_for_line(proc.stdout, timeout=10))
        req = urllib.request.Request(f"https://127.0.0.1:{port}/login", method="POST",
                                     data=b"password=x-long-enough-pw")
        opener = urllib.request.build_opener(
            urllib.request.HTTPSHandler(context=client_context()), _NoRedirect())
        try:
            resp = opener.open(req, timeout=10)
        except urllib.error.HTTPError as e:  # the 302 after a correct login
            resp = e
        self.assertEqual(resp.status, 302)
        cookie = resp.headers.get("Set-Cookie", "")
        self.assertIn("Secure", cookie)


if __name__ == "__main__":
    unittest.main()
