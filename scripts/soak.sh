#!/usr/bin/env bash
# 48-hour soak recorder (spec section 3.4), run ON THE PI as the deploy user.
#
#   scripts/soak.sh start                 begin a run: checks, START marker, live log capture
#   scripts/soak.sh status                hours elapsed, line counts, latest heartbeats
#   scripts/soak.sh fault-kill <unit>     kill -9 a service now, with a FAULT marker
#                                         (e.g. fault-kill cs370-sensord-dht)
#   scripts/soak.sh fault-note <text>     a FAULT marker for a physical fault, e.g.
#                                         fault-note "unplugged light sensor" ... then
#                                         fault-note "replugged light sensor"
#   scripts/soak.sh stop                  STOP marker, final export, summary, tarball
#   scripts/soak.sh snapshot <dir>        (internal: the hourly timer runs this)
#
# Everything lands in ~/cs370-soak/<UTC start>/ (~/cs370-soak/latest points at
# the current run), as plain text files nobody needs a tool to read:
#
#   START.txt / STOP.txt   version, units, disk, clock, at each end
#   daemons.log            every cs370 service's log line, live, as it happens
#   kernel.log             kernel messages (sensor unplug/replug, I2C errors)
#   snapshots.log          once an hour: unit states, restart counts, memory, disk
#   faults.log             each injected fault, with its time
#   journal-full.log       at stop: the whole window re-exported from the journal
#                          (the authoritative copy; daemons.log is the live one)
#   summary.txt            at stop: counts per daemon, restarts, RSS range, transitions
#   SHA256SUMS             at stop: checksums, so the logs are provably unedited
#
# The journal itself must be persistent (/var/log/journal): Raspberry Pi OS
# ships Storage=volatile, which is why an earlier soak kept nothing. `start`
# refuses to run until that is fixed (README "Hardening the Pi").
#
# Recording only. This never changes a service's configuration. The only
# action it takes on a service is the kill in fault-kill, which you ask for.
set -euo pipefail

SOAK_ROOT="${CS370_SOAK_ROOT:-$HOME/cs370-soak}"
UNITS_GLOB='cs370-*'
TAG=cs370-soak
SELF="$(readlink -f "$0")"

die() { echo "soak: $*" >&2; exit 1; }
now() { date -u +%Y-%m-%dT%H:%M:%SZ; }
mark() { echo "$*" | systemd-cat -t "$TAG" -p notice; }

# journalctl ANDs different options (--user-unit with -t matches nothing),
# so the filter is written as explicit field matches: the same field is
# ORed, and "+" ORs the groups. The unit list is fixed when the run starts.
journal_match() {
  systemctl --user list-units "$UNITS_GLOB" --all --no-legend --plain |
    awk '{printf "_SYSTEMD_USER_UNIT=%s ", $1}'
  echo "+ SYSLOG_IDENTIFIER=$TAG"
}

current() {
  [ -L "$SOAK_ROOT/latest" ] || die "no soak run found (run: $0 start)"
  readlink -f "$SOAK_ROOT/latest"
}

running() { [ -f "$1/RUNNING" ]; }

describe() {  # the state of the device, for START.txt / STOP.txt
  echo "time_utc:   $(now)"
  echo "time_local: $(date)"
  echo "host:       $(hostname)  kernel: $(uname -r)"
  echo "uptime:     $(uptime)"
  echo "release:    $(cat /srv/cs370/VERSION 2>/dev/null || echo unknown)"
  if [ -e /srv/cs370/VERSION.failed ]; then
    echo "WARNING:    /srv/cs370/VERSION.failed exists: $(cat /srv/cs370/VERSION.failed)"
  fi
  echo "journal:    $(journalctl --disk-usage 2>&1)"
  echo "disk:       $(df -h / | tail -1)"
  echo "data:       $(du -sh "${CS370_DATA_DIR:-$HOME/.local/share/cs370/data}" 2>&1)"
  echo
  systemctl --user list-units "$UNITS_GLOB" --all --no-pager --plain --no-legend
  echo
  for u in $(systemctl --user list-units "$UNITS_GLOB" --all --no-legend --plain | awk '{print $1}'); do
    systemctl --user show "$u" -p Id -p ActiveState -p SubState -p MainPID -p NRestarts \
      -p ExecMainStartTimestamp --no-pager | paste -sd' '
  done
}

