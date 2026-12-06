# Prompt log

Annotated episodes of working with the coding agent (Claude Code), 6-10 per
the course process in CLAUDE.md. Each episode names the raw transcript it
came from (`~/.claude/projects/<dir>/<session>.jsonl`, copied out at each
milestone as `zoe-transcript-<date>.jsonl`), what we asked, what the agent
did, and what we learned. These ten are Zoe's; Gerritt's go below his own
when he adds them.

---

## Episode 1: the CI failure was real, but the auto-generated summary blamed the wrong line

- **Date / who:** 2026-10-28/29, Zoe (on Gerritt's Pi account)
- **Transcript:** `zoe-transcript-2026-10-28.jsonl`, session `267beed1-d21b-490c-b217-9ab7ec88e9d8`
- **Work:** shared SEQPACKET socket helpers, PR #35 (`src/common/ipc`)

**Context.** A push to `ipc-helpers` failed CI. The user pasted an
AI-generated failure summary into the prompt.

**Prompt (verbatim).**
> new commit failed: <pasted_content id="4259"> The job failed because the
> IPC test suite hit a real assertion failure in tests/c/test_ipc.c...
> `lstat(path, &after) == 0 && S_ISSOCK(after.st_mode) && after.st_ino !=
> before.st_ino` ... ipc: listen: another listener is live on
> /tmp/cs370-test-ipc-c3g3Z3/rt.sock: Address already in use ... the socket
> file was not being replaced as expected.

**What the agent did.** It did not start from the pasted summary. First
words: "The CI summary blames the wrong thing. The `another listener is
live` log line comes from the earlier check where that refusal is the
expected result. I'll pull the actual log to see exactly which assertions
failed." It ran `gh run list` / `gh run view --log-failed` to get the raw
CI log, read `tests/c/test_ipc.c:188-212` itself, reproduced the fix in a
scratch worktree (`git worktree add ../cs370-ipc-fix ipc-helpers`), then
rewrote the "stale socket replaced" check to prove replacement
behaviorally (connect and accept through the new listener) instead of
comparing inode numbers. Verified with `make test`, a UBSan build, and a
run from `/dev/shm` to rule out filesystem quirks, before committing and
watching CI go green (`gh run watch`).

**Root cause.** The socket-replacement code was never broken. The test
itself asserted the new file got a *different inode* than the stale one it
had just unlinked; on CI's `/tmp`, the kernel reused the just-freed inode
for the new file, so the assertion failed even though `listen()` had
already replaced the file correctly one line earlier. The Pi's filesystem
doesn't reuse inodes the same way, so this was invisible locally.

**What we did with it.** Committed the stronger, behavior-based test as
Zoe, pushed, confirmed CI passed.

**Annotations / lessons.**
- An AI-written CI failure summary is still a guess, not evidence; the
  team's "no fixes from a verbal description" rule (CLAUDE.md, written for
  hardware bugs) applies just as well to automated summaries of a log the
  agent can go read itself.
- Inode reuse differing between the Pi and CI's filesystem is exactly the
  kind of thing that looks "flaky" until you control for it directly.

---

## Episode 2: measured the real socket capacity instead of guessing a test constant

- **Date / who:** 2026-10-28/29, Zoe (on Gerritt's Pi account)
- **Transcript:** `zoe-transcript-2026-10-28.jsonl`, session `267beed1-d21b-490c-b217-9ab7ec88e9d8`
- **Work:** hub forwarding to the store, PR #36 (re-landed later as #38)

**Context.** A pasted review raised a concern about the hub's 256-record
drop queue and `store_lost`'s backoff reset; testing it needed a record
count that reliably fills an unread SEQPACKET connection's kernel buffer
without overflowing the hub's own queue.

**What the agent did.** Rather than pick a number, it said: "I'll check the
claims the review makes and measure one thing before changing anything...
I need to know how many records fit in an unread SEQPACKET connection."
It wrote and compiled a throwaway probe in the scratchpad (`cap.c`): an
`AF_UNIX`/`SOCK_SEQPACKET` pair, client set non-blocking, sending 32-byte
messages until `send()` returned `EAGAIN`. Output: `accepted conn holds
278 records before Resource temporarily unavailable`; it cross-checked
against `/proc/sys/net/unix/max_dgram_qlen` (`512`). It used the measured
278 to size the full-socket case in `tests/c/test_hub.c`, and switched that
test to poll the hub's reported state instead of sleeping a fixed time.

**Root cause / outcome.** No bug here — the point is what didn't happen: no
guessed/arbitrary constant went into a test that would otherwise pass or
fail depending on the kernel it happened to run on.

**Annotations / lessons.**
- "Measure the real number on this system" generalizes past hardware: it's
  the same discipline applied to a kernel buffering limit instead of a
  sensor reading.

---

## Episode 3: real Pi evidence, captured and labeled, with a stale-PDF flag nobody asked for

- **Date / who:** 2026-10-28/29, Zoe (on Gerritt's Pi account)
- **Transcript:** `zoe-transcript-2026-10-28.jsonl`, session `267beed1-d21b-490c-b217-9ab7ec88e9d8`
- **Work:** "both sensors electrically alive" milestone evidence, PR #37

**Prompts (verbatim).**
> right now i just need to submit "Design document (Section 8); both
> sensors electrically alive; transcripts copied out"... M2 is the design
> PDF ... M3 is an output of the sensors just working at all...

> save the sensor evidence file to the repo

**What the agent did.** First ran the hardware checks directly, read-only,
confirming nothing else was using the sensors (`cs370.service` inactive, no
`sensord`/Python sensor process running): `i2cdetect -y 1` (TSL2591 only at
`0x29`), `i2cget -y 1 0x29 0xB2` → `0x50` (correct part ID), looped reads of
`/sys/bus/iio/devices/iio:device0/{in_temp_input,in_humidityrelative_input}`
(`18600/47000`, `18300/47000`, `18300/47000`), confirmed the `dht11`
overlay line in `/boot/firmware/config.txt`. While locating transcripts to
copy out, it noticed on its own that `docs/M2_DesignDoc.pdf` was committed
*before* a same-day "M2: correct DHT11 evidence in DESIGN.md" edit, and
flagged — unprompted — that the PDF might now be stale relative to the
corrected design doc. On the second prompt, it created a fresh branch off
`origin/main`, re-ran all the checks fresh (5 DHT11 reads this time) via a
self-documenting shell script that echoes each command before running it,
wrote the output to `docs/evidence/2026-10-28-sensors-alive.txt` headed
explicitly `# REAL hardware readings from the Pi (not fake or replayed
data)`, committed as Zoe, and opened PR #37 noting "Written by Zoe on
Gerritt's account; Gerritt to review."

**What we did with it.** Merged #37; the stale-PDF flag went to Gerritt to
check before the milestone submission.

**Annotations / lessons.**
- CLAUDE.md's fake-data-labeling rule cuts both ways: real data gets
  labeled "real" and uncontended just as plainly as fake data gets labeled
  FAKE.
- The useful catch here wasn't something we asked for (a possibly-stale
  PDF next to a corrected design doc) — worth noticing when the agent
  surfaces something adjacent to the task, not just the task itself.

---

## Episode 4: crash recovery only looked one boot back; we chose to fix it, not just document the limit

- **Date / who:** 2026-12-05, Zoe (on Gerritt's Pi account)
- **Transcript:** `zoe-transcript-2026-12-05.jsonl`, session `8a3e1db1-16a5-4457-bdb2-728c9d86a953`
- **Work:** store crash-recovery scan, PR #60 (closes #26)

**Context.** Pasted review, top finding: "`src/store/main.c:421` and
`src/store/seglog.c:271`: recovery only looks at `boot_id - 1`. If a boot
bumps the counter but never creates a segment, the older torn segment is
never repaired... A loop over all `seg-<id>-0` files with `id < boot_id`
would close the gap."

**What the agent did.** Verified the claim against the real code and
against `test_recover_boot_id_gap`, which already documented the gap as an
accepted limitation rather than a tested-and-fixed case. Instead of
assuming an answer, it used `AskUserQuestion` to ask whether to fix the gap
now or keep documenting it as out of scope. The answer: fix it. It
rewrote `seglog_recover()` to walk backward (`for (id = prev_boot_id; id >
0; id--)`) until it finds an existing `seg-<id>-0.cs370`, stopping
immediately on any non-`ENOENT` error, updated the doc comment in
`seglog.h`, and rewrote the test to assert the gap is now closed instead of
asserting it stays torn. Verified with a clean `make test` and a UBSan
build before committing on "yes please commit."

**Root cause.** A boot that bumps the persisted `boot_id` counter and then
dies before creating its segment (ENOSPC, a kill, etc.) would permanently
strand a real torn segment one boot further back than recovery ever looked.

**Annotations / lessons.**
- `AskUserQuestion` was the right move for a scope call like this one —
  "fix now vs. document as a known limit" is a product decision, not
  something to default silently either way.

---

## Episode 5: the agent caught that it was about to act on the wrong review

- **Date / who:** 2026-12-05, Zoe (on Gerritt's Pi account)
- **Transcript:** `zoe-transcript-2026-12-05.jsonl`, session `8a3e1db1-16a5-4457-bdb2-728c9d86a953`
- **Work:** same store crash-recovery PR (#60)

**Context.** The agent had launched its own `/code-review high
origin/main...HEAD` in the background (correctness-focused: heartbeat
timing, the boot_id-1 gap above, CRC-check duplication). Before it could
act on those findings, the user pasted a *different*, test-coverage-focused
review and said:

**Prompt (verbatim).**
> this is the claude review right? if so disregard for now and focus on
> test cases: <pasted content>

**What the agent did.** It did not merge the two sets of findings. Its
reply: "This isn't the review I ran — my code-review findings above were
about correctness..., not test coverage. This pasted feedback is a
different, test-coverage-focused review. I'll set my earlier findings
aside and add the missing test cases." It then verified a supporting
assumption with a quick check (`open(O_RDWR)` on a directory returns
`errno 21`) before writing the missing tests the pasted review asked for.

**What we did with it.** The missing test cases (corrupt mid-file record,
untouched bad header, a syscall-failure path, a `store_open_log`-level
test, the boot-id-gap scenario) got added; the correctness-review findings
from the agent's own background run got picked up separately afterward
(episode 4 came from that round).

**Annotations / lessons.**
- Worth noting as a confirmed-good pattern, not a correction: two reviews
  were live at once (the agent's own, and a pasted one) and it correctly
  told them apart instead of silently conflating them. Good instinct to
  keep encouraging.

---

## Episode 6: the same "silent failure leaves the log reporting healthy" bug, found a second time

- **Date / who:** 2026-12-05/06, Zoe (on Gerritt's Pi account)
- **Transcript:** `zoe-transcript-2026-12-05.jsonl`, session `8a3e1db1-16a5-4457-bdb2-728c9d86a953`
- **Work:** segment rotation and retention, PR #61 (closes #27)

**Context.** Pasted review, marked **Blocking**: "`seglog_rotate()` (about
line 297) and `seglog_close()` (about line 524): a failed close during
rotation leaves the log looking healthy... This is the same bug class the
PR fixes in `open_segment()`."

**What the agent did.** "Let me verify the blocking claim against the
actual code before fixing anything." Confirmed `seglog_close()` only set
`rc = -1` and logged on a `close()` failure, without flipping the log's
state to stopped — so `l->state` stayed `SEGLOG_OK` with `fd == -1`, and
the heartbeat would keep reporting "ok" for a log that could never append
again. Fixed by capturing `errno` and calling `stop(l, e, "close segment",
0)` before returning, with a comment noting it's the same bug class the PR
already fixed elsewhere. Added `test_rotate_close_failure_marks_stopped`,
injecting the failure by closing the real fd out from under
`seglog_close()` so its own `close()` call fails with `EBADF`. Verified
clean on `make test` and UBSan before committing.

**Root cause.** A second instance, in a second function, of "a non-fatal
syscall failure doesn't flip state to stopped" — the exact bug class
CLAUDE.md's advisory-only rule exists to prevent: a stale "ok" status
standing in for a log that has silently stopped appending.

**Annotations / lessons.**
- Finding the same bug class twice in one PR is a sign to grep for the
  pattern (every `close()`/`write()` call near a state field), not just
  fix the two reported instances and move on.

---

## Episode 7: the log-reader tool could hide its own corruption finding behind exit code 0

- **Date / who:** 2026-12-06, Zoe (on Gerritt's Pi account)
- **Transcript:** `zoe-transcript-2026-12-05.jsonl`, session `8a3e1db1-16a5-4457-bdb2-728c9d86a953`
- **Work:** `tools/dump_log.py`, PR #62 (closes #28)

**Context.** Pasted review: "`tools/dump_log.py:259-264`: a bad-header
segment is skipped entirely and the exit code is still 0. The description
says bad headers are reported rather than hidden... The same applies to
bad-CRC records and torn tails: main returns 0 even when it prints BAD
CRC." Also flagged that `decode_record` only partially mirrored
`cs370_record_valid()` (missed unknown flag bits, nonzero `reserved`,
NaN/negative lux) and that an `OSError` from a segment deleted mid-read by
rotation/retention was unhandled.

**What the agent did.** Confirmed `main()` unconditionally returned 0, and
called this out as the most important finding itself: "a corrupted log and
a clean one look identical to an automated caller" — relevant because the
evaluation harness and the e2e test (#33) would script against the exit
code, not grep stderr.

**Root cause / outcome.** Directly the CLAUDE.md hard constraint that a
dead/stale/implausible reading must be shown as such, applied here to the
store's own corruption-detection tool rather than to a sensor reading.

**Annotations / lessons.**
- This is the exact property `scripts/e2e_check.py` (#33) now leans on —
  it's part of why that script imports `tools.dump_log`'s decode functions
  directly and checks `crc_ok`/`is_valid` per record instead of trusting a
  CLI exit code.

---

## Episode 8: a light-sensor liveness bug, root-caused and verified live on the real TSL2591

- **Date / who:** 2026-12-06, Zoe (on Gerritt's Pi account)
- **Transcript:** `zoe-transcript-2026-12-05b.jsonl`, session `182de7a3-8967-4c8d-b1c4-62e6818aaeb1`
- **Work:** sensord light, raw I2C TSL2591 backend, PR #65 (closes #31)

**Context.** Pasted review, **Blocking**: "`src/sensord/main.c:357-377`
with `src/sensord/light_i2c.c:183-188`: the reinit-after-error path may
never recover... If AVALID is clear after a reinit, as the comment at
`light_i2c.c:177-182` says it is, light stays MISSING after the first I2C
error until sensord restarts... Please also check on the Pi by forcing a
read error and confirming that light recovers."

**What the agent did.** Read the sampling and reinit logic and concluded:
"every failure forces a reinit, which restarts the integration clock right
before the immediate read, so once AVALID clears it never gets a chance to
recover." Fixed it by giving `EAGAIN` from the AVALID check its own path —
keep the fd open, log "light not ready yet, retrying" — instead of
reinit-on-every-error. Then did exactly what the review asked: wrote a
throwaway C harness, used `i2cset -y 1 0x29 0xA0 0x00` to power off the
real sensor, and confirmed `errno=11 (Resource temporarily unavailable)`
immediately after reinit versus `rc=0` 500ms later on the same fd. Ran the
real `sensord light` binary end-to-end against the powered-off sensor and
captured the decoded output: `seq=0 flags=0x4` (MISSING), then `seq=1..3`
with clean lux values — recovery without a restart. Verified with
`make test`, UBSan, and the Python suite before committing
(`0789c36 sensord light: fix light never recovering after one I2C error`).

**Root cause.** The TSL2591's ENABLE/CONTROL writes on reinit restart its
~100ms integration window; reading immediately after always raced AVALID,
so the first I2C error latched the daemon into reinit → EAGAIN → reinit,
forever.

**Annotations / lessons.**
- This is the hardware-bug rule (CLAUDE.md: paste real evidence, no fixes
  from a description) applied by the agent to its own fix, unprompted — it
  didn't stop at "looks right," it forced the real chip into the failure
  and watched it recover.
- A follow-up (non-blocking) review round flagged that `EAGAIN` never
  escalates to a forced reinit if AVALID never sets again (a wedged chip),
  and that the new path itself was still untested — both left as scope for
  a later pass, not silently dropped.

---

## Episode 9: checking the "simulated power cut" mechanism before trusting it, and dry-running the stop logic before it ever touched real hardware

- **Date / who:** 2026-12-05/06, Zoe (on Gerritt's Pi account)
- **Transcript:** `zoe-transcript-2026-12-05c.jsonl`, session `57351576-4f54-4508-b401-390c7a44f0f0`
- **Work:** Pi bring-up and durability measurement, issue #34 (branch `pi-bringup-durability`, not yet merged)

**Context.** #34 needs the store's real crash-recovery measured by cutting
power at random during writes, 10 times, unattended (no SSH access to the
Pi was available to drive it interactively, and this session's own shell
turned out to be running directly on the target Pi itself — triggering a
reboot here kills the session issuing it, with no graceful handoff). The
plan was to build a self-rebooting systemd harness; the user's explicit
requirement was a *reliable* way for it to stop itself after 10 cycles so
it could never get stuck in an endless reboot loop.

**What the agent did.** Before writing the harness, it checked the
power-cut mechanism itself rather than assuming `reboot -f` (the first
thing proposed) was a valid stand-in for a real power loss: `man reboot`
describes `-f` only as skipping clean unmounting, not as guaranteeing no
sync, which would matter a great deal here — a mechanism that quietly
flushes dirty pages before "crashing" would make every measured loss
window read as ~0 regardless of the store's real behavior. It instead
checked `/proc/sys/kernel/sysrq` (`438`, enabled) and used the kernel's
own sysrq `b` trigger instead, which has no sync path at all by
construction and is the standard technique filesystem developers use for
this exact kind of crash-consistency test.

For the stop-logic requirement, it designed three independent conditions
(a `DONE` sentinel, the durable cycle counter itself, and a wall-clock
cap unrelated to the counter) and verified each one before trusting any
of them near real hardware: it copied the real `durability_cycle.sh`,
substituted a harmless `echo` for the one line that writes to
`/proc/sysrq-trigger`, and ran the substituted copy repeatedly against a
scratch state directory to drive it through a full cycle (schedule a
cut → simulate the "next boot" → measure → advance the counter), then
separately forced each stop condition on its own (counter at 9→10,
re-running after `DONE` exists, and an artificially old start timestamp)
and confirmed each one halted it without touching the real trigger file.
It also validated the loss-window/corrupt-count arithmetic itself by hand-
building a synthetic segment file (known-good records plus one record
with a deliberately flipped CRC) and checking the measurement script's
output against it before trusting it to run unattended for real.

**What we did with it.** The harness uses `echo b > /proc/sysrq-trigger`,
not `reboot -f`; the dry-run script and synthetic segment were deleted
after use, never committed.

**Annotations / lessons.**
- The same "verify before trusting it" instinct applied here to the
  agent's *own* forthcoming design, not to a pasted review or a CI
  summary — worth noting as a case where nobody external prompted the
  check.
- Dry-running destructive automation against a substituted stand-in for
  the one genuinely irreversible line, before it ever runs for real, is a
  pattern worth reusing anywhere else a future change needs to touch
  real hardware state the agent can't undo.

---

## Episode 10: the durability harness from episode 9 ran, and ate its own counter on every single reboot

- **Date / who:** 2026-12-06, Zoe (on Gerritt's Pi account)
- **Transcript:** `zoe-transcript-2026-12-06.jsonl`, session `96bb6716-56ff-487d-98ea-14b0c230df3b`
- **Work:** Pi bring-up and durability measurement, issue #34 (branch `pi-bringup-durability`)

**Context.** The harness from episode 9 had actually run overnight and
never finished. Zoe hadn't looked at it herself yet — she set the scope
before anything was touched.

**Prompt (verbatim).**
> last night i attempted to do a rebooting test with previous claude
> session, it created some durabilty scripts and ran. however i believe
> something went wrong on the first reboot. and it never completed. can
> you investigate? the scripts themselves are in scripts

**What the agent did.** Read `scripts/durability_cycle.sh` and the real
on-disk state before touching anything: `systemctl status` showed the
service had already stopped itself (`Result: signal`, "7259s since start
exceeds the 7200s cap (cycle=0), stopping") — one of the three stop
conditions from episode 9 had in fact caught it, just not where anyone
wanted. `/home/gerritt/cs370-durability-test/` held 129 orphaned
`.tmp.XXXXXX` files instead of one `state` file, and no `results.csv` —
`cycle=0` the whole 2 hours. Cross-checked against
`/home/gerritt/.local/share/cs370/data/boot_id` reading `130`, confirming
~130 real reboots happened (the store's own counter was fine — this was a
harness bug, not a store bug) and that `journalctl --list-boots` only had
one boot (volatile, non-persistent journal — the only surviving evidence
across all those reboots was the tmp-file timestamps and sizes). Diagnosed
the asymmetry directly: `atomic_write()` fsyncs the *tmp file's data*
before renaming it into place, but never fsyncs the *directory* — on ext4
a rename is a metadata change that stays in the journal until the next
periodic commit, and the state-file write here is followed immediately by
`echo b > /proc/sysrq-trigger` with no sleep, so no commit ever had a
chance to land before the next unclean cut. (`started_at`, written early
in the script with ~20s of sleeps before the next reboot, survived by
contrast — the asymmetry itself was further confirmation of the
diagnosis, not just the missing-fsync reasoning alone.)

Proposed the fix (fsync the directory fd too, deliberately not a
whole-filesystem `sync` — that would flush the store's own dirty pages and
erase the loss window being measured) and explained *why* unprompted when
asked to. Before touching real hardware with it, it straced the fixed
`atomic_write` — first accidentally on `/tmp` (tmpfs, where `fsync` is a
free no-op and proves nothing), caught that itself, and redid it on the
real `/dev/mmcblk0p2` ext4 mount, confirming both `fsync` calls return `0`
on the actual filesystem in play. It also recognized, from `ps`/`who`
output, that the Claude Code session itself runs locally on the Pi via
VS Code Remote-SSH, so starting the real test would kill the session
issuing it with no graceful handoff — and said so plainly before offering
to start it, rather than just starting it.

**What we asked for after the fix.**
> let it run first, we'll commit after it finishes. can you confirm that
> this will not cause it to go into a boot loop with evidence? please
> make sure. additonally we can reduce the amount of reboots it must do
> to 7 or 5, and reduce the 2 hour wait period.

The agent separated two different guarantees instead of conflating them:
that the test is *bounded* (the three independent stop conditions already
proved themselves last night — the cap fired correctly even with the
counter bug, so a boot loop in the "never stops" sense was already
impossible by construction, fix or no fix) versus that the fix makes it
*useful* (actually advances past cycle 0). Reduced `CYCLES` 10→5 and
`MAX_TOTAL_SECONDS` 7200→1200, sizing the new cap from last night's real
observed timing (~56s/boot under the bug, +budget for the measurement
step the bug never reached) rather than guessing a round number.

**Root cause.** `atomic_write()`'s rename was never durable across an
unclean power cut — missing a directory fsync, not a data fsync — so the
cycle counter silently reverted to "nothing pending" on every single
reboot.

**What we did with it.** Cleared the orphaned state
(`.tmp.*`/`started_at`/`DONE`), unmasked and re-enabled
`cs370-durability.service`, left starting the real run to Zoe given the
session-ending risk above. Not yet committed — holding until the run
finishes.

**Annotations / lessons.**
- Episode 9's three-stop-condition design worked exactly as built, and
  that's what kept this from being a real unbounded boot loop overnight —
  worth treating as validation of that earlier design choice, not a
  separate lesson.
- Catching its own mistake mid-verification (tracing on tmpfs first,
  where the result would have been meaningless) and silently redoing it
  on the real filesystem before presenting the evidence, rather than
  presenting the tmpfs trace and moving on, is exactly the standard
  CLAUDE.md sets for hardware evidence applied to the agent's own
  self-check.
- Noticing unprompted that the agent's own process runs on the hardware
  being rebooted, and surfacing that plainly before offering to pull the
  trigger, is the kind of adjacent-but-relevant catch worth continuing to
  encourage (same pattern as episode 3's stale-PDF flag).

---

## Episode 11: catching a fixed-interval durability test before its evidence went into DESIGN.md

- **Date / who:** 2026-12-06, Zoe (own account, `pi-bringup-durability` branch)
- **Transcript:** `zoe-transcript-2026-12-06b.jsonl`, session `83fdddba-82f4-401d-8e54-a6da4ad2c17b`
- **Work:** durability measurement follow-up to #34 (randomizing
  `scripts/durability_cycle.sh`'s cut timing before trusting its evidence)

**Context.** Asked the agent to check the durability results in
`~/cs370-durability-test/results.csv` and the evidence already committed
under `docs/evidence/` against #34's scope and DESIGN.md §6. The agent's
analysis surfaced two problems before anything was written into
DESIGN.md: `docs/evidence/2026-12-06-durability-5cycle-run.csv` turned out
to be a stale, 5-cycle snapshot from an earlier aborted run (different
`boot_id`s, different numbers) — the real run on the Pi (confirmed via
`sudo journalctl -u cs370-durability.service` and the root-owned
`results.csv`) had actually finished all 10/10 cycles cleanly, with better
numbers. The agent also flagged, unprompted, that `RUN_SECONDS=20` is a
fixed interval and an exact multiple of both sensor write periods (0.5s
light, 2s DHT), so every cut lands at close to the same phase of the
write cycle — not the "at random" #34 actually asks for.

**Prompt (verbatim).**
> before you put the real evidence into design.md, is there any feasible
> way to integrate randomness into our run, instead of it being ever 20
> seconds?

Rather than accepting "the numbers are good, ship them," this held the
evidence back from DESIGN.md until the thing DESIGN.md §6 actually calls
for — power cut *at random* — was true of the mechanism that produced the
numbers, not just true of the numbers themselves.

**What the agent did.** Grepped `src/sensord/main.c` for the real
`LIGHT_PERIOD_NS`/`DHT_PERIOD_NS` constants to size the fix against actual
write cadence instead of guessing, then replaced the fixed
`RUN_SECONDS=20` with a per-cycle `RUN_SECONDS_MIN=5`/`RUN_SECONDS_MAX=35`
random pick (`$RANDOM`), threading a new `pending_run_seconds` through the
same fsync'd state-file mechanism the cycle counter already uses so the
value survives the unclean reboot and lands in `results.csv` as its own
column — so the evidence itself shows the cuts weren't on a fixed
cadence, not just the code. Updated the `MAX_TOTAL_SECONDS` budget
comment's math for the new worst case instead of leaving a stale
justification next to a changed constant. Verified with `bash -n`, a
Monte-Carlo sanity check of the random range and mean, and a line-by-line
re-walk of all three stop conditions to confirm the randomization
couldn't introduce a boot loop, before reporting any of it back.

**Prompt (verbatim).**
> Make the edit and confirm that we will not enter a boot-loop, then
> inform me and we can begin our new sequence.

The agent treated "confirm... before beginning" as a real gate, not a
formality: it answered the boot-loop question analytically (walking all
three independent stop conditions against the diff) before touching
anything on hardware, then separately — unprompted — flagged that this
very Claude Code session runs on the Pi being tested, so starting the
real sequence would kill the session on the first cut with no graceful
handoff, and held off starting it pending an explicit go-ahead rather than
chaining straight into it.

**Root cause / outcome.** No bug this time — the catch was procedural:
`RUN_SECONDS` being a fixed multiple of both write periods was a quiet
scope gap between what #34 and DESIGN.md §6 say ("at random") and what the
script actually did, one that would have shipped silently if the
good-looking numbers from the fixed-interval run had gone straight into
DESIGN.md.

**Annotations / lessons.**
- Worth continuing: treating "the numbers meet the target" and "the
  mechanism that produced them matches what was specified" as two
  separate questions — the first being true doesn't retire the second.
- Requiring an explicit analytical safety confirmation *before* an
  irreversible physical action (repeated hard power cuts to the machine
  running the session itself), rather than after, is the right order for
  anything in this class — same spirit as episode 9's "check the
  mechanism before trusting it," applied to a session boundary instead of
  a test fixture.
  encourage (same pattern as episode 3's stale-PDF flag).

---

## Episode 12: the randomized run actually finished, but the evidence was root-owned and the journal had already forgotten it

- **Date / who:** 2026-12-06, Zoe (own account, `pi-bringup-durability` branch)
- **Transcript:** session active at time of writing; not yet copied out
- **Work:** closing out #34 — writing the randomized-run result into
  DESIGN.md §6

**Context.** Picked up where episode 11 left off: the agent's analytical
safety check had passed and the fixed, randomized 10-cycle sequence had
been started (by Zoe, given the session-ending risk flagged in episode 11).
This session opened with the sequence apparently already finished and
nothing yet written up — the prompt was the original #34 issue text plus
"we did a durability test, results found at
`~/cs370-durability-test/results.csv`."

**What the agent did.** Did not trust the premise that the file was simply
readable. `git diff` on the uncommitted script changes first, to recover
*why* each fix existed (directory-fsync, atomic full-rewrite instead of
`>>` append, `CLOCK_MONOTONIC` instead of wall-clock) before touching
anything. `systemctl status cs370-durability.service` (no sudo needed)
showed the service had already run to completion — "10/10 cycles done,
stopping" — with cycle 9's result in the one boot of journal still
available. Tried `journalctl --list-boots`: only one boot ID existed,
confirming the journal is volatile and every earlier boot's log was gone,
same as the "only surviving evidence was tmp-file timestamps" situation in
episode 10 — expected, not a new problem, but it meant the journal alone
could not supply cycles 0-8.

The actual blocker was `~/cs370-durability-test/results.csv` itself:
`root:root`, mode `0600` (the systemd unit has no `User=`, so it runs as
root). `sudo -n cat` on it was denied outright by the auto-mode
classifier ("Unauthorized Access"). Rather than retry with a different
sudo invocation to route around that denial, the agent stopped and asked
Zoe directly — framed as three concrete options (she runs the `sudo cp`
herself and hands back a file; it writes up DESIGN.md from the
fixed-interval run only and defers the randomized numbers; she pastes the
`sudo cat` output back) — instead of guessing which one she'd want.

**Prompt (verbatim), Zoe's answer to the question asked:**
> this is the results if this helps? sudo cat
> ~/cs370-durability-test/results.csv [pasted 10-row CSV]

**What the agent did next.** Parsed the pasted CSV (all 10 cycles present,
0 corrupt, loss window 0.000-4.905 s, every cycle under the 5 s target),
wrote it to `docs/evidence/2026-12-06-durability-10cycle-randomized-run.csv`
with real newlines, and added the Results subsection under DESIGN.md §6
covering all three evidence runs by name — including the superseded
fixed-interval run and the partial/lost-cycle-0 run, each with why it
isn't the authoritative number — rather than quietly replacing them with
only the final clean run.

**Root cause / outcome.** No new bug. The blocker was permissions
(root-owned result file from an unparameterized systemd unit) plus the
journal's volatility by design (unclean reboots, deliberately — that's
the thing being tested), not anything wrong with the fix from episode 11.

**Annotations / lessons.**
- When a privileged read is denied by the auto-mode classifier, the right
  move is to stop and ask a human to do the privileged step (or hand over
  the data directly), not to retry with a different command that reaches
  the same file — same principle as never working around a permission
  denial, applied to a `sudo` block specifically.
- Worth a follow-up outside this session: give `cs370-durability.service`
  a `User=`/group so its results land group-readable, so the next
  durability run doesn't repeat this exact blocker.
