# Dashboard (stub)

The web GUI is **not built yet**. This directory holds the part that is
defined, so whoever builds the GUI has a contract to work to.

Open question first: `docs/design/01-architecture.md` draws the dashboard as a
C binary under `src/`; CLAUDE.md allows Python for the dashboard/UI. Pick one
and update the other doc. `api.py` is plain Python and works as the handler
layer either way (a C server would need its own port of it).

## Rules the GUI must follow (CLAUDE.md)

- LAN only; no outbound requests, no push, no email. Must work with the network cable unplugged.
- Advisory only: show, never control.
- A dead, stale or implausible sensor is stated plainly, never shown as a last-good value.
- Replayed or synthesized data is labeled FAKE wherever it appears.

## `GET /api/history` (implemented in `api.py`: `handle_history()`)

Query: `metric` (`rh`|`temp`|`lux`, required), `from`, `to` (unix seconds;
default the last 30 days), `step` (seconds, multiple of 60; default about 500
points). `from` is clamped to the 365-day retention window.

Response (200):

```json
{
  "metric": "rh", "unit": "%RH", "from": 1767225600, "to": 1769817600, "step_s": 3600,
  "points": [{"t": 1767225600, "min": 41.0, "max": 52.0, "mean": 46.1, "minutes": 60,
              "n_total": 150, "n_used": 140, "n_suspect": 4, "n_missing": 6,
              "n_fake": 0, "fake": false}],
  "gaps": [{"from": 1767300000, "to": 1767310800}],
  "fake": false,
  "problems": [],
  "generated_at": 1769817650, "retention_days": 365, "clamped_from": false,
  "clock_advisory": "Times are wall-clock seconds and may be wrong if the Pi's clock jumped."
}
```

How to draw it honestly:

- `fake: true` / a point's `fake`: label it FAKE. Never blend it silently into real data.
- `min`/`max`/`mean` of `null`: the bucket had rows but no good samples (sensor missing or suspect). Show "no good samples", not zero.
- `gaps`: time with no data at all. Draw a break; never interpolate across it.
- `n_suspect`, `n_missing`: show them; a bucket with many is less trustworthy.
- `problems` non-empty: some history rows were corrupt or torn. Say so.
- 400 for bad parameters, with `{"error": "..."}`. A missing rollup directory is a 200 with one gap covering the range and a problem message.

## TODO (teammate)

- HTTP server bound to the LAN interface only, serving `/api/history` and the page.
- Charts for rh, temp and lux; range picker (day / week / month / year); a visible FAKE badge.
- Live status panel from the hub's `status.json` (the hub does not write it yet, `src/hub/main.c`).
- Profile editor (see the profiles section, added with the profile format).
