"""python -m dashboard: runs the LAN-only web dashboard.

Env vars:
  CS370_DASHBOARD_PASSWORD  required (dashboard/auth.py); the app refuses to
                            start without it.
  CS370_DASHBOARD_HOST      default 0.0.0.0 -- see the bind-address note
                            below.
  CS370_DASHBOARD_PORT      default 8080 (no root needed, unlike port 80).
  CS370_DASHBOARD_TLS_CERT  with CS370_DASHBOARD_TLS_KEY: serve HTTPS with
  CS370_DASHBOARD_TLS_KEY   this PEM certificate and key (issue #96; the
                            unit points them at the self-signed pair
                            deploy.sh makes). Both unset: plain HTTP (dev
                            PCs, tests). One set, or unloadable: exit 1.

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
server cleanly (shutdown(), not a bare app.run() under systemd's default
SIGTERM, which died by signal) and exit 0.

Server: dashboard/httpd.py's BoundedWSGIServer, not Werkzeug's
development server (issue #94): a fixed number of worker threads, a
timeout on every connection, and the heartbeat reports how many
connections were dropped or failed.
"""
import os
import resource
import signal
import ssl
import sys
import threading

from dashboard.auth import ConfigError
from dashboard.httpd import BoundedWSGIServer
from dashboard.server import create_app

HEARTBEAT_S = 30.0  # CLAUDE.md: heartbeat within 60s
SERVE_POLL_S = 0.5  # how often serve_forever() wakes to check for shutdown()


def _heartbeat(pid: int, port: int, server: BoundedWSGIServer) -> None:
    dropped, errors = server.counters()
    scheme = "https" if server.ssl_context is not None else "http"
    # Peak RSS (ru_maxrss): climbs monotonically on a leak, which is exactly
    # what a 48-hour heartbeat needs to catch. The soak itself runs on the
    # Pi (Linux, already KB), but this dashboard also runs off the Pi for
    # dev (CLAUDE.md), where ru_maxrss is bytes on macOS -- normalize so the
    # field means the same thing everywhere it's read.
    rss_raw = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    rss_kb = rss_raw // 1024 if sys.platform == "darwin" else rss_raw
    print(f"dashboard alive pid={pid} port={port} {scheme} dropped={dropped} "
          f"conn_errors={errors} rss_kb={rss_kb}", flush=True)


def _tls_context() -> ssl.SSLContext | None:
    """The server-side TLS context from CS370_DASHBOARD_TLS_CERT/_KEY, None
    for plain HTTP. Raises ValueError (one variable set without the other)
    or OSError/ssl.SSLError (the files can't be loaded)."""
    cert = os.environ.get("CS370_DASHBOARD_TLS_CERT", "")
    key = os.environ.get("CS370_DASHBOARD_TLS_KEY", "")
    if not cert and not key:
        return None
    if not cert or not key:
        raise ValueError("set both CS370_DASHBOARD_TLS_CERT and CS370_DASHBOARD_TLS_KEY, or neither")
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.minimum_version = ssl.TLSVersion.TLSv1_2
    ctx.load_cert_chain(cert, key)
    return ctx


def main() -> int:
    try:
        app = create_app()
    except ConfigError as e:
        print(f"dashboard: {e}", file=sys.stderr)
        return 1

    try:
        tls = _tls_context()
    except (ValueError, OSError, ssl.SSLError) as e:
        print(f"dashboard: TLS: {e}", file=sys.stderr)
        return 1
    if tls is not None:
        # The session cookie (and with it the login) never travels over
        # plain HTTP.
        app.config["SESSION_COOKIE_SECURE"] = True

    host = os.environ.get("CS370_DASHBOARD_HOST", "0.0.0.0")
    port_s = os.environ.get("CS370_DASHBOARD_PORT", "8080")
    try:
        port = int(port_s)
    except ValueError:
        print(f"dashboard: CS370_DASHBOARD_PORT={port_s!r} is not an integer", file=sys.stderr)
        return 1

    try:
        # werkzeug's own BaseWSGIServer already catches a bind failure
        # (port in use, bad host, permission denied) and exits 1 with its
        # own message -- this is a second net around that, since relying on
        # a dependency's internal behavior to satisfy CLAUDE.md's "every
        # syscall's error path handled and logged" would be fragile.
        server = BoundedWSGIServer(host, port, app, tls=tls)
    except OSError as e:
        print(f"dashboard: cannot bind {host}:{port}: {e}", file=sys.stderr)
        return 1
    stop = threading.Event()
    signal.signal(signal.SIGTERM, lambda *_: stop.set())
    signal.signal(signal.SIGINT, lambda *_: stop.set())
    signal.signal(signal.SIGUSR1, lambda *_: _heartbeat(os.getpid(), port, server))

    serving = threading.Thread(target=server.serve_forever,
                                kwargs={"poll_interval": SERVE_POLL_S}, daemon=True)
    serving.start()

    _heartbeat(os.getpid(), port, server)
    while not stop.wait(timeout=HEARTBEAT_S):
        _heartbeat(os.getpid(), port, server)

    server.shutdown()
    server.server_close()
    serving.join()
    return 0


if __name__ == "__main__":
    sys.exit(main())
