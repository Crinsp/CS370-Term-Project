"""Wi-Fi status and join for the dashboard's /wifi page, via NetworkManager's
nmcli. Nothing here touches the internet: it only asks the local radio and
NetworkManager what is in range and which network we are on.

Off the Pi (no nmcli) every function reports "unavailable" instead of
inventing networks. The password goes to nmcli as an argument (list form,
never a shell); on a single-user LAN-only Pi that is accepted, and it is
never logged.
"""
import logging
import re
import shutil
import subprocess

log = logging.getLogger("dashboard.wifi")

_TIMEOUT_S = 45  # a join can take a while (DHCP); the scan is much quicker


class WifiError(Exception):
    pass


def _split_terse(line: str) -> list[str]:
    """Split one `nmcli -t` line on unescaped ':' and undo its \\: and \\\\."""
    return [re.sub(r"\\(.)", r"\1", f) for f in re.split(r"(?<!\\):", line)]


def _nmcli(*args: str, timeout: float = 15) -> str:
    exe = shutil.which("nmcli")
    if exe is None:
        raise WifiError("nmcli is not installed on this machine (not the Pi?)")
    try:
        r = subprocess.run([exe, *args], capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        log.error("nmcli %s timed out", args[0] if args else "")
        raise WifiError("NetworkManager did not answer in time")
    except OSError as e:
        log.error("nmcli failed to run: %s", e)
        raise WifiError(f"could not run nmcli: {e}")
    if r.returncode != 0:
        msg = (r.stderr or r.stdout).strip() or f"nmcli exited {r.returncode}"
        log.error("nmcli failed (%d): %s", r.returncode, msg)
        raise WifiError(msg)
    return r.stdout


def parse_networks(text: str) -> list[dict]:
    """`nmcli -t -f ACTIVE,SSID,SIGNAL,SECURITY dev wifi list` -> networks,
    strongest first, one per SSID, hidden (empty) SSIDs dropped."""
    best: dict[str, dict] = {}
    for line in text.splitlines():
        f = _split_terse(line)
        if len(f) < 4 or not f[1]:
            continue
        try:
            signal = int(f[2])
        except ValueError:
            continue
        net = {"ssid": f[1], "signal": signal, "secure": f[3] not in ("", "--"),
               "active": f[0] == "yes"}
        old = best.get(net["ssid"])
        if old is None or net["active"] or (signal > old["signal"] and not old["active"]):
            best[net["ssid"]] = net
    return sorted(best.values(), key=lambda n: (not n["active"], -n["signal"]))


def read_wifi() -> dict:
    """{'available', 'error', 'current': network|None, 'ip', 'networks'}"""
    out = {"available": False, "error": None, "current": None, "ip": None, "networks": []}
    try:
        nets = parse_networks(_nmcli("-t", "-f", "ACTIVE,SSID,SIGNAL,SECURITY",
                                     "dev", "wifi", "list", timeout=30))
        out["available"] = True
        out["networks"] = nets
        out["current"] = next((n for n in nets if n["active"]), None)
        for line in _nmcli("-t", "-f", "DEVICE,TYPE,STATE", "dev", "status").splitlines():
            f = _split_terse(line)
            if len(f) >= 3 and f[1] == "wifi" and f[2] == "connected":
                ip = _nmcli("-t", "-g", "IP4.ADDRESS", "dev", "show", f[0]).strip()
                out["ip"] = ip.splitlines()[0] if ip else None
                break
    except WifiError as e:
        out["error"] = str(e)
    return out


def connect(ssid: str, password: str) -> str:
    """Join `ssid`; returns nmcli's success text or raises WifiError."""
    if not ssid or len(ssid.encode("utf-8")) > 32:
        raise WifiError("network name must be 1-32 bytes")
    if password and not 8 <= len(password) <= 63:
        raise WifiError("a WPA password is 8-63 characters")
    args = ["dev", "wifi", "connect", ssid]
    if password:
        args += ["password", password]
    log.info("joining Wi-Fi %r", ssid)
    return _nmcli(*args, timeout=_TIMEOUT_S).strip()
