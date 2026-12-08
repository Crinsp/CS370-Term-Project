# 10. Analysis: recommended humidity

Status: implemented (`src/analysis/`). Owner: Gerritt. Display: `dashboard/prediction.py`, `dashboard/charts.py` (shared).

## The user's question

The keeper mists Koba's tank on a fixed schedule (2 minutes every 4 hours) and wants humidity to stay at or above 50 %. They are thinking about switching to "mist whenever RH drops below 50 %". Both questions come down to one number the sensors can measure and the keeper can't: **how fast the tank dries out between mists.** From that rate, the device can say what humidity to aim for right after a mist so the low point before the next one is still acceptable, and what either schedule would do.

The device only advises. It never runs the humidifier (CLAUDE.md). The keeper reads the recommendation on the dashboard and decides.

## Inputs

- The rollup's per-minute RH, temperature and lux means for the 24 hours ending at the current hour (`<data>/rollup/roll-YYYYMMDD.cs370r`, read-only, CRC-checked by `rollup_row_valid()`). A minute with no good samples is NAN, never 0. A minute whose row counted FAKE samples marks the whole result FAKE.
- The active profile (`src/profile/`, validated by the same C code as everywhere else): the target RH band, the lamp hours (which minutes count as "lamp on") and the optional `mist_every_min` / `mist_run_s` schedule.

There is no stored state. Each run (once a minute) recomputes everything from the files, so a restart or a crash loses nothing.

## Method

1. **Find the mists.** A mist is a rise of at least 3 %RH within 5 minutes, measured from the lowest good minute in that window. The DHT11 reports whole percent with about ±1 of noise, so 3 is the smallest rise that noise alone does not produce. The peak is the highest minute in the following 15 minutes. A new mist can't start within 20 minutes of the last one.
2. **Fit each dry-down.** From 3 minutes after a peak to just before the next mist, fit a least-squares straight line to the good minutes. A dry-down needs at least 20 good minutes spanning at least 30, or it is skipped. The stretch before the first mist counts too (it is the tail of an earlier dry-down), and with no mists at all the whole window is one dry-down.
3. **Lamp on vs lamp off.** Each dry-down is labeled by whether the lamp was scheduled on for most of it, and the drying rate is the median slope of each group. The lamp heats the tank (78 °F vs 68 °F) and changes how fast it dries, so one combined rate would be wrong for both halves of the day.
4. **Recommend.** Using the steeper of the two rates `s` (%RH/min) and the interval `I` (from the profile, otherwise the median gap between detected mists):
   - peak after a mist = `rh_min + 2 + |s| * I` (2 %RH margin for the DHT11's accuracy);
   - if that peak exceeds `rh_max`, no single mist can last the interval inside the band: suggest misting every `(rh_max - rh_min - 2) / |s|` minutes instead, and aim for `rh_max` after each mist;
   - the recommended average is the peak minus half the drop over one interval;
   - the advice is `ok` if the measured mists already reach the peak (within 1 %RH), otherwise `raise_peak`; with no mist detected to compare against, it is `aim` (the recommendation without a claim about the current mists);
   - a suggested interval is never shorter than 60 minutes, the shortest interval whose dry-downs the method can still fit (the profile refuses shorter schedules for the same reason);
   - if RH falls slower than 0.05 %RH/h, the advice is `not_drying`;
   - with no usable dry-down or no known interval, the advice is `insufficient_data`, and nothing is recommended.
5. **Predict.** Night (lamp-off) minutes are judged against the profile's night RH band when it has one. The next mist is the last detected one plus whole intervals (a mist that a data gap hid still happened on the keeper's schedule). If no mist has been detected yet, assume a full interval and say so. The low before the next mist is `rh_now + s * minutes_to_next_mist`, using the current lamp state's rate. A rate flatter than 0.05 %RH/h counts as not falling (it is fitting noise). `rh_now` must be at most 10 minutes old, or there is no prediction.
6. **Threshold alternative.** For "mist when RH < 50 %": each mist raises RH by about the median measured rise, and it then takes `rise / |s|` minutes to fall back, so the humidifier would run about that often.

Every constant above is in `analysis.h`, with the reason next to it. They are judgment calls for this tank and sensor, not derived values.

## Output

`$CS370_RUN_DIR/analysis.json`, atomically replaced each run (temp file, fsync, rename, like the hub's `status.json`). It always has `generated_at`, `available` and `advisory_only: true`. When unavailable (no active profile, profile invalid, clock not set) it carries a plain `reason`. Otherwise it has the advice, the numbers above (`null` when unknown), the counts behind them (mists, dry-downs) and 24 hourly entries: the measured means, the recommended RH for that hour (the recommended peak decaying at the fitted rate since the peak of the hour's last mist, floored at that hour's band minimum), the temperature target band for that hour (night band when the lamp is off), and whether the lamp was scheduled on.

The dashboard treats a file older than 180 s as unavailable and says so.

## Logs (for the soak and the evaluation)

- `analysis start ...` and `analysis alive runs=... rows=... rejected=... available=... advice=... mists=... fake=... rss_kb=...` every 30 s;
- `analysis mist detected at=<unix> rise=... peak=...` once per new mist, with that mist's own rise and peak (mists already in the window when the daemon starts are not re-logged);
- `analysis hourly rh_now=... predicted_low=... horizon_min=... rec_after_mist=... ...` once per wall-clock hour;
- `analysis advice X -> Y`, `analysis available ...`, `analysis unavailable: <reason>` on changes only.

## Failure behavior

| Situation | What happens |
|---|---|
| no rollup data / sensor dead | no dry-downs, so `insufficient_data`; `rh_now` null; charts show gaps |
| sensor stale > 10 min | no prediction (`predicted_low_rh` null); the advice from history stays, labeled |
| corrupt rollup row | skipped, counted in `rejected`, first 8 logged |
| no or invalid profile | `available: false` with the validator's reason |
| FAKE data in the window | `fake: true`; the dashboard shows FAKE on the widget and charts |
| run dir write fails | logged, `write_failures` counted; the dashboard sees the file go stale |
| clock not set (before 2025) | unavailable: the history can't be lined up with "now" |

## Limitations

- **A straight line is a narrow claim.** RH approaches room humidity roughly exponentially, so over a long dry-down a line overstates the late drying rate. Over a 4-hour interval this errs toward recommending more humidity, which is the safe direction for this user.
- **Heat and humidity interact.** Relative humidity falls when the heater warms the air even if no water leaves. Separate lamp-on and lamp-off rates absorb most of this; heater cycling inside a period is not modeled.
- **DHT11.** ±5 %RH accuracy and 1 %RH resolution. The 2 %RH margin covers resolution, not the full accuracy range.
- **Mist detection** can miss a very small mist (rise under 3 %RH) or count a door opening that raises RH. The evaluation measures this.
- **The run time of a mist** (`mist_run_s`) is stored but not used yet: the model doesn't relate seconds of misting to %RH of rise.

## Evaluation

The domain metric (`06-evaluation.md`): over the soak, compare each hourly `predicted_low` line with the lowest RH actually recorded before the next mist (from the rollup), as an error distribution. Compare that against the plain alternative, "the low will equal the last cycle's low". Also count detected mists against the keeper's schedule (6 a day) as the detection rate.
