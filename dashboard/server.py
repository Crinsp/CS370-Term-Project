"""The dashboard's HTTP server (dashboard/README.md's TODO: "HTTP server
bound to the LAN interface only, serving /api/history and the page").

Flask app factory (create_app()); dashboard/__main__.py runs it. Every
route except /login requires a session cookie set by a correct password
(dashboard/auth.py). Nothing here makes an outbound network call -- the
only socket is the one this process listens on (CLAUDE.md).

Data sources, both already built elsewhere and only read here:
  - live per-source status: dashboard/status.py  (hub's status.json)
  - history:                dashboard/api.py     (wraps tools/history.py)
  - profiles (target ranges): tools/profile.py    (wraps src/profile/, the
    C validator) -- the editor here writes real profiles; it does not
    (yet) pre-fill one from a species preset table, which does not exist
    yet (docs/design/09-profiles.md: "Species presets: next change").
"""
import hashlib
import hmac
import os
import secrets
import sys
import time
from datetime import timedelta

from flask import Flask, abort, redirect, render_template, request, session, url_for

from dashboard import api, auth, status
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

# Issue #92: a captured session cookie must not stay valid for Flask's
# default 31 days. Flask's PERMANENT_SESSION_LIFETIME alone slides forward
# on every request, so require_login also enforces an absolute cap from
# the moment of login.
SESSION_LIFETIME_S = 12 * 3600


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
            ok, wait = auth.try_login(request.remote_addr or "unknown",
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
        # The current password goes through the same lockout as /login, so
        # this form is no faster a way to guess it.
        ok, wait = auth.try_login(request.remote_addr or "unknown", current)
        if wait > 0:
            error = f"Too many attempts. Try again in {wait:.0f}s."
        elif not ok:
            error = "The current password is wrong."
        elif new != request.form.get("confirm", ""):
            error = "The new passwords don't match."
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
        if error is not None:
            return render_template("password.html", available=True, error=error), 400
        os.environ[auth.PASSWORD_VAR] = new
        # A new key: every session, this one included, is now invalid
        # (issue #92), so a captured cookie dies with the old password.
        app.secret_key = _derive_key(secret, new)
        session.clear()
        return redirect(url_for("login"))

    @app.route("/")
    def index():
        return render_template("index.html", status=status.read_status())

    @app.route("/history")
    def history_page():
        return render_template("history.html")

    @app.route("/api/history")
    def api_history():
        code, body = api.handle_history(request.args)
        return body, code

    @app.route("/profiles")
    def profiles_list():
        names = pf.list_profiles(profiles_dir())
        active = pf.get_active(profiles_dir())
        return render_template("profiles.html", names=names, active=active, error=None)

    @app.route("/profiles/new")
    def profiles_new():
        return render_template("profile_form.html", name="", text=NEW_PROFILE_TEMPLATE.format(
            name=""), is_new=True, error=None)

    @app.route("/profiles/<name>/edit")
    def profiles_edit(name):
        try:
            text = pf.read_text(profiles_dir(), name)
        except pf.ProfileError as e:
            return render_template("profiles.html", names=pf.list_profiles(profiles_dir()),
                                    active=pf.get_active(profiles_dir()), error=str(e)), 404
        return render_template("profile_form.html", name=name, text=text, is_new=False,
                                error=None)

    @app.route("/profiles", methods=["POST"])
    def profiles_create():
        name = request.form.get("name", "")
        text = request.form.get("text", "")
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
        text = request.form.get("text", "")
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
            return render_template("profiles.html", names=pf.list_profiles(profiles_dir()),
                                    active=pf.get_active(profiles_dir()), error=str(e)), 400
        return redirect(url_for("profiles_list"))

    @app.route("/profiles/<name>/delete", methods=["POST"])
    def profiles_delete(name):
        try:
            pf.delete(profiles_dir(), name)
        except pf.ProfileError as e:
            return render_template("profiles.html", names=pf.list_profiles(profiles_dir()),
                                    active=pf.get_active(profiles_dir()), error=str(e)), 400
        return redirect(url_for("profiles_list"))

    return app
