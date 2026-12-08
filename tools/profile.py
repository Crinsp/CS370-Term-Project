"""Save, load, list and activate profiles (docs/design/09-profiles.md).

For the web GUI to import. This module never decides what a legal profile
is: every save is checked by the C validator (build/profilecheck, from
src/profile/profile.c, the same code the analysis uses), and a file that
fails is never put in place. What Python does decide is the file name,
because a name from a web form must not become a path.

    profiles_dir/<name>.profile   one profile, key=value text (see src/profile/profile.h)
    profiles_dir/active           the name of the profile in use

profiles_dir defaults to $CS370_DATA_DIR/profiles (or
~/.local/share/cs370/data/profiles), next to the store's segments.

Writes are atomic: the text goes to a temp file in the same directory, is
fsynced, and is renamed over the old one, so a crash or a failed check
leaves the previous profile exactly as it was.
"""
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from tools.dump_log import default_data_dir

PROFILES_SUBDIR = "profiles"
PROFILE_SUFFIX = ".profile"
ACTIVE_FILE = "active"
NAME_RE = re.compile(r"^[A-Za-z0-9_-]{1,32}$")  # keep in step with profile_name_ok()
MAX_BYTES = 4096                                 # PROFILE_MAX_BYTES
_CHECK_TIMEOUT_S = 5


class ProfileError(Exception):
    """A profile operation failed; str(e) is a message fit to show the user."""


def _os_failure(what: str, e: Exception) -> ProfileError:
    """Issue #98: an OSError's text carries absolute paths, which the web
    GUI would show to whoever is logged in. The full detail goes to stderr
    (the dashboard's journal); the returned error says what failed and, for
    an OSError, only its strerror ("Permission denied"), never a path."""
    print(f"profile: {what}: {e}", file=sys.stderr, flush=True)
    if isinstance(e, subprocess.TimeoutExpired):
        reason = "timed out"
    elif isinstance(e, OSError) and (e.filename is not None or e.filename2 is not None):
        reason = e.strerror  # str(e) would append the path(s)
    elif isinstance(e, OSError):
        reason = str(e)      # no filename attached, so no path in the text
    else:
        reason = None
    return ProfileError(f"{what}: {reason}" if reason else what)


def default_profiles_dir() -> str:
    return os.path.join(default_data_dir(), PROFILES_SUBDIR)


def checker_path() -> str:
    """$CS370_PROFILECHECK, or build/profilecheck in this checkout."""
    env = os.environ.get("CS370_PROFILECHECK")
    if env:
        return env
    return str(Path(__file__).resolve().parent.parent / "build" / "profilecheck")


def _check_name(name: str) -> None:
    if not isinstance(name, str) or not NAME_RE.match(name):
        raise ProfileError("name must be 1-32 characters of A-Z a-z 0-9 _ -")


def validate(text: str, expect_name: str | None = None) -> None:
    """Runs the C validator on text. Raises ProfileError with its message
    if the text is not a legal profile (or, with expect_name, if its name=
    line differs). Also raises if the validator cannot be run at all: an
    unchecked profile is never accepted."""
    try:
        data = text.encode("utf-8")
    except UnicodeEncodeError:
        raise ProfileError("text is not valid UTF-8") from None
    if len(data) > MAX_BYTES:
        raise ProfileError(f"profile is larger than {MAX_BYTES} bytes")
    cmd = [checker_path()]
    if expect_name is not None:
        cmd += ["--expect-name", expect_name]
    cmd.append("-")
    try:
        proc = subprocess.run(cmd, input=data, capture_output=True, timeout=_CHECK_TIMEOUT_S)
    except (OSError, subprocess.TimeoutExpired) as e:
        raise _os_failure("cannot run the profile validator", e) from None
    if proc.returncode != 0:
        msg = proc.stderr.decode("utf-8", "replace").strip()
        # "profilecheck: -: line 7: ..." -> "line 7: ..."
        msg = re.sub(r"^profilecheck: -: ", "", msg) or f"validator exited {proc.returncode}"
        raise ProfileError(msg)


