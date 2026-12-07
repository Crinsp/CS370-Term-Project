#!/usr/bin/env bash
# Install, enable, restart and health-check every deployable cs370 user unit.
# Called by deploy.sh on each published release; safe to re-run.
# Usage: scripts/install-units.sh <repo> <venv>
#
# A unit in systemd/ is deployable iff it contains the exact line
#   # cs370-deploy: user
# Opt-in on purpose: cs370-durability.service is a root unit that forces
# unclean reboots, so it must never be picked up just by existing. A new
# service (e.g. the supervisor once it is real) deploys by adding a unit
# file with that line -- no change here needed.
#
# Placeholders substituted in each unit: @CS370_REPO@ -> <repo>,
# @CS370_VENV@ -> <venv>. A previously deployed unit (one carrying the
# marker) that is no longer in the repo is disabled and removed; units
# without the marker are never touched.
#
# Health check: CS370_SETTLE_S seconds after the restarts, every unit must
# be active and must not have been auto-restarted by systemd in between
# (a crash loop with Restart=on-failure can look "active" between tries).
#
# Overrides (for tests/install_units_test.sh): CS370_SYSTEMCTL (default
# "systemctl --user"), CS370_JOURNALCTL (default "journalctl"; the Pi keeps
# no per-user journal, so logs are read with --user-unit from the system
# journal, which gerritt can read as a member of adm),
# CS370_UNIT_DIR (default ~/.config/systemd/user), CS370_SETTLE_S (default 10).
set -euo pipefail

MARKER='# cs370-deploy: user'
USAGE='usage: install-units.sh <repo> <venv>'
repo="${1:?$USAGE}"
venv="${2:?$USAGE}"
unit_dir="${CS370_UNIT_DIR:-${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user}"
settle="${CS370_SETTLE_S:-10}"
read -r -a sysctl <<< "${CS370_SYSTEMCTL:-systemctl --user}"
read -r -a jctl <<< "${CS370_JOURNALCTL:-journalctl}"

die() { echo "install-units: $*" >&2; exit 1; }

# The paths go into a sed replacement; reject the characters that would
# change its meaning rather than escape them.
for p in "$repo" "$venv"; do
    case "$p" in
        *'|'* | *'&'* | *'\'*) die "path '$p' contains | & or \\, refusing" ;;
    esac
done
[ -d "$repo/systemd" ] || die "$repo/systemd: no such directory"
mkdir -p "$unit_dir" || die "cannot create $unit_dir"

# 1. Install the marked units.
wanted=()
for src in "$repo"/systemd/cs370-*.service; do
    [ -e "$src" ] || continue
    grep -qxF "$MARKER" "$src" || continue
    name="$(basename "$src")"
    tmp="$unit_dir/.$name.tmp"
    sed -e "s|@CS370_REPO@|$repo|g" -e "s|@CS370_VENV@|$venv|g" "$src" > "$tmp" \
        || die "$name: writing $tmp failed"
    mv -f "$tmp" "$unit_dir/$name" || die "$name: installing into $unit_dir failed"
    wanted+=("$name")
done
[ "${#wanted[@]}" -gt 0 ] || die "no unit in $repo/systemd carries '$MARKER'"

is_wanted() {
    local w
    for w in "${wanted[@]}"; do [ "$w" = "$1" ] && return 0; done
    return 1
}

# 2. Prune units we deployed earlier that the repo no longer has.
for old in "$unit_dir"/cs370-*.service; do
    [ -e "$old" ] || continue
    name="$(basename "$old")"
    grep -qxF "$MARKER" "$old" || continue
    is_wanted "$name" && continue
    "${sysctl[@]}" disable --now "$name" || die "$name: disable failed while pruning"
    rm -f "$old" || die "$name: removing $old failed"
    echo "removed $name (no longer in the repo)"
done

# 3. Enable and restart. A failure here does not stop the loop: rsync has
# already replaced every binary, so stopping early would leave the units
# after it running the old release's code (issue #86). Every unit is
# attempted; failures are reported by the health check and fail the run.
"${sysctl[@]}" daemon-reload || die "daemon-reload failed"
declare -a restarts0=()
for name in "${wanted[@]}"; do
    n0='?'
    if ! "${sysctl[@]}" enable "$name"; then
        echo "install-units: $name: enable failed" >&2
    elif ! "${sysctl[@]}" restart "$name"; then
        echo "install-units: $name: restart failed" >&2
    elif ! n0="$("${sysctl[@]}" show -p NRestarts --value "$name")"; then
        echo "install-units: $name: reading NRestarts failed" >&2
        n0='?'
    else
        echo "restarted $name"
    fi
    restarts0+=("$n0")
done

# 4. Health check. A unit whose enable/restart failed above has '?' as its
# starting NRestarts and is always reported unhealthy.
sleep "$settle"
bad=0
i=0
for name in "${wanted[@]}"; do
    state="$("${sysctl[@]}" is-active "$name" || true)"
    n1="$("${sysctl[@]}" show -p NRestarts --value "$name" || echo '?')"
    if [ "${restarts0[$i]}" = '?' ] || [ "$state" != "active" ] || [ "$n1" != "${restarts0[$i]}" ]; then
        echo "UNHEALTHY $name: state=$state restarts ${restarts0[$i]}->$n1" >&2
        "${jctl[@]}" --user-unit="$name" -n 30 --no-pager >&2 || true
        bad=1
    else
        echo "healthy $name"
    fi
    i=$((i + 1))
done
[ "$bad" -eq 0 ] || die "one or more units are unhealthy (see above)"