snapshot() {
  local dir="$1"
  {
    echo "=== snapshot $(now)"
    for u in $(systemctl --user list-units "$UNITS_GLOB" --all --no-legend --plain | awk '{print $1}'); do
      local pid rss
      pid=$(systemctl --user show "$u" -p MainPID --value)
      rss=$( [ "$pid" != 0 ] && awk '/^VmRSS/{print $2}' "/proc/$pid/status" 2>/dev/null || echo -)
      echo "$u $(systemctl --user show "$u" -p ActiveState --value) pid=$pid" \
           "restarts=$(systemctl --user show "$u" -p NRestarts --value) vmrss_kb=${rss:--}"
    done
    echo "disk: $(df -h / | tail -1)"
    echo "journal: $(journalctl --disk-usage 2>&1)"
  } >> "$dir/snapshots.log" 2>&1
}

cmd_start() {
  [ -n "$(ls -A /var/log/journal/*/ 2>/dev/null)" ] ||
    die "the journal is not persistent (/var/log/journal is empty). Fix that first (README)."
  if [ -L "$SOAK_ROOT/latest" ] && running "$(current)"; then
    die "a run is already in progress: $(current) (stop it first)"
  fi
  local bad
  bad=$(systemctl --user list-units "$UNITS_GLOB" --all --no-legend --plain |
        awk '$3 != "active" || $4 != "running" {print $1}')
  [ -z "$bad" ] || die "not every cs370 service is running: $bad"
  [ ! -e /srv/cs370/VERSION.failed ] || die "/srv/cs370/VERSION.failed exists: the last deploy failed"

  local name dir
  name=$(date -u +%Y%m%dT%H%M%SZ)
  dir="$SOAK_ROOT/$name"
  mkdir -p "$dir"
  ln -sfn "$dir" "$SOAK_ROOT/latest"
  date -u +%s > "$dir/RUNNING"
  date -u '+%Y-%m-%d %H:%M:%S UTC' > "$dir/since_utc"  # zone explicit: journalctl assumes local
  journal_match > "$dir/journal_match"
  describe > "$dir/START.txt" 2>&1
  : > "$dir/faults.log"
  mark "SOAK START run=$name release=$(cat /srv/cs370/VERSION 2>/dev/null || echo unknown)"

  # Live capture: transient user units, so they outlive this shell and
  # systemd restarts them if they die (-n 0: a restart may miss the few
  # lines in between; the full export at stop is the complete copy).
  systemd-run --user --quiet --unit=cs370soak-daemons -p Restart=always -p RestartSec=5 \
    /bin/sh -c "exec journalctl -f -n 0 -o short-iso-precise $(cat "$dir/journal_match") >> '$dir/daemons.log'"
  systemd-run --user --quiet --unit=cs370soak-kernel -p Restart=always -p RestartSec=5 \
    /bin/sh -c "exec journalctl -f -n 0 -k -o short-iso-precise >> '$dir/kernel.log'"
  systemd-run --user --quiet --unit=cs370soak-snapshot --on-calendar=hourly \
    "$SELF" snapshot "$dir"
  snapshot "$dir"

  echo "soak started: $dir"
  echo "  ends no earlier than $(date -d '+48 hours')"
  echo "  do not publish a release until it is stopped (a deploy restarts every service)"
}

