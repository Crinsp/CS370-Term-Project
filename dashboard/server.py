"""The dashboard's HTTP server (dashboard/README.md's TODO: "HTTP server
bound to the LAN interface only, serving /api/history and the page").

Flask app factory (create_app()); dashboard/__main__.py runs it. Every
route except /login requires a session cookie set by a correct password
(dashboard/auth.py). Nothing here makes an outbound network call -- the
only socket is the one this process listens on (CLAUDE.md).

Data sources, both already built elsewhere and only read here:
  - live per-source status: dashboard/status.py  (hub's status.json)
  - humidity prediction:    dashboard/prediction.py (analysis.json, from
    the C analysis daemon); dashboard/charts.py draws it
  - history:                dashboard/api.py     (wraps tools/history.py)
  - profiles (target ranges): tools/profile.py    (wraps src/profile/, the
    C validator) -- the editor here writes real profiles; it does not
    (yet) pre-fill one from a species preset table, which does not exist
    yet (docs/design/09-profiles.md: "Species presets: next change").
"""
import hashlib
import hmac
import ipaddress
import os
import secrets
import socket
import sys
import threading
import time
from datetime import datetime, timedelta

from flask import Flask, abort, redirect, render_template, request, session, url_for

from dashboard import advisory, api, auth, charts, prediction, status
from tools import profile as pf

NEW_PROFILE_TEMPLATE = """format=1
name={name}
species_preset=custom
target_rh_min=40
target_rh_max=60
target_temp_min=24
target_temp_max=30
"""

CSRF_KEY = "csrf_token"
LOGIN_AT_KEY = "login_at"
# request.remote_addr is None for a request with no peer address (rare, but
# possible depending on the WSGI server); /login and /password both key the
# lockout table on this fallback so the two routes share one bucket for it.
UNKNOWN_ADDR = "unknown"

# Issue #92: a captured session cookie must not stay valid for Flask's
# default 31 days. Flask's PERMANENT_SESSION_LIFETIME alone slides forward
# on every request, so require_login also enforces an absolute cap from
# the moment of login.
SESSION_LIFETIME_S = 12 * 3600

# Serializes /password's check-write-swap so two concurrent changes can't
# interleave (one's write_password landing on disk after the other's, while
# the in-memory os.environ/secret_key end up in the other order) and leave
# the file and the running server disagreeing about the password until a
# restart. The second request to acquire it is validating against whatever
# the first one just wrote, so it naturally sees a correct-current-password
# check fail if it was racing on the old one.
_password_lock = threading.Lock()


def _derive_key(secret: str | bytes, password: str) -> bytes:
    """The session-signing key: HMAC-SHA256(secret, password). Issue #92:
    because the key depends on the password, changing the password (and
    restarting, or the in-app change) invalidates every existing session,
    including any captured cookie."""
    if isinstance(secret, str):
        secret = secret.encode("utf-8")
    return hmac.new(secret, password.encode("utf-8"), hashlib.sha256).digest()


def _safe_next(dest: str | None) -> str:
    """Only a same-site path is accepted for ?next=; anything else (an
    absolute URL, or //host and /\\host, which browsers also treat as
    network-path references) falls back to the index -- a correct login
    must not be able to redirect off this device."""
    if not dest or not dest.startswith("/") or dest.startswith("//") or dest.startswith("/\\"):
        return url_for("index")
    return dest


def _normalize_newlines(text: str) -> str:
    """A browser's <textarea> is required by the HTML spec to submit its
    value with CRLF line endings regardless of the user's OS, but the C
    validator (src/profile/profile.c) rejects a bare CR as a malformed
    file. Without this, saving or editing a profile through the web form
    is rejected every time, on every browser -- not an edge case."""
    return text.replace("\r\n", "\n").replace("\r", "\n")


def _strip_port(host: str) -> str:
    """'name:8080' -> 'name', '[::1]:8080' -> '::1'; a bare IPv6 literal is
    returned as is."""
    if host.startswith("["):
        end = host.find("]")
        return host[1:end] if end > 0 else host
    if host.count(":") == 1:
        return host.split(":", 1)[0]
    return host


def allowed_hosts() -> set[str]:
    """Names (lowercase) the dashboard answers to besides IP literals and
    *.ts.net: localhost, this machine's hostname and <hostname>.local, plus
    any comma-separated names in CS370_DASHBOARD_HOSTS (dashboard.env)."""
    name = socket.gethostname().lower().rstrip(".")
    short = name.split(".", 1)[0]
    names = {"localhost", name, short, f"{short}.local"}
    extra = os.environ.get("CS370_DASHBOARD_HOSTS", "")
    names.update(h.strip().lower().rstrip(".") for h in extra.split(",") if h.strip())
    return names


