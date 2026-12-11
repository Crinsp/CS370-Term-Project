"""Small 24-hour charts for the status page, drawn as inline SVG on the Pi.

No JavaScript and nothing fetched: the page must render with the network
cable unplugged (CLAUDE.md). Display only -- every number plotted comes
from analysis.json (the C analysis) or status.json (the hub); nothing is
computed here except where to draw it.

Each chart shows, one point per hour for the last 24 hours:
  * the measured hourly mean (solid line), broken wherever an hour has no
    good samples -- a gap is drawn as a gap, never bridged;
  * the recommendation for that hour (dashed line for humidity, a shaded
    band for temperature, shaded "lamp scheduled on" hours for light);
  * the current live reading as a dot at the right edge, only when the
    hub says it is live and not suspect.
Hours that include FAKE data are marked with a red tick and the caption
says so.
"""
from __future__ import annotations

from markupsafe import Markup, escape

W, H = 320, 96
PAD_L, PAD_R, PAD_T, PAD_B = 34, 14, 8, 18
PLOT_W = W - PAD_L - PAD_R
PLOT_H = H - PAD_T - PAD_B
SLOTS = 24

COLOR_ACTUAL = "#1a4f8b"
COLOR_REC = "#146c2e"
COLOR_BAND = "#d8efd9"
COLOR_LAMP = "#fff2c2"
COLOR_NOW = "#c2410c"
COLOR_FAKE = "#a01c1c"


def _x(slot: float) -> float:
    return PAD_L + PLOT_W * slot / SLOTS


def _scale(values: list[float]) -> tuple[float, float]:
    lo, hi = min(values), max(values)
    if hi - lo < 1e-9:
        lo, hi = lo - 1, hi + 1
    pad = (hi - lo) * 0.1
    return lo - pad, hi + pad


def _fmt(v: float) -> str:
    return f"{v:.0f}" if abs(v) >= 100 else f"{v:.1f}"


def chart(hours: list[dict], metric: str, current: float | None, unit: str,
          lamp_schedule: bool = True) -> Markup:
    """hours: analysis.json's "hours" (24 entries). metric: "rh", "temp" or
    "lux". current: the live value to mark, or None (0 is a value).
    lamp_schedule: the profile has lamp hours; without them every hour is
    "day" in the data and nothing is shaded. Returns SVG markup."""
    actual = [h.get(metric) for h in hours]
    rec_lines: list[float | None] = []
    bands: list[tuple[float, float] | None] = []
    if metric == "rh":
        rec_lines = [h.get("rh_rec") for h in hours]
    elif metric == "temp":
        bands = [(h["temp_rec_min"], h["temp_rec_max"])
                 if h.get("temp_rec_min") is not None and h.get("temp_rec_max") is not None
                 else None for h in hours]

    pool = [v for v in actual if v is not None] + [v for v in rec_lines if v is not None]
    for b in bands:
        if b:
            pool += list(b)
    if current is not None:
        pool.append(current)
    if not pool:
        return Markup(
            f'<svg class="spark" viewBox="0 0 {W} {H}" role="img" aria-label="no data">'
            f'<text x="{W / 2}" y="{H / 2}" text-anchor="middle" class="spark-empty">'
            "No data in the last 24 hours</text></svg>")
    lo, hi = _scale(pool)

    def y(v: float) -> float:
        return PAD_T + PLOT_H * (1 - (v - lo) / (hi - lo))

    parts = [f'<svg class="spark" viewBox="0 0 {W} {H}" role="img" '
             f'aria-label="last 24 hours of {metric}">']

    # Lamp-scheduled hours (light only) and the recommended temperature band.
    for i, h in enumerate(hours):
        if metric == "lux" and lamp_schedule and h.get("day"):
            parts.append(f'<rect x="{_x(i):.1f}" y="{PAD_T}" width="{PLOT_W / SLOTS:.1f}" '
                         f'height="{PLOT_H}" fill="{COLOR_LAMP}"/>')
        if bands and bands[i]:
            b0, b1 = bands[i]
            parts.append(f'<rect x="{_x(i):.1f}" y="{y(b1):.1f}" width="{PLOT_W / SLOTS:.1f}" '
                         f'height="{max(y(b0) - y(b1), 1):.1f}" fill="{COLOR_BAND}"/>')

    # Axis labels: the range shown, and the time span.
    parts.append(f'<text x="{PAD_L - 4}" y="{PAD_T + 8}" text-anchor="end" class="spark-axis">'
                 f'{_fmt(hi)}</text>')
    parts.append(f'<text x="{PAD_L - 4}" y="{PAD_T + PLOT_H}" text-anchor="end" '
                 f'class="spark-axis">{_fmt(lo)}</text>')
    parts.append(f'<text x="{PAD_L}" y="{H - 4}" class="spark-axis">24 h ago</text>')
    parts.append(f'<text x="{W - PAD_R}" y="{H - 4}" text-anchor="end" class="spark-axis">'
                 "now</text>")
    parts.append(f'<line x1="{PAD_L}" y1="{PAD_T + PLOT_H}" x2="{W - PAD_R}" '
                 f'y2="{PAD_T + PLOT_H}" stroke="#ccc"/>')

    def polyline(vals: list[float | None], color: str, dashed: bool) -> None:
        run: list[str] = []
        dash = ' stroke-dasharray="4 3"' if dashed else ""

        def flush() -> None:
            if len(run) == 1:
                cx, cy = run[0].split(",")
                parts.append(f'<circle cx="{cx}" cy="{cy}" r="2" fill="{color}"/>')
            elif run:
                parts.append(f'<polyline points="{" ".join(run)}" fill="none" '
                             f'stroke="{color}" stroke-width="2"{dash}/>')
            run.clear()

        for i, v in enumerate(vals):
            if v is None:
                flush()
            else:
                run.append(f"{_x(i + 0.5):.1f},{y(v):.1f}")
        flush()

    if rec_lines:
        polyline(rec_lines, COLOR_REC, True)
    polyline(actual, COLOR_ACTUAL, False)

    for i, h in enumerate(hours):
        if h.get("fake") and actual[i] is not None:
            parts.append(f'<line x1="{_x(i + 0.5):.1f}" y1="{PAD_T}" x2="{_x(i + 0.5):.1f}" '
                         f'y2="{PAD_T + 6}" stroke="{COLOR_FAKE}" stroke-width="2"/>')

    if current is not None:
        cx, cy = W - PAD_R, y(current)
        parts.append(f'<circle cx="{cx}" cy="{cy:.1f}" r="4" fill="{COLOR_NOW}"/>')
        anchor_y = cy - 6 if cy > PAD_T + 12 else cy + 14
        parts.append(f'<text x="{cx - 6}" y="{anchor_y:.1f}" text-anchor="end" '
                     f'class="spark-now">{_fmt(current)}{escape(unit)}</text>')
    parts.append("</svg>")
    return Markup("".join(parts))


def any_fake(hours: list[dict], metric: str) -> bool:
    return any(h.get("fake") and h.get(metric) is not None for h in hours)