cmd_status() {
  local dir start
  dir=$(current)
  start=$(cat "$dir/RUNNING" 2>/dev/null || echo "")
  echo "run: $dir $(running "$dir" && echo '(running)' || echo '(stopped)')"
  [ -n "$start" ] && awk -v s="$start" -v n="$(date -u +%s)" \
    'BEGIN{printf "elapsed: %.1f h of 48\n", (n-s)/3600}'
  wc -l "$dir"/*.log | sed 's/^/  /'
  echo "latest heartbeat per daemon:"
  for d in hub store rollup analysis "sensord dht" "sensord light" dashboard; do
    printf '  %-14s %s\n' "$d" "$(grep -h "$d alive" "$dir/daemons.log" 2>/dev/null | tail -1 | cut -c1-140)"
  done
  echo "faults:"; sed 's/^/  /' "$dir/faults.log"
  systemctl --user list-units 'cs370soak-*' --all --no-pager --plain --no-legend | sed 's/^/  /'
}

cmd_fault_kill() {
  local unit="${1:-}" dir
  [ -n "$unit" ] || die "usage: $0 fault-kill <unit>, e.g. cs370-sensord-dht"
  case "$unit" in cs370-*) ;; *) die "only cs370-* services can be faulted";; esac
  dir=$(current)
  running "$dir" || die "no run in progress"
  local pid
  pid=$(systemctl --user show "$unit" -p MainPID --value)
  [ "$pid" != 0 ] || die "$unit has no main process"
  echo "$(now) kill -9 $unit pid=$pid" >> "$dir/faults.log"
  mark "SOAK FAULT kill -9 $unit pid=$pid"
  kill -9 "$pid"
  echo "killed $unit (pid $pid); systemd restarts it (Restart=on-failure). Watch: $0 status"
}

cmd_fault_note() {
  local dir
  [ $# -gt 0 ] || die "usage: $0 fault-note <what you did>"
  dir=$(current)
  running "$dir" || die "no run in progress"
  echo "$(now) $*" >> "$dir/faults.log"
  mark "SOAK FAULT $*"
  echo "noted."
}

cmd_stop() {
  local dir since
  dir=$(current)
  running "$dir" || die "no run in progress"
  snapshot "$dir"
  mark "SOAK STOP run=$(basename "$dir")"
  sleep 2  # let the live capture write the STOP line
  systemctl --user stop cs370soak-daemons.service cs370soak-kernel.service \
    cs370soak-snapshot.timer 2>/dev/null || true
  describe > "$dir/STOP.txt" 2>&1
  since=$(cat "$dir/since_utc")
  # shellcheck disable=SC2046  # the match is a list of words on purpose
  journalctl --utc --since "$since" -o short-iso-precise --no-pager \
    $(cat "$dir/journal_match") > "$dir/journal-full.log" 2>&1 || true
  journalctl --utc --since "$since" -k -o short-iso-precise --no-pager \
    > "$dir/kernel-full.log" 2>&1 || true
  # A summary line with no matches (e.g. no faults yet) must not abort
  # the stop under set -e; the raw logs above are the evidence anyway.
  summarize "$dir" > "$dir/summary.txt" 2>&1 || echo "soak: summary incomplete (see summary.txt)" >&2
  rm -f "$dir/RUNNING"
  (cd "$dir" && sha256sum ./*.log ./*.txt > SHA256SUMS)
  tar -C "$SOAK_ROOT" -czf "$SOAK_ROOT/$(basename "$dir").tar.gz" "$(basename "$dir")"
  echo "soak stopped. Evidence: $dir"
  echo "  archive: $SOAK_ROOT/$(basename "$dir").tar.gz"
  echo "  on the Mac: scripts/soak_fetch.sh"
}

summarize() {  # counts drawn from journal-full.log; nothing edited
  local dir="$1" log="$1/journal-full.log"
  echo "Soak summary for $(basename "$dir") (generated $(now) from journal-full.log)"
  echo "start: $(grep -m1 'SOAK START' "$log" | cut -c1-32)"
  echo "stop:  $(grep 'SOAK STOP' "$log" | tail -1 | cut -c1-32)"
  awk -v s="$(stat -c %Y "$dir/START.txt")" -v e="$(date -u +%s)" \
    'BEGIN{printf "duration: %.2f h\n", (e-s)/3600}'
  echo
  echo "heartbeats (count, first, last, rss_kb min..max):"
  for d in hub store rollup analysis "sensord dht" "sensord light" dashboard; do
    grep "$d alive" "$log" | awk -v d="$d" '
      { n++; t=$1; if (n==1) f=$1
        for (i=1;i<=NF;i++) if ($i ~ /^rss_kb=/) { split($i,a,"="); r=a[2]+0
          if (min=="" || r<min) min=r; if (r>max) max=r } }
      END { printf "  %-14s %6d  %s .. %s  rss %s..%s\n", d, n, f, t, min, max }'
  done
  echo
  echo "measured VmRSS per service from the hourly snapshots (kB, min..max, samples):"
  awk '/vmrss_kb=[0-9]/ { split($NF,a,"="); r=a[2]+0; u=$1
         if (!(u in mn) || r<mn[u]) mn[u]=r; if (r>mx[u]) mx[u]=r; c[u]++ }
       END { for (u in c) printf "  %-30s %8d .. %-8d (%d)\n", u, mn[u], mx[u], c[u] }' \
    "$dir/snapshots.log" | sort
  echo
  echo "starts and exits:"
  grep -E ' (start|exit status=)' "$log" | grep -vE ' alive ' | sed 's/^/  /' | tail -50
  echo
  echo "faults injected:"; sed 's/^/  /' "$dir/faults.log"
  echo
  echo "sensor state transitions (hub):"
  grep -E 'hub .*(LIVE|STALE|DEAD)' "$log" | sed 's/^/  /' | tail -50
  echo
  echo "errors and warnings (first 50):"
  grep -iE 'error|fail|enospc|rejected [1-9]|miss ' "$log" | grep -v ' alive ' | head -50 | sed 's/^/  /'
  echo
  echo "restart counts at stop:"
  grep -E 'NRestarts' "$dir/STOP.txt" | sed 's/^/  /'
}

case "${1:-}" in
  start)      cmd_start ;;
  status)     cmd_status ;;
  stop)       cmd_stop ;;
  fault-kill) shift; cmd_fault_kill "$@" ;;
  fault-note) shift; cmd_fault_note "$@" ;;
  snapshot)   shift; snapshot "$1" ;;
  *) sed -n '2,13p' "$0"; exit 2 ;;
esac