def host_allowed(host: str, names: set[str]) -> bool:
    """Issue #93 (DNS rebinding): a page on an attacker's domain can point
    that domain at the Pi's LAN address, and the browser then sends
    Host: <attacker's domain>. So any IP literal is fine (rebinding always
    needs a hostname), as is any *.ts.net name (only Tailscale issues those:
    MagicDNS works without configuration) and the names in `names`.
    Everything else is refused."""
    h = _strip_port(host.strip()).lower().rstrip(".")
    if not h:
        return False
    try:
        ipaddress.ip_address(h)
        return True
    except ValueError:
        pass
    return h in names or h.endswith(".ts.net")


def create_app() -> Flask:
    app = Flask(__name__)
    # Raises auth.ConfigError at startup if no password is set -- see
    # dashboard/auth.py: an unconfigured dashboard must refuse to run, not
    # come up open on the LAN.
    password = auth.configured_password()
    # A random secret invalidates every session on restart (nobody stays
    # logged in across a service restart); CS370_DASHBOARD_SECRET lets an
    # operator keep sessions alive across restarts if they want to. Either
    # way the key also depends on the password (_derive_key, issue #92).
    secret = os.environ.get("CS370_DASHBOARD_SECRET") or os.urandom(32)
    app.secret_key = _derive_key(secret, password)
    app.config["PERMANENT_SESSION_LIFETIME"] = timedelta(seconds=SESSION_LIFETIME_S)
    # Lax blocks a cross-site <form> POST (another site's page submitting to
    # this one) from carrying the session cookie at all; the per-request
    # CSRF token below is the primary defense, this is belt-and-suspenders.
    app.config["SESSION_COOKIE_SAMESITE"] = "Lax"

    def profiles_dir() -> str:
        return pf.default_profiles_dir()

    def profiles_snapshot() -> tuple[list[str], str | None, bool]:
        """(names, active, unavailable), with ProfileError guarded -- the
        one place every route that re-renders profiles.html (including
        inject_tabs below) gets this from, so an unreadable directory
        can't turn a route's own error path into an unhandled 500 from
        the error page itself."""
        pdir = profiles_dir()
        try:
            return pf.list_profiles(pdir), pf.get_active(pdir), False
        except pf.ProfileError:
            return [], None, True

    def active_profile_fields() -> tuple[dict | None, str | None]:
        """(fields, error) for the active profile. fields is None both when
        there is no active profile and when it could not be read --
        advisory.advise() cannot tell those two apart (both arrive as
        None), so error carries the specific reason for the latter case,
        for index() to use in place of advise()'s generic fallback text."""
        _, active, unavailable = profiles_snapshot()
        if unavailable:
            return None, "The profiles directory could not be read."
        if active is None:
            return None, None
        try:
            return pf.read(profiles_dir(), active), None
        except pf.ProfileError as e:
            return None, str(e)

    @app.template_filter("clock")
    def clock(ts: float) -> str:
        """Local wall-clock time, HH:MM, for "next mist around ..."."""
        return datetime.fromtimestamp(ts).strftime("%H:%M")

    @app.context_processor
    def inject_tabs():
        # Issue #111: every page gets the saved profiles as tabs (each one
        # an animal/tank this dashboard can be configured for), not just
        # /profiles -- so switching which one is "active" doesn't require
        # a trip there first. Skipped while logged out: the strip never
        # renders there (base.html), and /login would otherwise pay for
        # this directory listing on every attempt for nothing.
        if not session.get(auth.SESSION_KEY):
            return {"tab_profiles": [], "active_profile": None, "profiles_unavailable": False,
                    "tab_next": None}
        names, active, unavailable = profiles_snapshot()
        # The tab form's "next": only on a GET (so a tab clicked from a
        # POST-only route's own error re-render, e.g. profiles_activate's
        # 400 page, doesn't send the browser back to a POST-only URL with
        # a GET -- a 405), and including the query string so a filtered
        # view (if a page ever grows one) returns to the same filter.
        tab_next = None
        if request.method == "GET":
            qs = request.query_string.decode("utf-8", "replace")
            tab_next = request.path + (f"?{qs}" if qs else "")
        return {"tab_profiles": names, "active_profile": active, "profiles_unavailable": unavailable,
                "tab_next": tab_next}

    hosts = allowed_hosts()

    # Registered before require_login so it also covers /login and static.
    @app.before_request
    def check_host():
        if not host_allowed(request.host, hosts):
            abort(400)
        return None

    @app.before_request
    def require_login():
        if request.endpoint in ("login", "static"):
            return None
        if not session.get(auth.SESSION_KEY):
            return redirect(url_for("login", next=_safe_next(request.path)))
        login_at = session.get(LOGIN_AT_KEY)
        if not isinstance(login_at, int) or time.time() - login_at > SESSION_LIFETIME_S:
            session.clear()
            return redirect(url_for("login", next=_safe_next(request.path)))
        # A per-session token, embedded by every template as a hidden
        # field; generated here (for every request, not just POST) so a
        # freshly rendered GET always has one to hand back on the next
        # POST. A state-changing POST (profiles create/save/activate/
        # delete, logout) without a match is rejected -- the session
        # cookie alone is not enough to prove the request came from this
        # site's own form, not another site's.
        token = session.get(CSRF_KEY)
        if not token:
            token = secrets.token_urlsafe(32)
            session[CSRF_KEY] = token
        if request.method == "POST":
            # .encode(): compare_digest raises TypeError (not just False)
            # on a non-ASCII str, which would otherwise turn a non-ASCII
            # csrf_token into a 500 instead of a plain 400.
            given = request.form.get("csrf_token", "")
            if not hmac.compare_digest(token.encode("utf-8"), given.encode("utf-8")):
                abort(400)
        return None

    @app.after_request
    def security_headers(resp):
        # Issue #85. The device is LAN-only, but the user's browser is on
        # the internet: a page she visits could load a dashboard page in an
        # invisible iframe and steer her clicks (Delete/Activate). Forbid
        # framing (old and new header), MIME sniffing, and leaking our
        # URLs in Referer. A full default-src CSP is deferred: history.html
        # still has an inline <script>.
        resp.headers["X-Frame-Options"] = "DENY"
        resp.headers["Content-Security-Policy"] = "frame-ancestors 'none'"
        resp.headers["X-Content-Type-Options"] = "nosniff"
        resp.headers["Referrer-Policy"] = "same-origin"
        return resp

    @app.route("/login", methods=["GET", "POST"])
    def login():
        # No CSRF token here on purpose: there is no session yet to hold
        # one, and a login CSRF (forcing a visitor into the attacker's
        # already-known shared password) gains an attacker nothing they
        # didn't already have. The per-session token below covers the
        # state-changing routes that matter.
        error = None
        if request.method == "POST":
            ok, wait = auth.try_login(request.remote_addr or UNKNOWN_ADDR,
                                      request.form.get("password", ""))
            if wait > 0:
                error = f"Too many attempts. Try again in {wait:.0f}s."
            elif ok:
                session.permanent = True
                session[auth.SESSION_KEY] = True
                session[LOGIN_AT_KEY] = int(time.time())
                return redirect(_safe_next(request.args.get("next")))
            else:
                error = "Wrong password."
        return render_template("login.html", error=error)

    @app.route("/logout", methods=["POST"])
    def logout():
        session.pop(auth.SESSION_KEY, None)
        session.pop(CSRF_KEY, None)
        session.pop(LOGIN_AT_KEY, None)
        return redirect(url_for("login"))

    @app.route("/password", methods=["GET", "POST"])
    def password_change():
        # Issue #96: change the password without SSH. Needs to know which
        # file the unit reads it from (CS370_DASHBOARD_ENV_FILE, set by the
        # unit); without that, say so instead of changing it only until the
        # next restart.
        env_file = os.environ.get("CS370_DASHBOARD_ENV_FILE")
        if not env_file:
            return render_template("password.html", available=False, error=None)
        if request.method == "GET":
            return render_template("password.html", available=True, error=None)
        current = request.form.get("current", "")
        new = request.form.get("new", "")
        with _password_lock:
            # The current password goes through the same lockout as
            # /login, so this form is no faster a way to guess it.
            ok, wait = auth.try_login(request.remote_addr or UNKNOWN_ADDR, current)
            if wait > 0:
                error = f"Too many attempts. Try again in {wait:.0f}s."
            elif not ok:
                error = "The current password is wrong."
            elif new != request.form.get("confirm", ""):
                error = "The new passwords don't match."
            elif new == current:
                error = "The new password must be different from the current password."
            else:
                error = auth.new_password_problem(new)
            if error is None:
                try:
                    auth.write_password(env_file, new)
                except OSError as e:
                    # The detail (with paths) goes to the journal only (#98).
                    print(f"dashboard: cannot save the new password: {e}", file=sys.stderr,
                          flush=True)
                    error = "Could not save the new password (see the dashboard log)."
            if error is None:
                os.environ[auth.PASSWORD_VAR] = new
                # A new key: every session, this one included, is now
                # invalid (issue #92), so a captured cookie dies with the
                # old password.
                app.secret_key = _derive_key(secret, new)
        if error is not None:
            return render_template("password.html", available=True, error=error), 400
        session.clear()
        return redirect(url_for("login"))

    @app.route("/")
    def index():
        live_status = status.read_status()
        fields, profile_error = active_profile_fields()
        advice = advisory.advise(fields, live_status)
        if fields is None and profile_error:
            advice = {**advice, "reason": profile_error}
        return render_template("index.html", status=live_status, advice=advice,
                               pred=prediction.read_prediction(), charts=charts,
                               now=time.time())

    @app.route("/history")
    def history_page():
        return render_template("history.html")

    @app.route("/api/history")
    def api_history():
        code, body = api.handle_history(request.args)
        return body, code

    @app.route("/wifi")
    def wifi_page():
        return render_template("wifi.html", wifi=wifi.read_wifi(), message=None, error=None)

    @app.route("/wifi/connect", methods=["POST"])
    def wifi_connect():
        message = error = None
        try:
            message = wifi.connect(request.form.get("ssid", ""), request.form.get("password", ""))
        except wifi.WifiError as e:
            error = str(e)
        return render_template("wifi.html", wifi=wifi.read_wifi(), message=message,
                               error=error), (400 if error else 200)

    @app.route("/profiles")
    def profiles_list():
        names, active, unavailable = profiles_snapshot()
        error = "The profiles directory could not be read." if unavailable else None
        return render_template("profiles.html", names=names, active=active, error=error)

    @app.route("/profiles/new")
    def profiles_new():
        return render_template("profile_form.html", name="", text=NEW_PROFILE_TEMPLATE.format(
            name=""), is_new=True, error=None)

    @app.route("/profiles/<name>/edit")
    def profiles_edit(name):
        try:
            text = pf.read_text(profiles_dir(), name)
        except pf.ProfileError as e:
            names, active, _ = profiles_snapshot()
            return render_template("profiles.html", names=names, active=active,
                                    error=str(e)), 404
        return render_template("profile_form.html", name=name, text=text, is_new=False,
                                error=None)

    @app.route("/profiles", methods=["POST"])
    def profiles_create():
        name = request.form.get("name", "")
        text = _normalize_newlines(request.form.get("text", ""))
        if name in pf.list_profiles(profiles_dir()):
            return render_template("profile_form.html", name=name, text=text, is_new=True,
                                    error=f"A profile named {name!r} already exists. "
                                          f"Edit it instead of creating a new one."), 400
        try:
            pf.save(profiles_dir(), name, text)
        except pf.ProfileError as e:
            return render_template("profile_form.html", name=name, text=text, is_new=True,
                                    error=str(e)), 400
        return redirect(url_for("profiles_list"))

    @app.route("/profiles/<name>", methods=["POST"])
    def profiles_save(name):
        text = _normalize_newlines(request.form.get("text", ""))
        try:
            pf.save(profiles_dir(), name, text)
        except pf.ProfileError as e:
            return render_template("profile_form.html", name=name, text=text, is_new=False,
                                    error=str(e)), 400
        return redirect(url_for("profiles_list"))

    @app.route("/profiles/<name>/activate", methods=["POST"])
    def profiles_activate(name):
        try:
            pf.set_active(profiles_dir(), name)
        except pf.ProfileError as e:
            names, active, _ = profiles_snapshot()
            return render_template("profiles.html", names=names, active=active,
                                    error=str(e)), 400
        # A tab click (base.html) sends "next" so switching the active
        # profile from / or /history lands back there, not on /profiles;
        # the /profiles table's own activate button sends none and keeps
        # the old behavior. _safe_next still guards it either way.
        return redirect(_safe_next(request.form.get("next") or url_for("profiles_list")))

    @app.route("/profiles/<name>/delete", methods=["POST"])
    def profiles_delete(name):
        try:
            pf.delete(profiles_dir(), name)
        except pf.ProfileError as e:
            names, active, _ = profiles_snapshot()
            return render_template("profiles.html", names=names, active=active,
                                    error=str(e)), 400
        return redirect(url_for("profiles_list"))

    return app
