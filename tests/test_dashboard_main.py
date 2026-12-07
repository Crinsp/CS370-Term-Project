"""dashboard/__main__.py: the supervisability requirements in CLAUDE.md
(clean exit codes, logged syscall failures, a heartbeat within 60s of
start, a clean exit on SIGTERM). Runs the real `python -m dashboard`
process rather than importing main() directly, since the behavior under
test is signal handling and process exit codes.
"""
import os
import selectors
import signal
import socket
import subprocess
import sys
import threading
import time
import unittest
from pathlib import Path

from dashboard import __main__ as dashboard_main

REPO = Path(__file__).resolve().parent.parent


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
        result = _run({"CS370_DASHBOARD_PASSWORD": "x", "CS370_DASHBOARD_PORT": "notanumber"})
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
            result = _run({"CS370_DASHBOARD_PASSWORD": "x", "CS370_DASHBOARD_HOST": "127.0.0.1",
                            "CS370_DASHBOARD_PORT": str(port)})
        self.assertEqual(result.returncode, 1)
        self.assertIn("in use", result.stderr)


class _DeadThread:
    def is_alive(self) -> bool:
        return False


class _AliveThread:
    def is_alive(self) -> bool:
        return True


class SuperviseTests(unittest.TestCase):
    """Unit tests on _supervise() directly (not a subprocess): a real
    serve_forever() thread is slow and awkward to kill deliberately from
    outside, so a fake with just is_alive() stands in for it."""

    def test_exits_1_and_logs_if_the_serving_thread_dies(self):
        stop = threading.Event()  # never set: only the dead thread should end the loop
        code = dashboard_main._supervise(_DeadThread(), stop, pid=1, port=1)
        self.assertEqual(code, 1)

    def test_exits_0_on_stop_while_the_thread_is_still_alive(self):
        stop = threading.Event()
        stop.set()
        code = dashboard_main._supervise(_AliveThread(), stop, pid=1, port=1)
        self.assertEqual(code, 0)


class RunningProcessTests(unittest.TestCase):
    def setUp(self):
        self.port = _free_port()
        self.proc = subprocess.Popen(
            [sys.executable, "-m", "dashboard"], cwd=REPO,
            env={"PATH": os.environ.get("PATH", ""), "CS370_DASHBOARD_PASSWORD": "x",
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


if __name__ == "__main__":
    unittest.main()
