#!/usr/bin/env bash
# Runs on the Pi from /srv/cs370 whenever a release is published, after the
# workflow has built the C core (build/) and synced it here.
set -euo pipefail

# Kept outside /srv/cs370 because the deploy rsync --delete would wipe it.
VENV="$HOME/.local/share/cs370/venv"

./scripts/setup-venv.sh "$VENV"

# Check the code imports cleanly. This doesn't touch the GPIO pins, so it won't
# clash with anyone testing on the hardware.
"$VENV/bin/python" -c "import sensors.hardware"

# The runner is a system service, so its environment has no
# XDG_RUNTIME_DIR; systemctl --user needs it to find the user manager
# (lingering keeps that manager running with nobody logged in).
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"

# Label what is on disk now, before anything below can fail.
echo "${GITHUB_REF_NAME:-unknown}" > VERSION

# Dashboard secrets live outside /srv/cs370 (rsync --delete) and out of git.
# Generated once on first deploy, never overwritten, never printed (the
# Actions log is visible to anyone with repo access). The end user reads or
# changes the password on the Pi; see README "Dashboard password".
DASH_ENV="$HOME/.config/cs370/dashboard.env"
if [ ! -f "$DASH_ENV" ]; then
    mkdir -p "$(dirname "$DASH_ENV")"
    ( umask 077
      "$VENV/bin/python" -c 'import secrets
print("CS370_DASHBOARD_PASSWORD=" + secrets.token_urlsafe(12))
print("CS370_DASHBOARD_SECRET=" + secrets.token_hex(32))' > "$DASH_ENV.tmp"
      mv "$DASH_ENV.tmp" "$DASH_ENV" )
    echo "generated a dashboard password in $DASH_ENV on the Pi (not shown here)"
fi

# Install, enable, restart and health-check every unit in systemd/ that
# opts in with "# cs370-deploy: user". Fails the deploy if any is unhealthy.
./scripts/install-units.sh "$(pwd)" "$VENV"

echo "Deployed ${GITHUB_REF_NAME:-unknown} (${GITHUB_SHA:-unknown}) at $(date)"
