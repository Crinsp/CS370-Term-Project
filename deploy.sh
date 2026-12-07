#!/usr/bin/env bash
# Runs on the Pi from /srv/cs370 whenever a release is published.
set -euo pipefail

# Kept outside /srv/cs370 because the deploy rsync --delete would wipe it.
VENV="$HOME/.local/share/cs370/venv"

./scripts/setup-venv.sh "$VENV"

# Check the code imports cleanly. This doesn't touch the GPIO pins, so it won't
# clash with anyone testing on the hardware.
"$VENV/bin/python" -c "import sensors.hardware"

# Restart whichever of the real cs370-*.service user units (systemd/) are
# installed. cs370-durability.service is a root-owned oneshot boot-time
# test, not a long-running app, so it is not in this list.
for svc in cs370-dashboard cs370-hub cs370-store cs370-rollup \
           cs370-sensord-dht cs370-sensord-light; do
    if systemctl --user cat "$svc.service" >/dev/null 2>&1; then
        systemctl --user restart "$svc.service"
        echo "restarted $svc.service"
    fi
done

echo "${GITHUB_REF_NAME:-unknown}" > VERSION
echo "Deployed ${GITHUB_REF_NAME:-unknown} (${GITHUB_SHA:-unknown}) at $(date)"
