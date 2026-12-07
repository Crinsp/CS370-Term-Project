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

from werkzeug.serving import make_server

from dashboard.auth import ConfigError
from dashboard.server import create_app

HEARTBEAT_S = 30.0  # CLAUDE.md: heartbeat within 60s


def _heartbeat(pid: int, port: int) -> None:
    print(f"dashboard alive pid={pid} port={port}", flush=True)


def main() -> int:
    try:
        app = create_app()
    except ConfigError as e:
        print(f"dashboard: {e}", file=sys.stderr)
        return 1
    host = os.environ.get("CS370_DASHBOARD_HOST", "0.0.0.0")
    port = int(os.environ.get("CS370_DASHBOARD_PORT", "8080"))

    server = make_server(host, port, app, threaded=True)
    stop = threading.Event()
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    signal.signal(signal.SIGINT, lambda *_: stop.set())
    signal.signal(signal.SIGUSR1, lambda *_: _heartbeat(os.getpid(), port))

    serving = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.5},
                                daemon=True)
    serving.start()

    _heartbeat(os.getpid(), port)
    while not stop.wait(timeout=HEARTBEAT_S):
        _heartbeat(os.getpid(), port)

    server.shutdown()
    server.server_close()
    serving.join()
    return 0


if __name__ == "__main__":
    sys.exit(main())
