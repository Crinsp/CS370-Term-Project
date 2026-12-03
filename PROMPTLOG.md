# Prompt log

Annotated episodes of working with the coding agent (Claude Code), 6-10 per
the course process in CLAUDE.md. Each episode names the raw transcript it
came from (`~/.claude/projects/<dir>/<session>.jsonl`, copied out at each
milestone), what we asked, what the agent did, and what we learned.

---

## Episode 1: a "flaky" hub test that was really an inherited stdin

- **Date / who:** 2026-12-03, Zoe (on the shared Pi account)
- **Transcript:** session `33aa3913-3205-4bb7-8490-6b6e2775c407`
- **Work:** store append path, PR #58 (closes #25). Outcome: issue #59.

**Context.** While running `make test` for the store PR, `test_hub` failed
twice at `tests/c/test_hub.c:745` (`blocking == 0`, from
`test_client_nonblocking`, the #40 check that every hub socket is
non-blocking). It passed when rerun. The hub code was not touched by the PR.

**What the agent did first (wrong).** It reran the test, saw it pass 5/5, and
wrote in the PR description that the failure was "probably a race between the
`/proc` fd scan and the hub's own sockets". That was a guess, with no
evidence, written into a PR as if it were a finding.

**Prompt.**
> explain the issue and why is is occuring

**What the agent did next (right).** Instead of explaining from the guess, it
gathered evidence:
1. Built an instrumented copy of `test_hub.c` in its scratchpad (repo
   untouched) that, when the check fails, prints the offending fd, its
   `fdinfo`, the hub's full `/proc/<pid>/fd` listing, and `ss -xp`.
2. The output showed the blocking socket was **fd 0**, the hub's stdin, a
   socket shared with the agent's own shell. The hub's own sockets (fds 6-9)
   were all non-blocking. All 60 instrumented failures blamed fd 0.
3. Confirmed the cause by controlling stdin on the *unmodified* test:

   | stdin of `./build/test_hub` | failures |
   |---|---|
   | `/dev/null` | 0/10 |
   | a socket (`socketpair`) | 10/10, all at `test_hub.c:745` |

**Root cause.** `start_hub()` forks and execs the hub but only redirects
stderr, so the hub inherits the test's stdin. The fd scan counts every socket
in `/proc/<hub>/fd`, so an inherited socket on fd 0 looks like a blocking hub
socket. Claude Code's Bash tool sometimes hands commands a socket as stdin
and sometimes `/dev/null`, which made a failure that depends only on stdin
look random. In a terminal or CI the test would almost never fail.

The same look also found a small leak: the test harnesses `dup2` the log file
onto stderr without closing the original, so each daemon under test held a
stray fd to its log.

**What we did with it.**
- Corrected the PR #58 description and posted a correction comment.
- Fixed the stray log fd in `test_store.c` (ours) in commit `008db31`.
- Opened #59 for Gerritt with the evidence and a suggested fix for
  `test_hub.c` (stdin/stdout to `/dev/null` in the child, close the log fd).
  The agent did not edit the hub tests, since they are outside Zoe's area.
- Recorded for the supervisor: start every child with stdin on `/dev/null`.

**Annotations / lessons.**
- "Passes on rerun" is not a diagnosis. The agent's first explanation was
  plausible and wrong; asking *why* is what forced it to collect evidence.
  Same rule we apply to hardware bugs (CLAUDE.md): no fix or explanation from
  a description alone.
- The decisive step was turning "intermittent" into "deterministic" by
  controlling one input (stdin). A 10/10 vs 0/10 table is better evidence
  than any amount of rerunning.
- Instrumenting a *copy* of the test kept the repo clean and avoided
  editing the other partner's code just to debug it.
- The agent's own environment can leak into what it tests. Worth checking
  for any test that inspects a child process's fds or environment.
- Reviewer note: the test still guards #40 correctly once the harness is
  fixed; the suggested fix deliberately keeps scanning fds 0-2 instead of
  skipping them, so the check is not weakened.
