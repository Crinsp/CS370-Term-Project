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

# Judgment call, not a derived constant: there is no calibration data for
# "how bright is bright enough to raise evaporation risk" for this specific
# tank. Chosen well above typical indoor ambient light (a lit room is
# roughly 100-300 lux) and well below direct sun (tens of thousands of
# lux), so it flags strong artificial or window light without tripping on
# normal room lighting. Easy to change; not science.
BRIGHT_LUX_THRESHOLD = 1000.0

RISKY_SUNLIGHT = ("indirect", "direct")


def _target_range(fields: dict, min_key: str, max_key: str) -> tuple[float, float] | None:
    """fields[min_key]/[max_key] as a (min, max) float pair, or None if
    either is missing or not a number. Day targets are required by the
    validator, so this should never be None for a profile that passed it --
    kept defensive anyway rather than trusting that blindly."""
    try:
        return float(fields[min_key]), float(fields[max_key])
    except (KeyError, TypeError, ValueError):
        return None


def _verdict(value: float | None, target: tuple[float, float] | None) -> str:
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


def _risk_note(fields: dict, light: dict) -> str | None:
    """A plain-language evaporation-risk note, or None. Only ever based on
    a live, non-suspect light reading -- a dead, stale or suspect light
    source cannot support a claim about current brightness (CLAUDE.md:
    never show a dead/stale/suspect reading as if it were current)."""
    if fields.get("sunlight") not in RISKY_SUNLIGHT:
        return None
    if light.get("state") != "live" or light.get("suspect"):
        return None
    lux = light.get("value", {}).get("lux")
    if lux is None or lux < BRIGHT_LUX_THRESHOLD:
        return None
    return ("Bright light detected and this tank gets natural light -- the humidity "
            "reading may run low from evaporation right now.")


def advise(profile_fields: dict | None, status: dict) -> dict:
    """profile_fields: tools/profile.py's read() result for the active
    profile, or None if there is no active profile, or it could not be read
    (the caller already knows that via profiles_snapshot(); this module
    never touches the filesystem itself). status: status.read_status()'s
    result.

    Returns a dict the template renders directly:
        {"available": bool, "reason": str | None,
         "target_rh": (min, max) | None, "target_temp": (min, max) | None,
         "rh_value": float | None, "temp_value": float | None,
         "rh_verdict": "within_range"|"too_low"|"too_high"|"unknown",
         "temp_verdict": same four values,
         "risk_note": str | None}

    "available" is False (with a plain reason) only when there is nothing
    honest to show at all: no active profile, or status.json itself
    unavailable (the hub may be down). It does NOT require the DHT reading
    to be live -- a dead/stale/suspect DHT still gets "unknown" verdicts
    below (the target range is profile data, not sensor data, and is shown
    either way), matching how the rest of the status page says a sensor is
    untrustworthy rather than hiding the whole card.
    """
    if profile_fields is None:
        return {"available": False, "reason": "No active profile is set."}
    if not status.get("ok"):
        return {"available": False, "reason": status.get("reason") or "Live status unavailable."}

    dht = status["sources"]["dht"]
    light = status["sources"]["light"]

    target_rh = _target_range(profile_fields, "target_rh_min", "target_rh_max")
    target_temp = _target_range(profile_fields, "target_temp_min", "target_temp_max")

    dht_trustworthy = dht.get("state") == "live" and not dht.get("suspect")
    rh_value = dht["value"]["rh"] if dht_trustworthy else None
    temp_value = dht["value"]["temp_c"] if dht_trustworthy else None

    return {
        "available": True,
        "reason": None,
        "target_rh": target_rh,
        "target_temp": target_temp,
        "rh_value": rh_value,
        "temp_value": temp_value,
        "rh_verdict": _verdict(rh_value, target_rh),
        "temp_verdict": _verdict(temp_value, target_temp),
        "risk_note": _risk_note(profile_fields, light),
    }
