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

Note for whoever builds the hub side: this says nothing about a FAKE flag
on status.json as a whole, only the per-source "fake" field -- if the hub
itself ever runs on synthesized input, confirm with Gerritt (the hub
owner) whether that needs a top-level flag here too, same as the store's
segments label replayed data.
"""
import json
import math
import os
import sys
import time

SOURCES = ("dht", "light")
STATES = ("live", "stale", "dead")

UNEXPECTED_SHAPE = "status.json has an unexpected shape"

# Which "value" fields each source carries (docs/design/01-architecture.md's
# status.json shape).
VALUE_FIELDS = {"dht": ("temp_c", "rh"), "light": ("lux",)}

# status.json is replaced whole every second (never appended to), so this is
# generous headroom, not a running total.
STATUS_JSON_MAX_BYTES = 64 * 1024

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


def _read_failure(e: OSError) -> dict:
    """Issue #98: the OSError text holds the status.json path; log it, and
    show only its strerror on the page."""
    print(f"dashboard: cannot read status.json: {e}", file=sys.stderr, flush=True)
    return {"ok": False, "reason": f"cannot read status.json: {e.strerror or 'error'}"}


def _finite_or_none(x) -> bool:
    """True for None, or a real, finite, non-bool number. json.loads accepts
    NaN/Infinity and bool is an int subclass, so both need excluding by
    hand -- a NaN age_s would otherwise pass "age > limit" as False and a
    live-but-NaN-aged source would stay live (the stale-shown-as-current
    bug this module exists to prevent)."""
    if x is None:
        return True
    if isinstance(x, bool) or not isinstance(x, (int, float)):
        return False
    return math.isfinite(x)


def _check_source(name: str, value) -> None:
    if not isinstance(value, dict):
        raise StatusUnavailable(UNEXPECTED_SHAPE)
    if value.get("state") not in STATES:
        raise StatusUnavailable(UNEXPECTED_SHAPE)
    if not isinstance(value.get("suspect"), bool) or not isinstance(value.get("fake"), bool):
        raise StatusUnavailable(UNEXPECTED_SHAPE)
    age = value.get("age_s")
    if not _finite_or_none(age) or (age is not None and age < 0):
        raise StatusUnavailable(UNEXPECTED_SHAPE)
    v = value.get("value")
    if not isinstance(v, dict):
        raise StatusUnavailable(UNEXPECTED_SHAPE)
    for field in VALUE_FIELDS[name]:
        if not _finite_or_none(v.get(field)):
            raise StatusUnavailable(UNEXPECTED_SHAPE)


def _validate_content(data, now: float) -> dict:
    """data is status.json already parsed from JSON. Returns
    {"generated_at": ..., "sources": {...}} with any "live" claim past its
    source's own freshness period downgraded to "stale". Raises
    StatusUnavailable, never anything else, on any shape or freshness
    problem in the content itself (as opposed to the file-level problems
    read_status checks before calling this: missing, unreadable, stale
    mtime, not valid JSON)."""
    if not isinstance(data, dict) or not isinstance(data.get("sources"), dict):
        raise StatusUnavailable(UNEXPECTED_SHAPE)
    sources = data["sources"]
    if sorted(sources) != sorted(SOURCES):
        raise StatusUnavailable(UNEXPECTED_SHAPE)

    # generated_at is the hub's own claim of when it wrote this content, as
    # opposed to the file's mtime (checked by read_status): a hub that keeps
    # rewriting status.json with stale content inside would pass the mtime
    # check but not this one.
    generated_at = data.get("generated_at")
    if isinstance(generated_at, bool) or not isinstance(generated_at, (int, float)) \
            or not math.isfinite(generated_at):
        raise StatusUnavailable(UNEXPECTED_SHAPE)
    content_age = now - generated_at
    if content_age > MAX_FILE_AGE_S:
        raise StatusUnavailable(
            f"status.json's content is {content_age:.0f}s old; the hub may be stuck")

    for name in SOURCES:
        _check_source(name, sources[name])

    checked = {}
    for name in SOURCES:
        src = dict(sources[name])
        age = src.get("age_s")
        if src["state"] == "live" and (age is None or age > MAX_LIVE_AGE_S[name]):
            src["state"] = "stale"
        checked[name] = src

    return {"generated_at": generated_at, "sources": checked}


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
        return _read_failure(e)

    file_age = now - st.st_mtime
    if file_age > MAX_FILE_AGE_S:
        return {"ok": False, "reason": f"status.json is {file_age:.0f}s old; the hub may be down"}

    try:
        with open(path, "rb") as f:
            raw = f.read(STATUS_JSON_MAX_BYTES)
    except OSError as e:
        return _read_failure(e)

    try:
        data = json.loads(raw)
    except ValueError:
        return {"ok": False, "reason": "status.json is not valid JSON"}

    try:
        content = _validate_content(data, now)
    except StatusUnavailable as e:
        return {"ok": False, "reason": str(e)}

    return {"ok": True, **content}
