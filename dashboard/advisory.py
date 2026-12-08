"""Compares the active profile's target range against the live reading
(issue #117, part 1 of 3 for "tie all the data together", issue #53).

Scoped deliberately small: day targets only -- a profile's optional
night_* range and lamp_on_hour/lamp_off_hour day/night switching are not
used here (a possible follow-up, not this issue). No trend or history, no
network calls, no actuator control, nothing that touches a profile file or
status.json directly (the caller already has both via profiles_snapshot()/
tools/profile.py and status.read_status()).

This is NOT the "analysis, drift model" docs/design/01-architecture.md
marks as owner TBD. See docs/design/09-profiles.md for that distinction --
this module only compares two already-validated numbers for display.
"""
from __future__ import annotations

import math
from typing import TypedDict

# Judgment call, not a derived constant: there is no calibration data for
# "how bright is bright enough to raise evaporation risk" for this specific
# tank. Chosen well above typical indoor ambient light (a lit room is
# roughly 100-300 lux) and well below direct sun (tens of thousands of
# lux), so it flags strong artificial or window light without tripping on
# normal room lighting. Easy to change; not science.
BRIGHT_LUX_THRESHOLD = 1000.0

RISKY_SUNLIGHT = ("indirect", "direct")

Verdict = str  # "within_range" | "too_low" | "too_high" | "unknown"


class Advice(TypedDict):
    """advise()'s return shape -- the template's contract.

    "available" is False (with a plain "reason") only when there is
    nothing honest to show at all: no active profile, or status.json
    itself unavailable. Every other field is only meaningful when
    available is True; the dict still has them (as None/"unknown"/False)
    so the template never needs a second shape to branch on.

    rh_fake/temp_fake/light_fake: CLAUDE.md requires fake data labeled
    everywhere it appears, and off the Pi get_sensors() returns fake
    readings by default, so this is not a rare case to forget. True only
    when the corresponding value/note is actually shown (mirrors how
    rh_value etc. are None rather than a number when the source is not
    trustworthy) -- a value that is not shown has nothing to label.

    dht_state/dht_suspect: rh_verdict/temp_verdict collapse dead, stale and
    suspect into one "unknown" (none of them give a trustworthy value to
    compare), but CLAUDE.md requires the dashboard say plainly which one it
    is rather than leave "unknown" reading as "no data yet". A passthrough
    of status["sources"]["dht"]'s own state/suspect, so the template can
    reuse the exact wording it already has for the plain sensor cards.
    """
    available: bool
    reason: str | None
    target_rh: tuple[float, float] | None
    target_temp: tuple[float, float] | None
    rh_value: float | None
    temp_value: float | None
    rh_verdict: Verdict
    temp_verdict: Verdict
    rh_fake: bool
    temp_fake: bool
    risk_note: str | None
    light_fake: bool
    dht_state: str | None
    dht_suspect: bool


def _unavailable(reason: str) -> Advice:
    return Advice(available=False, reason=reason, target_rh=None, target_temp=None,
                  rh_value=None, temp_value=None, rh_verdict="unknown", temp_verdict="unknown",
                  rh_fake=False, temp_fake=False, risk_note=None, light_fake=False,
                  dht_state=None, dht_suspect=False)


def _finite(x) -> float | None:
    """x if it is a real, finite, non-bool number; otherwise None. A NaN,
    an infinity or a non-numeric value from status.json should already be
    caught upstream by dashboard/status.py's own validation, but advise()
    takes an arbitrary dict per its docstring and must not crash on one, or
    worse, silently treat it as a real reading: a NaN compares false to
    both "< lo" and "> hi" and would otherwise read as within_range, and a
    NaN lux is not "< threshold" and would otherwise trigger the risk
    note -- the two failure modes CLAUDE.md most directly forbids."""
    if isinstance(x, bool) or not isinstance(x, (int, float)):
        return None
    return x if math.isfinite(x) else None


def _as_dict(x) -> dict:
    """x if it is a dict, else {} -- used for every container pulled out of
    status (sources, a source, its "value"), since any of them could be
    any JSON type, or missing, if status.json were malformed. A plain
    `x or {}` only guards None; this also guards a truthy non-dict such as
    a string or a list, which `.get()` would otherwise raise on."""
    return x if isinstance(x, dict) else {}


def _value_of(source: dict) -> dict:
    """source["value"] if it is a dict, else {}."""
    return _as_dict(source.get("value"))