def _fsync_dir(path: str) -> None:
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _atomic_write(directory: str, final_name: str, data: bytes) -> str:
    os.makedirs(directory, exist_ok=True)
    final = os.path.join(directory, final_name)
    fd, tmp = tempfile.mkstemp(prefix=f".{final_name}.", suffix=".tmp", dir=directory)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp, 0o644)
        os.rename(tmp, final)
        tmp = None
        _fsync_dir(directory)
    except OSError as e:
        raise _os_failure(f"cannot write {final_name}", e) from None
    finally:
        if tmp is not None:
            try:
                os.unlink(tmp)
            except OSError:
                pass
    return final


def save(profiles_dir: str, name: str, text: str) -> str:
    """Validates text (it must say name=<name>) and writes
    <name>.profile. Returns the path. Raises ProfileError and changes
    nothing if the name or text is bad or the write fails."""
    _check_name(name)
    validate(text, expect_name=name)
    return _atomic_write(profiles_dir, name + PROFILE_SUFFIX, text.encode("utf-8"))


def list_profiles(profiles_dir: str) -> list[str]:
    """Names of the profiles present, sorted. A missing directory is an
    empty list. Files whose stem is not a legal name are ignored."""
    try:
        entries = os.listdir(profiles_dir)
    except FileNotFoundError:
        return []
    except OSError as e:
        raise _os_failure("cannot read the profiles directory", e) from None
    names = [e[: -len(PROFILE_SUFFIX)] for e in entries if e.endswith(PROFILE_SUFFIX)]
    return sorted(n for n in names if NAME_RE.match(n))


def read_text(profiles_dir: str, name: str) -> str:
    _check_name(name)
    path = os.path.join(profiles_dir, name + PROFILE_SUFFIX)
    try:
        with open(path, "rb") as f:
            data = f.read(MAX_BYTES + 1)
    except FileNotFoundError:
        raise ProfileError(f"no such profile: {name}") from None
    except OSError as e:
        raise _os_failure(f"cannot read {name}", e) from None
    if len(data) > MAX_BYTES:
        raise ProfileError(f"{name} is larger than {MAX_BYTES} bytes")
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        raise ProfileError(f"{name} is not valid UTF-8") from None


def read(profiles_dir: str, name: str) -> dict[str, str]:
    """The profile as {key: value} strings, for filling the edit form. The
    file is checked by the C validator first, so a hand-edited or damaged
    file is reported, not shown as if it were fine."""
    text = read_text(profiles_dir, name)
    validate(text, expect_name=name)
    fields = {}
    for line in text.split("\n"):
        if line and not line.startswith("#"):
            key, _, value = line.partition("=")
            fields[key] = value
    return fields


def get_active(profiles_dir: str) -> str | None:
    """The active profile's name, or None if none is set (or the file does
    not hold a legal name; the analysis treats that the same way)."""
    try:
        with open(os.path.join(profiles_dir, ACTIVE_FILE), "rb") as f:
            raw = f.read(64)
    except FileNotFoundError:
        return None
    except OSError as e:
        raise _os_failure("cannot read the active profile", e) from None
    name = raw.decode("utf-8", "replace").split("\n", 1)[0]
    return name if NAME_RE.match(name) else None


def set_active(profiles_dir: str, name: str) -> None:
    _check_name(name)
    if not os.path.isfile(os.path.join(profiles_dir, name + PROFILE_SUFFIX)):
        raise ProfileError(f"no such profile: {name}")
    _atomic_write(profiles_dir, ACTIVE_FILE, (name + "\n").encode("ascii"))


def delete(profiles_dir: str, name: str) -> None:
    """Removes the profile. If it was the active one the pointer is removed
    too, so nothing is left pointing at a profile that is gone."""
    _check_name(name)
    path = os.path.join(profiles_dir, name + PROFILE_SUFFIX)
    try:
        os.unlink(path)
    except FileNotFoundError:
        raise ProfileError(f"no such profile: {name}") from None
    except OSError as e:
        raise _os_failure(f"cannot delete {name}", e) from None
    if get_active(profiles_dir) == name:
        try:
            os.unlink(os.path.join(profiles_dir, ACTIVE_FILE))
        except FileNotFoundError:
            pass
        except OSError as e:
            raise _os_failure(f"deleted {name} but cannot clear the active pointer", e) from None
