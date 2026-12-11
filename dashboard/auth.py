"""The dashboard's password gate (issue #49: "a robust password system, no
typical account auth, just a password"). One shared password, no accounts,
no reset flow, no outbound calls -- it only ever compares against the value
in CS370_DASHBOARD_PASSWORD.

A cleared/unset password is refused, not treated as "no password needed":
a dashboard that forgot to set CS370_DASHBOARD_PASSWORD must fail to start,
not come up wide open on the LAN.
"""
import hmac
import os
import sys
import tempfile
import threading
import time

SESSION_KEY = "authed"

# Failed attempts per client address: short, in-memory lockout. Resets on
# restart -- this is a LAN advisory device, not an account system, so that
# trade-off is fine and avoids needing any storage for it. The server runs
# requests on several threads, so both the dict and its lock are shared
# across them.
_MAX_ATTEMPTS = 5
_LOCKOUT_S = 30.0
# Issue #95: one key per source address, so without a cap a LAN host
# cycling addresses grows the table without bound. When full, expired
# entries go first, then the address whose last attempt is oldest.
_MAX_ADDRS = 1024
_attempts: dict[str, list[float]] = {}
_attempts_lock = threading.Lock()

# Issue #95: the README tells the user how to set their own password, which
# may be weak; the lockout only slows guessing, so refuse short ones. The
# generated default (secrets.token_urlsafe(12)) is 16 characters.
MIN_PASSWORD_LEN = 12


class ConfigError(Exception):
    """CS370_DASHBOARD_PASSWORD is unset or empty."""


def configured_password() -> str:
    pw = os.environ.get("CS370_DASHBOARD_PASSWORD", "")
    if not pw:
        raise ConfigError(
            "CS370_DASHBOARD_PASSWORD is not set. Refusing to start without a password "
            "(issue #49 wants a password gate, not an open dashboard)."
        )
    if len(pw) < MIN_PASSWORD_LEN:
        raise ConfigError(
            f"CS370_DASHBOARD_PASSWORD is shorter than {MIN_PASSWORD_LEN} characters. "
            "Refusing to start with a weak password (issue #95)."
        )
    return pw


def _wait_locked(addr: str, now: float) -> float:
    """locked_out() without taking the lock; the caller holds _attempts_lock."""
    hits = [t for t in _attempts.get(addr, []) if now - t < _LOCKOUT_S]
    if hits:
        _attempts[addr] = hits
    else:
        _attempts.pop(addr, None)
    if len(hits) < _MAX_ATTEMPTS:
        return 0.0
    return max(0.0, _LOCKOUT_S - (now - hits[0]))


def _record_failure_locked(addr: str, now: float) -> None:
    """Appends a failed attempt, keeping at most _MAX_ADDRS addresses. The
    caller holds _attempts_lock."""
    if addr not in _attempts and len(_attempts) >= _MAX_ADDRS:
        for a in [a for a, hits in _attempts.items() if now - hits[-1] >= _LOCKOUT_S]:
            del _attempts[a]
        if len(_attempts) >= _MAX_ADDRS:
            del _attempts[min(_attempts, key=lambda a: _attempts[a][-1])]
    _attempts.setdefault(addr, []).append(now)


def _matches(given: str) -> bool:
    # compare_digest raises TypeError on a non-ASCII str (not just a
    # mismatched type), so a non-ASCII attempt or a non-ASCII configured
    # password would otherwise be an unhandled 500 instead of a normal
    # "Wrong password" -- bytes have no such restriction.
    return hmac.compare_digest(given.encode("utf-8"), configured_password().encode("utf-8"))


PASSWORD_VAR = "CS370_DASHBOARD_PASSWORD"


def new_password_problem(new: str) -> str | None:
    """Why `new` can't be the password, or None if it can. Besides the
    length minimum, it must survive being written as one line of a systemd
    EnvironmentFile unquoted: no control characters (a newline would add a
    line), no quotes or backslashes (systemd would unquote/unescape them),
    and no leading/trailing whitespace (systemd strips it)."""
    if len(new) < MIN_PASSWORD_LEN:
        return f"The new password must be at least {MIN_PASSWORD_LEN} characters."
    if new != new.strip():
        return "The new password can't start or end with a space."
    if any(not c.isprintable() or c in "\"'\\" for c in new):
        return "The new password can't contain quotes, backslashes or control characters."
    return None


def write_password(env_file: str, new: str) -> None:
    """Rewrites env_file (dashboard.env) with CS370_DASHBOARD_PASSWORD=new,
    keeping every other line. Atomic: a 0600 temp file in the same
    directory is fsynced and renamed over it, so a crash leaves the old
    file or the new one, never a half-written password. Raises OSError up
    to the rename; the caller logs it and the password is unchanged.
    `new` must have passed new_password_problem()."""
    with open(env_file, encoding="utf-8") as f:
        lines = f.read().splitlines()
    out, replaced = [], False
    for line in lines:
        if line.startswith(PASSWORD_VAR + "="):
            if not replaced:
                out.append(f"{PASSWORD_VAR}={new}")
                replaced = True
            continue  # a duplicate line would shadow the new value
        out.append(line)
    if not replaced:
        out.append(f"{PASSWORD_VAR}={new}")
    directory = os.path.dirname(os.path.abspath(env_file))
    fd, tmp = tempfile.mkstemp(prefix=".dashboard.env.", suffix=".tmp", dir=directory)  # 0600
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write("\n".join(out) + "\n")
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, env_file)
        tmp = None
    finally:
        if tmp is not None:
            try:
                os.unlink(tmp)
            except OSError:
                pass
    # The rename above already landed the new password on disk, so from
    # here on a failure is a durability-only concern (surviving a power
    # loss right after the rename), not a correctness one. Raising it
    # would tell the caller the change failed and leave the running
    # server on the old password while the file already holds the new
    # one -- worse than the fsync just not happening, so it is logged and
    # swallowed instead.
    try:
        dfd = os.open(directory, os.O_RDONLY)
        try:
            os.fsync(dfd)
        finally:
            os.close(dfd)
    except OSError as e:
        print(f"dashboard: new password saved, but could not fsync {directory}: {e}",
              file=sys.stderr, flush=True)


def locked_out(addr: str, now: float | None = None) -> float:
    """Seconds remaining in addr's lockout, or 0 if it may try now."""
    now = time.time() if now is None else now
    with _attempts_lock:
        return _wait_locked(addr, now)


def try_login(addr: str, given: str, now: float | None = None) -> tuple[bool, float]:
    """The login route's one call (issue #95): checks addr's lockout,
    compares and records the result in a single critical section, so
    parallel requests cannot all pass the lockout check before any failure
    is recorded. Returns (ok, wait): wait > 0 means addr is locked out and
    the password was not evaluated at all."""
    now = time.time() if now is None else now
    with _attempts_lock:
        wait = _wait_locked(addr, now)
        if wait > 0:
            return False, wait
        ok = _matches(given)
        if ok:
            _attempts.pop(addr, None)
        else:
            _record_failure_locked(addr, now)
    return ok, 0.0


def check_password(addr: str, given: str, now: float | None = None) -> bool:
    """True if given matches the configured password. Records a failed
    attempt against addr either way the lockout above can see it; a
    correct password clears addr's record."""
    now = time.time() if now is None else now
    ok = _matches(given)
    with _attempts_lock:
        if ok:
            _attempts.pop(addr, None)
        else:
            _record_failure_locked(addr, now)
    return ok
