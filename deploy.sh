#!/usr/bin/env bash
# Runs on the Pi from /srv/cs370 whenever a release is published, after the
# workflow has built the C core (build/) and synced it here.
set -euo pipefail

# Kept outside /srv/cs370 because the deploy rsync --delete would wipe it.
VENV="$HOME/.local/share/cs370/venv"

# VERSION names the last release that passed its health check; it is only
# written once install-units.sh succeeds (issue #87). If anything below
# fails, VERSION.failed names the release now on disk that did not come up
# healthy. deploy.yml's rsync excludes both files so they survive the sync.
TAG="${GITHUB_REF_NAME:-unknown}"
trap 'rc=$?; if [ "$rc" -ne 0 ]; then echo "$TAG" > VERSION.failed; fi' EXIT

./scripts/setup-venv.sh "$VENV"

# Check the code imports cleanly. This import doesn't touch the GPIO pins,
# but install-units.sh below DOES restart cs370-sensord-dht/-light, so a
# release will restart a sensor unit someone stopped to test by hand from
# ~/dev/<name> (README "Testing hardware"; issue #88).
"$VENV/bin/python" -c "import sensors.hardware"

# The runner is a system service, so its environment has no
# XDG_RUNTIME_DIR; systemctl --user needs it to find the user manager
# (lingering keeps that manager running with nobody logged in).
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"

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

echo "$TAG" > VERSION
rm -f VERSION.failed

echo "Deployed $TAG (${GITHUB_SHA:-unknown}) at $(date)"
