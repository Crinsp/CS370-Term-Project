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
import threading
import time

SESSION_KEY = "authed"

# Failed attempts per client address: short, in-memory lockout. Resets on
# restart -- this is a LAN advisory device, not an account system, so that
# trade-off is fine and avoids needing any storage for it. The server runs
# threaded=True, so both the dict and its lock are shared across request
# threads.
_MAX_ATTEMPTS = 5
_LOCKOUT_S = 30.0
_attempts: dict[str, list[float]] = {}
_attempts_lock = threading.Lock()


class ConfigError(Exception):
    """CS370_DASHBOARD_PASSWORD is unset or empty."""


def configured_password() -> str:
    pw = os.environ.get("CS370_DASHBOARD_PASSWORD", "")
    if not pw:
        raise ConfigError(
            "CS370_DASHBOARD_PASSWORD is not set. Refusing to start without a password "
            "(issue #49 wants a password gate, not an open dashboard)."
        )
    return pw


def locked_out(addr: str, now: float | None = None) -> float:
    """Seconds remaining in addr's lockout, or 0 if it may try now."""
    now = time.time() if now is None else now
    with _attempts_lock:
        hits = [t for t in _attempts.get(addr, []) if now - t < _LOCKOUT_S]
        if hits:
            _attempts[addr] = hits
        else:
            _attempts.pop(addr, None)
    if len(hits) < _MAX_ATTEMPTS:
        return 0.0
    return max(0.0, _LOCKOUT_S - (now - hits[0]))


def check_password(addr: str, given: str, now: float | None = None) -> bool:
    """True if given matches the configured password. Records a failed
    attempt against addr either way the lockout above can see it; a
    correct password clears addr's record."""
    now = time.time() if now is None else now
    # compare_digest raises TypeError on a non-ASCII str (not just a
    # mismatched type), so a non-ASCII attempt or a non-ASCII configured
    # password would otherwise be an unhandled 500 instead of a normal
    # "Wrong password" -- bytes have no such restriction.
    ok = hmac.compare_digest(given.encode("utf-8"), configured_password().encode("utf-8"))
    with _attempts_lock:
        if ok:
            _attempts.pop(addr, None)
        else:
            _attempts.setdefault(addr, []).append(now)
    return ok
