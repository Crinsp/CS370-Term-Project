"""Read the hub's live per-source status back (docs/design/01-architecture.md
"Liveness (hub)"): $CS370_RUN_DIR/status.json, replaced atomically once a
second.

The hub does not write this file yet (src/hub/main.c: "Per-source liveness
and status.json arrive in a later change"). This module defines the shape
the dashboard expects, so hub work can be checked against it, and treats
every way that file can be missing, stale or malformed as "unavailable" --
never as "no reading" (CLAUDE.md: a dead/stale/implausible sensor, or here a
dead/stale status source itself, must be stated plainly, never shown as a
last-good value).

Expected shape (proposed; confirm with whoever implements the hub side):

    {
      "generated_at": <unix seconds, when the hub wrote this>,
      "sources": {
        "dht":   {"state": "live"|"stale"|"dead", "suspect": bool,
                   "fake": bool, "age_s": float|null,
                   "value": {"temp_c": float|null, "rh": float|null}},
        "light": {"state": ..., "suspect": bool, "fake": bool,
                   "age_s": float|null, "value": {"lux": float|null}}
      }
    }

A source's "value" fields are null when there is nothing to show (state
"dead", or never sampled yet) -- a zero is a real reading, same convention
as src/common/record.h.
"""
import json
import os
import time

SOURCES = ("dht", "light")
STATES = ("live", "stale", "dead")

# How old status.json's own mtime may be before the whole panel is shown as
# unavailable, regardless of what the file's "state" fields claim -- this is
# what catches a hub that stopped running entirely, not just one dead sensor
# (the hub writes every second per the design doc; 10x that leaves room for
# a slow Pi without claiming a dead hub is live for too long).
MAX_FILE_AGE_S = 10.0

# Per-source ceiling on age_s for a "live" claim to be trusted, matching the
# hub's own LIVE condition in docs/design/01-architecture.md ("a valid,
# non-MISSING sample within 3 sample periods": DHT 6s, light 1.5s). A "live"
# state whose age_s is missing or past this is shown as stale instead of
# trusting the hub's label -- CLAUDE.md requires a stale source be stated
# plainly, not shown as current, and this is the one place that can catch a
# hub that keeps writing status.json but stopped getting fresh samples for
# just one source.
MAX_LIVE_AGE_S = {"dht": 6.0, "light": 1.5}


class StatusUnavailable(Exception):
    """str(e) is a plain, user-facing reason; never raised past read_status()."""


def run_dir() -> str | None:
    """$CS370_RUN_DIR, or $XDG_RUNTIME_DIR/cs370. None if neither is set
    (mirrors src/common/ipc.c's cs370_run_dir(), but returns None instead of
    failing, since here a missing run dir just means "unavailable")."""
    env = os.environ.get("CS370_RUN_DIR")
    if env:
        return env
    xdg = os.environ.get("XDG_RUNTIME_DIR")
    if xdg:
        return os.path.join(xdg, "cs370")
    return None


def _check_source(value) -> None:
    if not isinstance(value, dict):
        raise StatusUnavailable("status.json has an unexpected shape")
    if value.get("state") not in STATES:
        raise StatusUnavailable("status.json has an unexpected shape")
    if not isinstance(value.get("suspect"), bool) or not isinstance(value.get("fake"), bool):
        raise StatusUnavailable("status.json has an unexpected shape")
    age = value.get("age_s")
    if age is not None and not isinstance(age, (int, float)):
        raise StatusUnavailable("status.json has an unexpected shape")
    if not isinstance(value.get("value"), dict):
        raise StatusUnavailable("status.json has an unexpected shape")


def read_status(path: str | None = None, now: float | None = None) -> dict:
    """Returns {"ok": True, "generated_at": ..., "sources": {...}} or
    {"ok": False, "reason": "..."}. Never raises: every failure (no run
    dir, missing file, unreadable, bad JSON, stale mtime, wrong shape)
    becomes ok=False with a plain reason, which the template shows as a
    banner instead of guessing at stale data."""
    now = time.time() if now is None else now
    if path is None:
        d = run_dir()
        if d is None:
            return {"ok": False, "reason": "no run directory configured"}
        path = os.path.join(d, "status.json")

    try:
        st = os.stat(path)
    except FileNotFoundError:
        return {"ok": False, "reason": "status.json not found (has the hub started?)"}
    except OSError as e:
        return {"ok": False, "reason": f"cannot read status.json: {e}"}

    age = now - st.st_mtime
    if age > MAX_FILE_AGE_S:
        return {"ok": False, "reason": f"status.json is {age:.0f}s old; the hub may be down"}

    try:
        with open(path, "rb") as f:
            raw = f.read(64 * 1024)
    except OSError as e:
        return {"ok": False, "reason": f"cannot read status.json: {e}"}

    try:
        data = json.loads(raw)
    except ValueError:
        return {"ok": False, "reason": "status.json is not valid JSON"}

    if not isinstance(data, dict) or not isinstance(data.get("sources"), dict):
        return {"ok": False, "reason": "status.json has an unexpected shape"}
    sources = data["sources"]
    if sorted(sources) != sorted(SOURCES):
        return {"ok": False, "reason": "status.json has an unexpected shape"}
    try:
        for name in SOURCES:
            _check_source(sources[name])
    except StatusUnavailable as e:
        return {"ok": False, "reason": str(e)}

    checked = {}
    for name in SOURCES:
        src = dict(sources[name])
        age = src.get("age_s")
        if src["state"] == "live" and (age is None or age > MAX_LIVE_AGE_S[name]):
            src["state"] = "stale"
        checked[name] = src

    return {"ok": True, "generated_at": data.get("generated_at"), "sources": checked}
