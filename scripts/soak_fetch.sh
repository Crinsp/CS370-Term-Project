#!/usr/bin/env bash
# Copies a finished soak run off the Pi into docs/evidence/soak-<run>/, byte
# for byte, and checks it against the SHA256SUMS written on the Pi, so the
# submitted logs are provably the raw, unedited ones (spec section 12).
#
#   scripts/soak_fetch.sh [run-name]       default: the Pi's ~/cs370-soak/latest
#
# CS370_PI (default gerritt@piewing) picks the Pi; over Tailscale before the
# rename back to piewing, use CS370_PI=gerritt@100.89.1.35.
set -euo pipefail

PI="${CS370_PI:-gerritt@piewing}"
REPO="$(cd "$(dirname "$0")/.." && pwd)"
run="${1:-}"

if [ -z "$run" ]; then
  run=$(ssh "$PI" 'basename "$(readlink -f ~/cs370-soak/latest)"')
fi
case "$run" in *[!0-9TZ]*|"") echo "soak_fetch: bad run name: $run" >&2; exit 1;; esac

if ssh "$PI" "test -f ~/cs370-soak/$run/RUNNING"; then
  echo "soak_fetch: $run is still running on the Pi; stop it first (scripts/soak.sh stop)" >&2
  exit 1
fi

dest="$REPO/docs/evidence/soak-$run"
[ ! -e "$dest" ] || { echo "soak_fetch: $dest already exists; not overwriting evidence" >&2; exit 1; }
mkdir -p "$dest"
scp -q "$PI:cs370-soak/$run.tar.gz" "$dest.tar.gz.part"
tar -C "$dest" --strip-components=1 -xzf "$dest.tar.gz.part"
rm "$dest.tar.gz.part"

(cd "$dest" && shasum -a 256 -c SHA256SUMS)
echo "fetched and verified: $dest"
echo "summary: $dest/summary.txt"
