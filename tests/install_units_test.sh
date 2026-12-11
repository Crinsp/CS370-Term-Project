#!/usr/bin/env bash
# Tests scripts/install-units.sh (the release deploy's unit installer)
# against the repo's real systemd/ directory, with systemctl/journalctl
# replaced by stubs via CS370_SYSTEMCTL / CS370_JOURNALCTL and a throwaway
# CS370_UNIT_DIR -- nothing here touches a real systemd instance.
#
# Covers: only marker-carrying units install (durability never does),
# placeholders are substituted, every unit is enabled and restarted,
# stale deployed units are pruned while unmarked ones are left alone, a
# failing systemctl fails the script, one unit's failed restart still
# restarts the rest (#86), no unit comment names a literal placeholder
# (#89), and the health check catches an inactive unit and a
# crash-looping one.
#
# Run: bash tests/install_units_test.sh
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SCRIPT="$REPO/scripts/install-units.sh"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

fail() { echo "FAIL: $1" >&2; exit 1; }

# Stub systemctl: logs every call; behaviour driven by files in $WORK.
#   $WORK/fail_on   -- if it holds a verb, that verb exits 1
#   $WORK/fail_unit -- "restart <that unit>" exits 1 (other units succeed)
#   $WORK/inactive  -- unit name reported as "failed" by is-active
#   $WORK/looping   -- unit name whose NRestarts grows on every show
cat > "$WORK/systemctl" <<EOF
#!/usr/bin/env bash
echo "\$*" >> "$WORK/calls"
[ -f "$WORK/fail_on" ] && [ "\$1" = "\$(cat "$WORK/fail_on")" ] && exit 1
[ -f "$WORK/fail_unit" ] && [ "\$1" = restart ] && [ "\$2" = "\$(cat "$WORK/fail_unit")" ] && exit 1
case "\$1" in
    is-active)
        if [ -f "$WORK/inactive" ] && [ "\$2" = "\$(cat "$WORK/inactive")" ]; then
            echo failed; exit 3
        fi
        echo active ;;
    show)
        name="\${@: -1}"
        if [ -f "$WORK/looping" ] && [ "\$name" = "\$(cat "$WORK/looping")" ]; then
            n=\$(cat "$WORK/nr" 2>/dev/null || echo 0); n=\$((n + 1)); echo "\$n" > "$WORK/nr"; echo "\$n"
        else
            echo 0
        fi ;;
esac
exit 0
EOF
cat > "$WORK/journalctl" <<EOF
#!/usr/bin/env bash
echo "journal for \$*"
EOF
chmod +x "$WORK/systemctl" "$WORK/journalctl"

UNITS="$WORK/units"
run() {
    CS370_SYSTEMCTL="$WORK/systemctl" CS370_JOURNALCTL="$WORK/journalctl" \
    CS370_UNIT_DIR="$UNITS" CS370_SETTLE_S=0 \
        bash "$SCRIPT" "$REPO" /opt/venv > "$WORK/out" 2>&1
}
reset() { rm -rf "$UNITS" "$WORK/calls" "$WORK/fail_on" "$WORK/fail_unit" "$WORK/inactive" "$WORK/looping" "$WORK/nr"; }

expected=$(cd "$REPO/systemd" && grep -lxF '# cs370-deploy: user' cs370-*.service | sort)
[ -n "$expected" ] || fail "no unit in systemd/ carries the deploy marker"

# --- 1. fresh install
reset
run || fail "fresh install exited nonzero: $(cat "$WORK/out")"
installed=$(cd "$UNITS" && ls cs370-*.service | sort)
[ "$installed" = "$expected" ] || fail "installed units differ from marked units: got '$installed'"
[ ! -e "$UNITS/cs370-durability.service" ] || fail "durability unit was installed"
for u in $expected; do
    grep -q '@CS370_' "$UNITS/$u" && fail "$u still has a placeholder"
    grep -qxF "enable $u" "$WORK/calls" || fail "$u not enabled"
    grep -qxF "restart $u" "$WORK/calls" || fail "$u not restarted"
    grep -q "^healthy $u" "$WORK/out" || fail "$u not reported healthy"
done
grep -q "ExecStart=$REPO/build/hub" "$UNITS/cs370-hub.service" || fail "hub ExecStart not substituted"
grep -q "ExecStart=/opt/venv/bin/python" "$UNITS/cs370-dashboard.service" || fail "dashboard venv not substituted"
grep -qxF daemon-reload "$WORK/calls" || fail "no daemon-reload"
# Issue #89: sed rewrites the whole file, so a literal placeholder in a
# comment would come out garbled in the installed copy.
for u in $expected; do
    grep -E '^[[:space:]]*#' "$REPO/systemd/$u" | grep -q '@CS370_' \
        && fail "$u names a literal @CS370_ placeholder in a comment"
done

# --- 2. prune: a stale marked unit goes, an unmarked hand-installed one stays
printf '[Service]\nExecStart=/bin/true\n# cs370-deploy: user\n' > "$UNITS/cs370-gone.service"
printf '[Service]\nExecStart=/bin/true\n' > "$UNITS/cs370-mine.service"
rm -f "$WORK/calls"
run || fail "re-run exited nonzero: $(cat "$WORK/out")"
[ ! -e "$UNITS/cs370-gone.service" ] || fail "stale marked unit not removed"
grep -qxF "disable --now cs370-gone.service" "$WORK/calls" || fail "stale unit not disabled"
[ -e "$UNITS/cs370-mine.service" ] || fail "unmarked unit was removed"
grep -q "cs370-mine" "$WORK/calls" && fail "unmarked unit was touched"

# --- 3. a failing systemctl fails the script
reset; echo restart > "$WORK/fail_on"
run && fail "restart failure did not fail the script"
grep -q "restart failed" "$WORK/out" || fail "restart failure not named: $(cat "$WORK/out")"

# --- 4. health check: inactive unit
reset; echo cs370-store.service > "$WORK/inactive"
run && fail "inactive unit did not fail the script"
grep -q "UNHEALTHY cs370-store.service" "$WORK/out" || fail "inactive unit not reported"
grep -q "journal for --user-unit=cs370-store.service" "$WORK/out" || fail "journal not shown for unhealthy unit"

# --- 5. health check: crash loop (NRestarts grew during the settle)
reset; echo cs370-hub.service > "$WORK/looping"
run && fail "crash-looping unit did not fail the script"
grep -q "UNHEALTHY cs370-hub.service" "$WORK/out" || fail "crash loop not reported"

# --- 6. one unit's restart fails: every later unit is still restarted
# (issue #86: stopping at the first failure left daemons on mixed versions)
first=$(echo "$expected" | head -n1)
reset; echo "$first" > "$WORK/fail_unit"
run && fail "a failed restart of $first did not fail the script"
grep -q "$first: restart failed" "$WORK/out" || fail "failed restart not named: $(cat "$WORK/out")"
grep -q "UNHEALTHY $first" "$WORK/out" || fail "unit with failed restart not reported unhealthy"
for u in $expected; do
    [ "$u" = "$first" ] && continue
    grep -qxF "restart $u" "$WORK/calls" || fail "$u not restarted after $first failed"
    grep -q "^healthy $u" "$WORK/out" || fail "$u not health-checked after $first failed"
done

echo "install_units_test: all passed"
