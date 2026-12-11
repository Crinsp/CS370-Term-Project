# Design Document (M2): Gecko Enclosure Humidity Advisor

Authors: Gerritt Ewing, Zoe Ebert. Status: DRAFT. Items marked **[PI]** need real evidence from the Pi; items marked **[TEAM]** need a decision from both partners.

User: Rosalie Endris, keeper of a gecko. The device is advisory only: it senses, logs, analyzes and displays on a LAN dashboard. It never controls the humidifier.

## 1. Architecture

```
 kernel:  I2C subsystem (/dev/i2c-1)            GPIO (DHT11 on GPIO4)
              |                                        |
        [sensord light]  2 Hz                [sensord dht]  0.5 Hz (kernel dht11 IIO, sysfs)
          raw I2C, our register code                   |
              |  SEQPACKET, 32 B record/msg            |  SEQPACKET, 32 B record/msg
              +----------------+-----------------------+
                               v  $CS370_RUN_DIR/hub.sock
                           [hub]  validates CRC/size/source, per-source LIVE/STALE/DEAD,
                               |  fuses latest-of-each into a 1 Hz snapshot
                +--------------+------------------------------+
                | every valid record, 2.5 rec/s               | 1 Hz status.json (tmp + rename)
                v  $CS370_RUN_DIR/store.sock                  v
            [store]  append-only log      [analysis] / [dashboard] read the snapshot
             fsync batch, CRC, seq            | ~1 Hz status
                                              v
                                        [dashboard]  LAN HTTP, read-only, serves status + history
 [supervisor]: parent of all of the above; restarts on exit/hang; writes heartbeat to log
```

Rates are targets, to be confirmed against measurements **[PI]**. DHT11 cannot be read faster than about 1 Hz and about 10% of reads fail; the light sensor is cheap and fast, so the two sources deliberately run at different rates and the hub reconciles them.

Every process is a separate C binary under `src/`. Python is limited to the dashboard front end and tooling.

**IPC contract (sensord, hub, store).**
- Transport: `AF_UNIX`, `SOCK_SEQPACKET`. Each message is exactly one `struct cs370_record` (`src/common/record.h`, 32 bytes). SEQPACKET keeps message boundaries, and a peer that dies shows up as EOF on the next read, so the hub learns about a dead sensord without waiting for a timeout.
- Sockets: the hub listens on `$CS370_RUN_DIR/hub.sock`, and every sensord connects to it. The store listens on `$CS370_RUN_DIR/store.sock`, and the hub connects to it. `CS370_RUN_DIR` defaults to `$XDG_RUNTIME_DIR/cs370`.
- Every fd is opened with `SOCK_CLOEXEC`/`O_CLOEXEC`, so a restarted child never inherits a stale socket. Every send uses `MSG_NOSIGNAL`, so a dead peer returns `EPIPE` instead of killing us with SIGPIPE.
- sensord does not buffer. If the hub is down, it keeps sampling, drops the samples and counts them, and reconnects with exponential backoff (0.5 s, doubling up to 8 s). The gap shows up in the store as a `seq` jump.
- The hub forwards every valid record to the store. While the store is down, the hub holds them in a bounded 256-record queue (about 100 s of data). When the queue overflows, the oldest records are dropped, counted, and logged.
- Invalid records (wrong size, bad CRC, unknown source) are rejected and logged, never forwarded.

**Liveness (hub), per source.** Thresholds are targets until the Pi measurements are in **[PI]**.

| State | Condition |
|---|---|
| LIVE | a valid, non-MISSING sample within 3 sample periods (DHT 6 s, light 1.5 s) |
| STALE | no valid sample for 3 periods, or the sensord connection closed |
| DEAD | no valid sample for 60 s |
| SUSPECT | the latest value failed the range or rate-of-change check (tracked separately from staleness) |

Every second the hub atomically replaces `$CS370_RUN_DIR/status.json` (write to a temp file, then `rename`). For each source, the file carries the state, the last value, its age, and the FAKE flag. The dashboard renders this state and never infers freshness on its own.

## 2. Mechanism mapping

