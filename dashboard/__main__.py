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
interface, Tailscale included -- fine for a private, authenticated VPN the
team controls, but worth confirming against CLAUDE.md's "LAN only" wording
with the team (see the scratch contradictions note from this session).
Set CS370_DASHBOARD_HOST to the Pi's specific LAN IP to restrict it.
"""
import os
import sys

from dashboard.auth import ConfigError
from dashboard.server import create_app


def main() -> int:
    try:
        app = create_app()
    except ConfigError as e:
        print(f"dashboard: {e}", file=sys.stderr)
        return 1
    host = os.environ.get("CS370_DASHBOARD_HOST", "0.0.0.0")
    port = int(os.environ.get("CS370_DASHBOARD_PORT", "8080"))
    app.run(host=host, port=port, debug=False, threaded=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
