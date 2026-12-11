"""Reads $CS370_RUN_DIR/analysis.json, written once a minute by the C
analysis daemon (src/analysis/, docs/design/10-analysis.md).

Display only. Every number here was computed in C; this module checks the
file is fresh and well-formed and hands it to the template. It never
fills in a missing value: a null stays None, and a file that stopped
being refreshed is reported as stale rather than shown as current
(CLAUDE.md).
"""
from __future__ import annotations

import json
import math
import os
import sys
import time

from dashboard import status

ANALYSIS_JSON_MAX_BYTES = 64 * 1024

# The daemon rewrites the file every 60 s; three missed runs means it is
# not running (or is stuck), and the page must say so.
MAX_FILE_AGE_S = 180.0

ADVICE = ("ok", "raise_peak", "mist_more_often", "not_drying", "aim", "insufficient_data")

NUM_FIELDS = (
    "rh_min", "rh_max", "night_rh_min", "rh_min_now", "recommended_rh_after_mist", "recommended_rh_avg",
    "suggested_interval_min", "interval_min", "threshold_trigger_every_min", "rh_now",
    "predicted_low_rh", "drying_rate_day_per_h", "drying_rate_night_per_h",
    "median_mist_rise", "median_mist_peak",
)
INT_FIELDS = ("horizon_min", "minutes_to_below_min", "dry_downs_day", "dry_downs_night",
              "mists_detected")
HOUR_NUM_FIELDS = ("rh", "temp", "lux", "rh_rec", "temp_rec_min", "temp_rec_max")


class _Bad(Exception):
    pass


def _num(v, key):
    if v is None:
        return None
    if isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v):
        raise _Bad(f"{key} is not a number")
    return float(v)


def _int(v, key):
    if isinstance(v, bool) or not isinstance(v, int):
        raise _Bad(f"{key} is not a whole number")
    return v


def _validate(data: dict) -> dict:
    if not isinstance(data, dict) or not isinstance(data.get("available"), bool):
        raise _Bad("unexpected shape")
    if not data["available"]:
        reason = data.get("reason")
        return {"available": False,
                "reason": reason if isinstance(reason, str) else "analysis unavailable"}
    out = {"available": True}
    if data.get("advice") not in ADVICE:
        raise _Bad("unknown advice")
    out["advice"] = data["advice"]
    for k in ("fake", "next_mist_known", "lamp_schedule"):
        if not isinstance(data.get(k), bool):
            raise _Bad(f"{k} is not true/false")
        out[k] = data[k]
    for k in NUM_FIELDS:
        out[k] = _num(data.get(k), k)
    for k in INT_FIELDS:
        out[k] = _int(data.get(k), k)
    for k in ("profile", "interval_source"):
        if not isinstance(data.get(k), str):
            raise _Bad(f"{k} is not text")
        out[k] = data[k]
    last = data.get("last_mist_at")
    out["last_mist_at"] = None if last is None else _int(last, "last_mist_at")
    hours = data.get("hours")
    if not isinstance(hours, list) or len(hours) != 24:
        raise _Bad("hours must be a list of 24")
    out["hours"] = []
    for h in hours:
        if not isinstance(h, dict):
            raise _Bad("hour is not an object")
        row = {"start": _int(h.get("start"), "start")}
        for k in ("day", "fake"):
            if not isinstance(h.get(k), bool):
                raise _Bad(f"hour {k} is not true/false")
            row[k] = h[k]
        for k in HOUR_NUM_FIELDS:
            row[k] = _num(h.get(k), k)
        out["hours"].append(row)
    return out


def read_prediction(path: str | None = None, now: float | None = None) -> dict:
    """{"ok": True, **fields} or {"ok": False, "reason": ...}. Never raises."""
    now = time.time() if now is None else now
    if path is None:
        d = status.run_dir()
        if d is None:
            return {"ok": False, "reason": "no run directory configured"}
        path = os.path.join(d, "analysis.json")
    try:
        st = os.stat(path)
        age = now - st.st_mtime
        if age > MAX_FILE_AGE_S:
            return {"ok": False,
                    "reason": f"the analysis is {age / 60:.0f} minutes old; the analysis "
                              "service may be down"}
        with open(path, "rb") as f:
            raw = f.read(ANALYSIS_JSON_MAX_BYTES)
    except FileNotFoundError:
        return {"ok": False, "reason": "the analysis has not run yet (is cs370-analysis running?)"}
    except OSError as e:
        print(f"dashboard: cannot read analysis.json: {e}", file=sys.stderr, flush=True)
        return {"ok": False, "reason": f"cannot read the analysis: {e.strerror or 'error'}"}
    try:
        return {"ok": True, **_validate(json.loads(raw))}
    except (ValueError, _Bad) as e:
        print(f"dashboard: analysis.json rejected: {e}", file=sys.stderr, flush=True)
        return {"ok": False, "reason": "the analysis file has an unexpected shape"}