| Menu item | Component | Justification from Rosalie's needs |
|---|---|---|
| **E** multi-process + supervisor | `sensord-*`, `hub`, `supervisor` | A dead sensor must never look like "humidity is fine". Each sensor runs in its own process, so a hung DHT11 read cannot stall light sampling or the dashboard. When a sensord dies, its SEQPACKET connection hits EOF and the hub marks that source STALE right away. If it stays silent for 60 s, the hub marks it DEAD. The supervisor restarts it, and the gap is visible in the log as a `seq` jump. The dashboard shows STALE or DEAD from `status.json` instead of the last value. |
| **D** crash-consistent storage | `store` | The drift model needs days of history and Rosalie's question after a bad night is "what happened", so the log must survive a power cut. Append-only fixed-size CRC records plus a recovery scan that truncates a torn tail. |

Not chosen, and why: A (kernel driver) adds no value for a 1 Hz sensor; B and C do not matter at DHT11 timescales (jitter of a few ms is irrelevant to humidity that moves over minutes); F has no rate pressure. We say this plainly rather than bolt on a mechanism.

## 3. Failure-mode table

| Component | Failure | Detection | System response | Log shows |
|---|---|---|---|---|
| sensord-dht | single read fails (checksum/timeout, ~10%) | read returns error | retry once after 2 s; report miss, no value | `dht miss n=<consecutive>` |
| sensord-dht | sensor unplugged / dead | N consecutive misses or no sample for 60 s | mark DEAD; dashboard banner; keep other sensor running | `dht DEAD since <ts>` |
| sensord-light | I2C NACK / bus error, or TSL2591 absent | errno from open/ioctl/read | send MISSING; reinit device, retrying a failed init with backoff (0.5 s up to 8 s); hub marks DEAD after 60 s with no valid sample | `light err errno=<n>` |
| any sensord | process killed (`kill -9`) | supervisor `waitpid` | restart with backoff, new generation id | `child dht died sig=9 restart=<n>` |
| any sensord | hang (alive, no output) | no heartbeat/sample within deadline | supervisor SIGKILL then restart | `child dht hung, killed` |
| hub | exits | supervisor; each sensord gets `EPIPE`/`ECONNREFUSED` | restart; each sensord counts dropped samples and reconnects with backoff (0.5 s up to 8 s) | `hub restart`, `sensord dht hub lost, dropped=<n>` |
| hub | store down / not yet started | `connect` fails or `EPIPE` on send | hold up to 256 records, reconnect with backoff (reset only after a connection stays up 10 s), drop the oldest on overflow | `hub store lost`, `hub store drop n=<total>` |
| hub | malformed record from a client | size != 32, CRC mismatch, or unknown source | reject the record, keep the connection; close it after 16 invalid in a row. At most 8 reject lines per 10 s, then a `hub reject suppressed n=<k>` summary | `hub reject fd=<fd> sensor=<dht\|light> reason=crc` (sensor= is from the client's last valid record; omitted if none yet) |
| sensord | dht11 driver/overlay missing | no dht11 device under sysfs | stay up and send MISSING every period; retry the search with backoff (0.5 s up to 8 s); hub marks DHT DEAD after 60 s; a restart is not needed when the device appears | `sensord dht no iio device`, then `sensord dht iio device found <dir>` |
| store | power cut mid-write | CRC/length check at startup scan | truncate to last good record; continue | `recover truncated <bytes>` |
| store | disk full | `write` returns ENOSPC | stop appending, dashboard flag, keep sensing | `store ENOSPC` |
| supervisor | dies | systemd (or runner) restarts it; children detect parent loss and exit | clean restart; orphan fds closed | `supervisor start gen=<n>` |
| clock | jump (no RTC, NTP step) | monotonic vs wall delta | order by monotonic + seq, wall time is advisory | `clock step <s>` |
| any | sensor value implausible | range / rate-of-change check | mark SUSPECT, do not feed model | `dht suspect rh=<v>` |

Rule from CLAUDE.md: stale, dead or implausible data is shown as such, never as the last good value.

**[TEAM] Known limitation (2026-12-08): no hang detection.** `src/supervisor/`
is still a stub (`"supervisor: not implemented yet"`). Every row above that
reads "supervisor restarts" actually works today -- but via systemd's own
`Restart=on-failure` on each daemon's unit, triggered by the process
*exiting*, not by a real supervisor process. The one row that is genuinely
unimplemented, by any mechanism, is "hang (alive, no output)": nothing in
this project currently notices a daemon that stays alive but stops making
progress, so it would neither restart nor log anything. Accepted as a known
gap going into the 48 h soak (the status/heartbeat work covers liveness
*reporting*; a real watcher that acts on it is a separate, larger piece -- a
full new C component with its own test suite, not a quick patch). If the
soak surfaces an actual hang, that is itself useful evidence for why this is
worth building next, not a sign the soak failed.

## 4. Storage and data

- Record: fixed 32 bytes, little-endian, no padding, defined in `src/common/record.h` (the header is the source of truth; `tests/c/test_record.c` checks every offset):

| Offset | Field | Type | Meaning |
|---|---|---|---|
| 0 | `mono_ns` | u64 | `CLOCK_MONOTONIC` ns: ordering and duplicate detection |
| 8 | `seq` | u32 | per-source sequence number |
| 12 | `wall_s` | u32 | unix seconds, advisory only (the clock can jump) |
| 16 | `lux` | f32 | TSL2591 lux; 0 unless `source = light` and not MISSING |
| 20 | `rh` | u16 | %RH x10; 0 unless `source = dht` and not MISSING |
| 22 | `temp_c` | i16 | degC x10; 0 unless `source = dht` and not MISSING |
| 24 | `source` | u8 | 0 = dht, 1 = light |
| 25 | `flags` | u8 | bit 0 FAKE, bit 1 SUSPECT, bit 2 MISSING; 0 = real |
| 26 | `reserved` | u8[2] | must be zero |
| 28 | `crc32` | u32 | IEEE CRC-32 of bytes 0-27 |

- On the Pi, the DHT11 reported temperature in 0.1 degC steps and humidity in whole %RH, so `rh` is a multiple of 10 today and `temp_c` is not; the x10 covers both. A failed DHT read is a MISSING record (value fields zero), never a zero reading.
- Valid record (`cs370_record_valid()`, used by hub and store): CRC matches, `source < 2`, no undefined flag bits, `reserved` is zero, `lux` is finite and >= 0, and fields that do not apply to the source (or any value field of a MISSING record) are zero. Anything else is rejected and logged.
- SUSPECT bounds (targets, to confirm against Pi data **[PI]**): DHT11 temperature outside 0-50 degC or RH outside 20-90 %, or a change of more than 5 degC or 20 %RH between consecutive samples; light outside 0-88000 lux (TSL2591 range) or a jump that is not explained by gain change.
  - Implemented scope (issue #31): sensord-light applies only the saturated-channel check, not the absolute 0-88000 lux bound or the "jump not explained by gain change" rule above. Gain and integration time are fixed at startup (section 5), so every real jump is, by that rule's own wording, "not explained by a gain change" -- and a lamp switching on or off is exactly the legitimate step change this sensor exists to show, not something to suppress as SUSPECT. The absolute bound is not reachable at this fixed gain/integration combination in practice; revisit if that ever changes.
- Rate: 2 Hz light + 0.5 Hz DHT = 2.5 records/s, 32 B x 2.5 = 80 B/s, about 6.9 MB/day.
- Data dir: `$CS370_DATA_DIR`, default `~/.local/share/cs370/data` (never `/srv/cs370` — that's the deployed release, overwritten every deploy).
- Segments: `seg-<boot_id>-<index>.cs370`, 32-byte header (magic, format version, boot_id, advisory boot wall-clock) followed by records. New segment every boot (fresh `boot_id`, index 0) and whenever the current one reaches 8 MiB (about a day at the design rate; overridable via `CS370_SEGLOG_MAX_BYTES` for tests).
- Boot ordering: `mono_ns` resets every reboot, so cross-boot order comes from a persisted monotonic counter (`<data_dir>/boot_id`), not the wall clock.
- Retention: keep 14 days (about 100 MB at 80 B/s, small next to the Pi's 32 GB card; overridable via `CS370_RETENTION_DAYS` for tests), rotate by segment file and delete the oldest; the dashboard reads history from the log, not from memory. Age is file mtime against the wall clock, which (per the clock failure mode above) is advisory: a Pi that boots with no RTC and a wrong clock can delete nothing for a while (clock behind) or delete early (clock jumped forward) until it steps.
- Durability: `write` per record into a buffered segment, `fdatasync` every 13 records or 5 s, whichever is first; at the design rate the 5 s timer governs steady state (13 records takes ~5.2 s) and the count is a burst backstop. The loss window is at most 5 s and is recorded as a measured number in the evaluation.
- Recovery: on start, scan the tail segment (the previous boot's last one), verify CRC, truncate at the first bad record.
- Replayed or synthetic records carry `flags=fake` and the dashboard and logs label them.

## 5. Constraints and substitutions

| Ideal | Actual | Cost |
|---|---|---|
| SHT45 RH/temp (+/-1% RH, 0.1 C) | DHT11 (about +/-5% RH, whole-percent RH, 0.1 C steps seen, 1 Hz, about 10% missed reads **[PI]**) | cannot resolve small drifts; the model works on trends over minutes, and claims are narrowed accordingly |
| DS18B20 second temperature | none | no independent temperature cross-check; light sensor is the second source |
| Actuator-in-the-loop control | advisory only | no closed-loop result to measure; evaluation is prediction quality, not control quality |
| Months of enclosure data | days of provoked episodes | claims limited to episodes we induce (lamp on/off, vent open, misting) |
| DHT11 read with timing we control | kernel `dht11` IIO driver (`dtoverlay=dht11,gpiopin=4`), read through sysfs | the bit timing is the kernel's, not ours (DHT timing is not one of our chosen mechanisms); bit-banging 26-70 us pulses from userspace is exactly where scheduling jitter breaks reads; the overlay claims GPIO4, so the Python `adafruit_dht` path no longer works on the Pi. Fallback: libgpiod v2 edge timestamps |

**Pi evidence (2026-10-27, piewing, kernel 6.18.50+rpt-rpi-v8 aarch64, libgpiod 2.2.1).**

TSL2591, alive (no Python; raw `i2c-tools` using the same register addresses the C backend uses):
- `i2cdetect -y 1`: device at 0x29, nothing else on bus 1.
- ID register (`i2cget -y 1 0x29 0xB2`) returns `0x50`, the TSL2591 part ID.
- After writing ENABLE = PON|AEN (`0xA0` ← `0x03`), the status register's AVALID bit is set.
- Channel counts (`0xB4`–`0xB7`) were near 0 at medium gain in the dark room and steady, non-zero at maximum gain. The counts scale with the CONTROL (`0xA1`) gain setting. Gain was restored to medium (`0x10`).
- Implementation note: on this bus, SMBus word reads return only one byte per register. The C backend reads C0DATAL..C1DATAH (4 bytes) as one block starting at command `0xB4`, not as two word reads.

TSL2591 lux (the C sensord reimplements what `adafruit_tsl2591` does in Python): read C0 (visible + IR, `0xB4`/`0xB5`) and C1 (IR, `0xB6`/`0xB7`); with integration time `ATIME_ms` and gain multiplier `G` (medium = 25x, max = 9876x), `CPL = ATIME_ms * G / 408.0` and `lux = max((C0 - C1) * (1 - C1/C0), 0) / CPL`. A saturated channel (36863 counts at 100 ms integration, 65535 at longer times) is reported as SUSPECT. Gain and integration time are fixed at startup so lux stays comparable over time.

DHT11 (2026-10-28): before the change `/boot/firmware/config.txt` had no `dht11` line and `/sys/bus/iio/devices/` was empty. With `dtoverlay=dht11,gpiopin=4` added under `[all]` and a reboot, the kernel exposes `/sys/bus/iio/devices/iio:device0` named `dht11@4`; the name carries the GPIO number, so sensord must match the `dht11` prefix, not the exact name. 20 reads, 2 s apart, returned `in_temp_input` = 17800 to 18300 and `in_humidityrelative_input` = 39000 to 47000. These are milli-units (17.8 to 18.3 degC, 39 to 47 %RH), so the sensord divides by 100 to get the record's x10 units. A read error from sysfs becomes a MISSING record. No read failed in the 20, so the ~10% miss rate is still an unverified estimate **[PI]**; a longer run is pending, and the raw capture will go in `docs/evidence/`.

## 6. Evaluation plan

| Measurement | Method | Target |
|---|---|---|
| Sample-to-log latency distribution | timestamp at sensord read vs at log append; p50/p95/p99, idle and under CPU stress | p99 under 250 ms (to confirm) |
| Per-process CPU and RSS | heartbeat series over the 48 h soak | RSS flat (no leak), CPU under 10% |
| Domain metric: band-exit prediction | N provoked episodes labeled by us; compare drift model with a plain threshold on lead time, misses, false alarms | model alerts earlier than threshold with no more false alarms |
| Fault injection | `kill -9` each child, unplug each sensor 10 min, power cut mid-write | each row in section 3 produces its log line and recovers |
| Durability | cut power at random during writes, repeat M times | zero corrupt records read back; loss window within 5 s |

### Results (2026-12-06)

Durability (issue #34), most representative run so far (see the
corrupt-record count caveat below before calling this final):
`docs/evidence/2026-12-06-durability-10cycle-randomized-run.csv`, via
`scripts/durability_cycle.sh` (forces an unclean reboot through
`/proc/sysrq-trigger` once per cycle, cut timing randomized 5-35 s per
cycle so cuts land at random phases of the sensors' write cycle, as #34
asks for rather than a fixed interval) and `scripts/durability_measure.py`
(measures the loss window and corrupt-record count on the next boot).
**10/10 cycles, loss window 0.000-4.905 s** — within the 5 s target in
every cycle.

Corrupt-record count caveat: this run's segments were scored with a
version of `durability_measure.py` that filtered by a segment's *header*
boot_id and skipped any segment whose header was unreadable (too short to
decode at all) without counting it as corrupt -- exactly the shape a torn
header write from this test's own power cut would take. That bug is fixed
(segments are now attributed by filename, `seg-<boot_id>-<index>.cs370`,
and a missing/bad header counts as corrupt on its own; see
`tests/test_durability_measure.py`), but the fix came after this run, and
the per-boot segment files it measured no longer exist to re-score (each
boot's data directory is gone by the next cycle's write/rotation). The
run's reported count was 0, but **that count is not verified against the
one failure mode the bug could have hidden**; treat it as provisional
until a fresh run with the fixed script reproduces 0 corrupt records.

Note on what the count counts: it is a count of *findings*, not of
corrupt segments -- a bad header with a nonzero trailing tail adds 2 (one
for the unreadable header, one for the tail, since a bad header is never
touched by the store's own recovery scan and so that tail can never be a
benign in-progress-recovery race; see `durability_measure.py`'s
`_scan()`). Intentional, not a double-count bug.

Superseded/earlier evidence, kept rather than deleted, each not the
most-representative number above for the reason given:

- `2026-12-06-durability-5cycle-run.csv` — 5 cycles, fixed 20 s interval
  (early validation run, same fixed-interval caveat as below). Loss window
  2-5 s.
- `2026-12-06-durability-10cycle-fixed-interval-run.csv` — 10 cycles, fixed
  20 s interval. Loss window 1-3 s. A fixed 20 s is an exact multiple of
  both sensors' write periods (0.5 s light, 2 s DHT, `src/sensord/main.c`),
  so every cut landed at close to the same phase of the write cycle — not
  the "at random" #34 asks for.
- `2026-12-06-durability-10cycle-randomized-run-partial-cycle0-lost.csv` —
  a 10-cycle attempt with the randomized cut timing above. Cycle 0's
  result row was lost to a separate, since-fixed bug: `results.csv` was
  extended with a plain `>>` append, raced by the same unclean power cut it
  was measuring, which left the row as a block of NUL bytes.

All of the above were also scored with the pre-fix `durability_measure.py`
and carry the same corrupt-count caveat as the run above.

## 7. Ownership and AI-use plan

Contributions so far: Gerritt set up the repo, the deploy and test scaffolding, the dummy/fake sensor code, and wired and configured the sensors on the Pi. Zoe drove the project design, including choosing the two-sensor idea, and wrote the README contributions.

Ownership (first authorship and answerability, not exclusivity) **[TEAM]**:

| Subsystem | Owner |
|---|---|
| sensord-dht, sensord-light | Zoe |
| hub: the M3 pipeline that fuses both sensors (merge, liveness, status snapshot, forwarding to store) | Gerritt |
| record format (`src/common/record.h`) | Zoe |
| store (format, recovery) | Zoe |
| analysis (drift model) | TBD |
| supervisor, dashboard | shared |

Gerritt owns the hub, the cooperating-sensors pipeline. Zoe owns everything that feeds records into the hub and on to the store (sensord, record format, store).

Claude Code is used for: exploring, drafting from approved plans, tests, adversarial review of diffs. It is not used for: the drift model's design decisions, the failure-mode table claims, or anything at runtime. Boundary kept visible by: no network client in `src/` (the only socket is the LAN listener; a CI grep checks for `connect(`/curl/http client usage), and no model files in the tree.
