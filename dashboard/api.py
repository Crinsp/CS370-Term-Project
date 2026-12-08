"""Dashboard API handlers (STUB: no HTTP server yet).

The web GUI is not built. This module is the part that can be built now:
the request validation and response shape for the history endpoint, on top
of tools.history. The HTTP server, HTML and charting are TODO (see
dashboard/README.md); whoever writes the server calls handle_history() from
its route and sends the dict back as JSON with the returned status code.

    GET /api/history?metric=rh&from=<unix>&to=<unix>&step=<seconds>
"""
import math
import os
import sys
import time

from tools import history as hist

MAX_POINTS = 2000          # refuse a step that would return more buckets than this
DEFAULT_RANGE_DAYS = 30
TARGET_POINTS = 500        # default step aims for about this many buckets


def _int_param(query: dict, name: str):
    """int value of query[name], None if absent; ValueError if present but not an integer."""
    raw = query.get(name)
    if raw is None or raw == "":
        return None
    try:
        return int(raw)
    except (TypeError, ValueError):
        raise ValueError(f"{name} must be an integer") from None


def handle_history(query: dict, data_dir: str | None = None, now: int | None = None):
    """Returns (http_status, body_dict). Never raises for bad input: a bad
    request is a 400 with {"error": "..."}.

    Parameters (all strings, as from a query string):
      metric  required: rh | temp | lux
      from    unix seconds, default to - 30 days; clamped to the 365-day retention window
      to      unix seconds, default now
      step    bucket seconds, a multiple of 60; default picks about 500 buckets

    Success body is tools.history.history()'s dict plus:
      generated_at      unix seconds when this was computed
      retention_days    365
      clock_advisory    wall-clock times can jump (CLAUDE.md / DESIGN.md section 3)
      clamped_from      True if `from` was moved up to the retention window
    The GUI must show: fake=true as a FAKE label, null min/max/mean as "no
    good samples", gaps as gaps (never interpolated), and `problems` if any.
    """
    now = int(time.time()) if now is None else now
    metric = query.get("metric")
    if metric not in hist.NAME_TO_METRIC:
        return 400, {"error": f"metric must be one of {sorted(hist.NAME_TO_METRIC)}"}
    try:
        end = _int_param(query, "to")
        start = _int_param(query, "from")
        step = _int_param(query, "step")
    except ValueError as e:
        return 400, {"error": str(e)}

    end = now if end is None else end
    if start is None:
        start = end - DEFAULT_RANGE_DAYS * hist.SECONDS_PER_DAY
    floor = now - hist.RETENTION_DAYS * hist.SECONDS_PER_DAY
    clamped = start < floor
    start = max(start, floor)
    if end <= start:
        return 400, {"error": "to must be after from"}
    if step is None:
        step = max(60, math.ceil((end - start) / TARGET_POINTS / 60) * 60)
    if step < 60 or step % 60 != 0:
        return 400, {"error": "step must be a positive multiple of 60"}
    if (end - start) / step > MAX_POINTS:
        return 400, {"error": f"step too small: more than {MAX_POINTS} points requested"}

    rollup_dir = os.path.join(data_dir or hist.default_data_dir(), hist.ROLLUP_SUBDIR)
    try:
        body = hist.history(rollup_dir, metric, start, end, step)
    except FileNotFoundError:
        # No history yet is a normal state, not a server error: say so plainly.
        return 200, {
            "metric": metric, "unit": hist.METRIC_UNITS[metric], "from": start, "to": end,
            "step_s": step, "points": [], "gaps": [{"from": start, "to": end}], "fake": False,
            "problems": ["no rollup directory: history has not been recorded yet"],
            "generated_at": now, "retention_days": hist.RETENTION_DAYS, "clamped_from": clamped,
            "clock_advisory": CLOCK_ADVISORY,
        }
    except OSError as e:
        # Issue #98: the OSError text holds absolute paths; log it, don't send it.
        print(f"dashboard: cannot read history: {e}", file=sys.stderr, flush=True)
        return 500, {"error": "cannot read history (see the dashboard log)"}
    body.update(generated_at=now, retention_days=hist.RETENTION_DAYS, clamped_from=clamped,
                clock_advisory=CLOCK_ADVISORY)
    return 200, body


CLOCK_ADVISORY = "Times are wall-clock seconds and may be wrong if the Pi's clock jumped."
