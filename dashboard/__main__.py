"""python -m dashboard: runs the LAN-only web dashboard.

Env vars:
  CS370_DASHBOARD_PASSWORD  required (dashboard/auth.py); the app refuses to
                            start without it.
  CS370_DASHBOARD_HOST      default 0.0.0.0 -- see the bind-address note
                            below.
  CS370_DASHBOARD_PORT      default 8080 (no root needed, unlike port 80).

Bind address: this Pi also runs Tailscale for the team's own remote dev
access (README.md), a separate interface from the home LAN Koba's dashboard
is meant to serve. Binding 0.0.0.0 (the default) listens on every
interface, Tailscale included. Decided with the team: this is intentional,
not a CLAUDE.md "LAN only" violation -- the dashboard itself makes no
outbound calls and still works with the cable unplugged, so exposure over
Tailscale is opt-in remote access the end user (Rose) can set up herself if
she wants it, not something the product initiates. Set
CS370_DASHBOARD_HOST to the Pi's specific LAN IP instead if a deployment
wants to exclude the Tailscale interface.

Supervisable like the C daemons (CLAUDE.md: clean exit codes, heartbeat
within 60s of start): a heartbeat line prints at start, every
HEARTBEAT_S, and on SIGUSR1 -- same convention as src/hub, src/store,
src/sensord, src/rollup ("<name> alive ..."). SIGTERM/SIGINT stop the
server cleanly (werkzeug's shutdown(), not a bare app.run() under
systemd's default SIGTERM, which died by signal) and exit 0.
"""
import os
import signal
import sys
import threading
import time

from werkzeug.serving import make_server

from dashboard.auth import ConfigError
from dashboard.server import create_app

HEARTBEAT_S = 30.0  # CLAUDE.md: heartbeat within 60s
SERVE_POLL_S = 0.5  # how often serve_forever() wakes to check for shutdown()
MAIN_POLL_S = 1.0  # how often the loop below notices stop or a dead serving thread


def _heartbeat(pid: int, port: int) -> None:
    print(f"dashboard alive pid={pid} port={port}", flush=True)


def _supervise(serving: threading.Thread, stop: threading.Event, pid: int, port: int) -> int:
    """Prints a heartbeat at start and every HEARTBEAT_S, until stop is set
    (a clean exit, code 0) or the serving thread dies first (exit 1,
    logged) -- without this check the loop would keep claiming "alive"
    on a dashboard that has quietly stopped serving, which is worse than
    no heartbeat at all for anything supervising this process."""
    _heartbeat(pid, port)
    next_heartbeat = time.monotonic() + HEARTBEAT_S
    while not stop.is_set():
        if not serving.is_alive():
            print("dashboard: serving thread died; exiting", file=sys.stderr)
            return 1
        if time.monotonic() >= next_heartbeat:
            _heartbeat(pid, port)
            next_heartbeat = time.monotonic() + HEARTBEAT_S
        stop.wait(timeout=MAIN_POLL_S)
    return 0


def main() -> int:
    try:
        app = create_app()
    except ConfigError as e:
        print(f"dashboard: {e}", file=sys.stderr)
        return 1

    host = os.environ.get("CS370_DASHBOARD_HOST", "0.0.0.0")
    port_s = os.environ.get("CS370_DASHBOARD_PORT", "8080")
    try:
        port = int(port_s)
    except ValueError:
        print(f"dashboard: CS370_DASHBOARD_PORT={port_s!r} is not an integer", file=sys.stderr)
        return 1

    try:
        # werkzeug already exits 1 itself on most bind failures; this is a
        # backstop, not relied on as the only handling.
        server = make_server(host, port, app, threaded=True)
    except OSError as e:
        print(f"dashboard: cannot bind {host}:{port}: {e}", file=sys.stderr)
        return 1
    stop = threading.Event()
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    signal.signal(signal.SIGINT, lambda *_: stop.set())
    signal.signal(signal.SIGUSR1, lambda *_: _heartbeat(os.getpid(), port))

    serving = threading.Thread(target=server.serve_forever,
                                kwargs={"poll_interval": SERVE_POLL_S}, daemon=True)
    serving.start()

    code = _supervise(serving, stop, os.getpid(), port)

    server.shutdown()
    server.server_close()
    serving.join()
    return code


if __name__ == "__main__":
    sys.exit(main())