def _target_range(fields: dict, min_key: str, max_key: str) -> tuple[float, float] | None:
    """fields[min_key]/[max_key] as a (min, max) float pair, or None if
    either is missing, not a number, non-finite, or not min < max. Day
    targets are required and range-checked by the validator, so this
    should never be None for a profile that passed it -- kept defensive
    anyway rather than trusting that blindly, since a NaN or a swapped
    min/max would otherwise make every reading look too_low or too_high."""
    try:
        lo, hi = float(fields[min_key]), float(fields[max_key])
    except (KeyError, TypeError, ValueError):
        return None
    if not (math.isfinite(lo) and math.isfinite(hi) and lo < hi):
        return None
    return lo, hi


def _verdict(value: float | None, target: tuple[float, float] | None) -> Verdict:
    """"within_range", "too_low", "too_high", or "unknown" (no target, or
    no trustworthy value to compare) -- never a guess."""
    if value is None or target is None:
        return "unknown"
    lo, hi = target
    if value < lo:
        return "too_low"
    if value > hi:
        return "too_high"
    return "within_range"


def _risk_note(fields: dict, light: dict) -> tuple[str | None, bool]:
    """(note, fake): a plain-language evaporation-risk note and whether the
    light reading behind it is fake, or (None, False). Only ever based on a
    live, non-suspect light reading -- a dead, stale or suspect light
    source cannot support a claim about current brightness (CLAUDE.md:
    never show a dead/stale/suspect reading as if it were current)."""
    if fields.get("sunlight") not in RISKY_SUNLIGHT:
        return None, False
    if light.get("state") != "live" or light.get("suspect"):
        return None, False
    lux = _finite(_value_of(light).get("lux"))
    if lux is None or lux < BRIGHT_LUX_THRESHOLD:
        return None, False
    note = ("Bright light detected and this tank gets natural light -- the humidity "
            "reading may run low from evaporation right now.")
    return note, bool(light.get("fake"))


def advise(profile_fields: dict | None, status: dict) -> Advice:
    """profile_fields: tools/profile.py's read() result for the active
    profile, or None if there is no active profile, or it could not be read
    (the caller already knows that via profiles_snapshot(); this module
    never touches the filesystem itself). status: status.read_status()'s
    result. See the Advice TypedDict above for the return shape.

    "available" is False only when there is nothing honest to show at all:
    no active profile, or status.json itself unavailable (the hub may be
    down). It does NOT require the DHT reading to be live -- a
    dead/stale/suspect DHT still gets "unknown" verdicts (the target range
    is profile data, not sensor data, and is shown either way), matching
    how the rest of the status page says a sensor is untrustworthy rather
    than hiding the whole card.
    """
    if profile_fields is None:
        return _unavailable("No active profile is set.")
    if not status.get("ok"):
        return _unavailable(status.get("reason") or "Live status unavailable.")

    sources = _as_dict(status.get("sources"))
    dht = _as_dict(sources.get("dht"))
    light = _as_dict(sources.get("light"))

    target_rh = _target_range(profile_fields, "target_rh_min", "target_rh_max")
    target_temp = _target_range(profile_fields, "target_temp_min", "target_temp_max")

    dht_trustworthy = dht.get("state") == "live" and not dht.get("suspect")
    dht_value = _value_of(dht)
    rh_value = _finite(dht_value.get("rh")) if dht_trustworthy else None
    temp_value = _finite(dht_value.get("temp_c")) if dht_trustworthy else None
    # Tracked per value, not as one shared dht_fake: a NaN rh next to a
    # perfectly good temp_c must not leave rh_fake true with nothing shown,
    # nor temp_fake false for a value that is.
    dht_fake_claimed = bool(dht.get("fake"))
    rh_fake = dht_fake_claimed and rh_value is not None
    temp_fake = dht_fake_claimed and temp_value is not None

    risk_note, light_fake = _risk_note(profile_fields, light)

    return Advice(
        available=True,
        reason=None,
        target_rh=target_rh,
        target_temp=target_temp,
        rh_value=rh_value,
        temp_value=temp_value,
        rh_verdict=_verdict(rh_value, target_rh),
        temp_verdict=_verdict(temp_value, target_temp),
        rh_fake=rh_fake,
        temp_fake=temp_fake,
        risk_note=risk_note,
        light_fake=light_fake,
        dht_state=dht.get("state"),
        dht_suspect=bool(dht.get("suspect")),
    )
