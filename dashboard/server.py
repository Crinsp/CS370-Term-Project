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
import os

from flask import Flask, redirect, render_template, request, session, url_for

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


def create_app() -> Flask:
    app = Flask(__name__)
    # A fixed secret invalidates every session on restart (nobody stays
    # logged in across a service restart); CS370_DASHBOARD_SECRET lets an
    # operator keep sessions alive across restarts if they want to.
    app.secret_key = os.environ.get("CS370_DASHBOARD_SECRET") or os.urandom(32)
    # Raises auth.ConfigError at startup if no password is set -- see
    # dashboard/auth.py: an unconfigured dashboard must refuse to run, not
    # come up open on the LAN.
    auth.configured_password()

    def profiles_dir() -> str:
        return pf.default_profiles_dir()

    @app.before_request
    def require_login():
        if request.endpoint in ("login", "static"):
            return None
        if not session.get(auth.SESSION_KEY):
            return redirect(url_for("login", next=request.path))
        return None

    @app.route("/login", methods=["GET", "POST"])
    def login():
        error = None
        if request.method == "POST":
            wait = auth.locked_out(request.remote_addr or "unknown")
            if wait > 0:
                error = f"Too many attempts. Try again in {wait:.0f}s."
            elif auth.check_password(request.remote_addr or "unknown",
                                      request.form.get("password", "")):
                session[auth.SESSION_KEY] = True
                dest = request.args.get("next") or url_for("index")
                return redirect(dest)
            else:
                error = "Wrong password."
        return render_template("login.html", error=error)

    @app.route("/logout", methods=["POST"])
    def logout():
        session.pop(auth.SESSION_KEY, None)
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
