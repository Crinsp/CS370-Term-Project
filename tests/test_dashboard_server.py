import json
import os
import re
import subprocess
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

from dashboard import auth, server
from dashboard.auth import ConfigError
from dashboard.server import create_app
from tools import profile as pf

REPO = Path(__file__).resolve().parent.parent

MIN_OK = (
    "format=1\nname=gecko1\nspecies_preset=custom\n"
    "target_rh_min=40\ntarget_rh_max=60\ntarget_temp_min=24\ntarget_temp_max=30\n"
)


class DashboardCase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        subprocess.run(["make", "build/profilecheck"], cwd=REPO, check=True, capture_output=True)

    def setUp(self):
        auth._attempts.clear()
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self._patch = mock.patch.dict(
            os.environ,
            {"CS370_DASHBOARD_PASSWORD": "testpass-123456", "CS370_DATA_DIR": self._tmp.name},
            clear=False,
        )
        self._patch.start()
        self.addCleanup(self._patch.stop)
        self.app = create_app()
        self.client = self.app.test_client()

    def login(self):
        return self.client.post("/login", data={"password": "testpass-123456"},
                                 follow_redirects=True)

    def csrf(self):
        with self.client.session_transaction() as sess:
            return sess["csrf_token"]


class ConfigTests(unittest.TestCase):
    def test_refuses_to_start_without_a_password(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            with self.assertRaises(ConfigError):
                create_app()


class LoginGateTests(DashboardCase):
    def test_root_redirects_to_login_when_not_authed(self):
        resp = self.client.get("/", follow_redirects=False)
        self.assertEqual(resp.status_code, 302)
        self.assertIn("/login", resp.headers["Location"])

    def test_wrong_password_does_not_authenticate(self):
        resp = self.client.post("/login", data={"password": "nope"})
        self.assertIn(b"Wrong password", resp.data)
        resp = self.client.get("/", follow_redirects=False)
        self.assertEqual(resp.status_code, 302)

    def test_non_ascii_password_is_a_plain_wrong_password_not_a_500(self):
        resp = self.client.post("/login", data={"password": "wröng"})
        self.assertEqual(resp.status_code, 200)
        self.assertIn(b"Wrong password", resp.data)

    def test_correct_password_authenticates(self):
        resp = self.login()
        self.assertEqual(resp.status_code, 200)
        resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)

    def test_next_to_another_site_is_ignored(self):
        for evil in ("//evil.example/x", "/\\evil.example/x", "http://evil.example/x"):
            resp = self.client.post(f"/login?next={evil}", data={"password": "testpass-123456"})
            self.assertEqual(resp.status_code, 302)
            self.assertEqual(resp.headers["Location"], "/")

    def test_next_to_a_local_path_is_honored(self):
        resp = self.client.post("/login?next=/history", data={"password": "testpass-123456"})
        self.assertEqual(resp.status_code, 302)
        self.assertEqual(resp.headers["Location"], "/history")

    def test_lockout_blocks_further_attempts(self):
        for _ in range(auth._MAX_ATTEMPTS):
            self.client.post("/login", data={"password": "nope"})
        resp = self.client.post("/login", data={"password": "testpass-123456"})
        self.assertIn(b"Too many attempts", resp.data)

    def test_lockout_expires_through_the_http_layer(self):
        with mock.patch("dashboard.auth.time.time") as mock_time:
            mock_time.return_value = 1_000_000.0
            for _ in range(auth._MAX_ATTEMPTS):
                self.client.post("/login", data={"password": "nope"})
            resp = self.client.post("/login", data={"password": "testpass-123456"})
            self.assertIn(b"Too many attempts", resp.data)

            mock_time.return_value = 1_000_000.0 + auth._LOCKOUT_S + 1
            resp = self.client.post("/login", data={"password": "testpass-123456"})
            self.assertEqual(resp.status_code, 302)

    def test_logout_requires_login_again(self):
        self.login()
        self.client.post("/logout", data={"csrf_token": self.csrf()})
        resp = self.client.get("/", follow_redirects=False)
        self.assertEqual(resp.status_code, 302)

    def test_logout_without_csrf_token_is_rejected(self):
        self.login()
        resp = self.client.post("/logout")
        self.assertEqual(resp.status_code, 400)


class HostAllowListTests(DashboardCase):
    """Issue #93: refuse a Host header that could come from DNS rebinding."""

    def get(self, path, host):
        return self.client.get(path, headers={"Host": host}, follow_redirects=False)

    def test_foreign_hostname_is_refused_everywhere(self):
        for path in ("/", "/login", "/static/style.css"):
            self.assertEqual(self.get(path, "evil.example").status_code, 400, path)
            self.assertEqual(self.get(path, "evil.example:8080").status_code, 400, path)

    def test_refused_even_with_a_valid_session(self):
        self.login()
        self.assertEqual(self.get("/", "evil.example").status_code, 400)

    def test_ip_literals_are_allowed(self):
        for host in ("192.168.1.5:8080", "192.168.1.5", "100.101.102.103:8080",
                     "[::1]:8080", "[fe80::1]"):
            self.assertEqual(self.get("/login", host).status_code, 200, host)

    def test_this_machines_names_are_allowed(self):
        with mock.patch("dashboard.server.socket.gethostname", return_value="PiEwing"):
            client = create_app().test_client()
        for host in ("piewing", "PIEWING:8080", "piewing.local", "piewing.local.:8080",
                     "localhost:8080"):
            resp = client.get("/login", headers={"Host": host})
            self.assertEqual(resp.status_code, 200, host)

    def test_tailscale_magicdns_names_are_allowed(self):
        self.assertEqual(self.get("/login", "piewing.tail1234.ts.net").status_code, 200)

    def test_ts_net_lookalike_is_refused(self):
        self.assertEqual(self.get("/login", "piewing.tail1234.ts.net.evil.example").status_code,
                         400)
        self.assertEqual(self.get("/login", "evilts.net").status_code, 400)

    def test_extra_names_from_the_environment(self):
        with mock.patch.dict(os.environ, {"CS370_DASHBOARD_HOSTS": " gecko.home , Other.LAN "}):
            client = create_app().test_client()
        for host in ("gecko.home", "other.lan:8080"):
            self.assertEqual(client.get("/login", headers={"Host": host}).status_code, 200, host)
        self.assertEqual(client.get("/login", headers={"Host": "evil.example"}).status_code, 400)


class PasswordChangeTests(DashboardCase):
    """Issue #96: change the password from the dashboard, no SSH."""

    def setUp(self):
        super().setUp()
        self.env_file = os.path.join(self._tmp.name, "dashboard.env")
        with open(self.env_file, "w") as f:
            f.write("CS370_DASHBOARD_PASSWORD=testpass-123456\nCS370_DASHBOARD_SECRET=abc\n")
        os.chmod(self.env_file, 0o600)
        p = mock.patch.dict(os.environ, {"CS370_DASHBOARD_ENV_FILE": self.env_file})
        p.start()
        self.addCleanup(p.stop)
        self.login()

    def change(self, current="testpass-123456", new="a-brand-new-pw", confirm=None, csrf=True):
        data = {"current": current, "new": new, "confirm": new if confirm is None else confirm}
        if csrf:
            data["csrf_token"] = self.csrf()
        return self.client.post("/password", data=data)

    def env_text(self):
        with open(self.env_file) as f:
            return f.read()

    def test_form_is_shown(self):
        resp = self.client.get("/password")
        self.assertEqual(resp.status_code, 200)
        self.assertIn(b"Change password", resp.data)

    def test_change_rewrites_the_file_and_logs_everyone_out(self):
        captured = self.client.get_cookie("session").value
        resp = self.change()
        self.assertEqual(resp.status_code, 302)
        self.assertIn("/login", resp.headers["Location"])
        self.assertEqual(self.env_text(),
                         "CS370_DASHBOARD_PASSWORD=a-brand-new-pw\nCS370_DASHBOARD_SECRET=abc\n")
        self.assertEqual(os.stat(self.env_file).st_mode & 0o777, 0o600)
        self.assertEqual(os.listdir(self._tmp.name).count("dashboard.env"), 1)
        self.assertFalse([n for n in os.listdir(self._tmp.name) if n.endswith(".tmp")])
        # The cookie from before the change no longer works...
        self.client.set_cookie("session", captured)
        self.assertEqual(self.client.get("/", follow_redirects=False).status_code, 302)
        # ...the old password is refused and the new one works.
        resp = self.client.post("/login", data={"password": "testpass-123456"})
        self.assertIn(b"Wrong password", resp.data)
        resp = self.client.post("/login", data={"password": "a-brand-new-pw"})
        self.assertEqual(resp.status_code, 302)
        self.assertEqual(self.client.get("/", follow_redirects=False).status_code, 200)

    def test_wrong_current_password_changes_nothing_and_counts_as_an_attempt(self):
        before = self.env_text()
        resp = self.change(current="not-the-password")
        self.assertEqual(resp.status_code, 400)
        self.assertIn(b"current password is wrong", resp.data)
        self.assertEqual(self.env_text(), before)
        self.assertEqual(len(auth._attempts.get("127.0.0.1", [])), 1)

    def test_lockout_applies_to_the_current_password(self):
        for _ in range(auth._MAX_ATTEMPTS):
            self.change(current="not-the-password")
        resp = self.change()
        self.assertIn(b"Too many attempts", resp.data)
        self.assertIn("testpass-123456", self.env_text())

    def test_bad_new_passwords_are_refused(self):
        before = self.env_text()
        for new, confirm, msg in (("short", None, b"at least 12"),
                                  ("a-brand-new-pw", "a-different-pw", b"don&#39;t match"),
                                  ("line\nbreak-123456", None, b"control characters"),
                                  ('has"quote-123456', None, b"quotes"),
                                  (" leading-space-pw", None, b"start or end with a space")):
            resp = self.change(new=new, confirm=confirm)
            self.assertEqual(resp.status_code, 400, new)
            self.assertIn(msg, resp.data, new)
        self.assertEqual(self.env_text(), before)

    def test_missing_csrf_token_is_rejected(self):
        resp = self.change(csrf=False)
        self.assertEqual(resp.status_code, 400)
        self.assertIn("testpass-123456", self.env_text())

    def test_unwritable_file_gives_a_generic_message(self):
        err = PermissionError(13, "Permission denied", self.env_file)
        with mock.patch("dashboard.auth.write_password", side_effect=err), \
                mock.patch("sys.stderr"):
            resp = self.change()
        self.assertEqual(resp.status_code, 400)
        self.assertIn(b"Could not save the new password", resp.data)
        self.assertNotIn(self._tmp.name.encode(), resp.data)
        # Nothing changed: the old password still logs in.
        self.assertEqual(self.client.get("/", follow_redirects=False).status_code, 200)

    def test_new_password_equal_to_the_current_one_is_refused(self):
        before = self.env_text()
        resp = self.change(new="testpass-123456", confirm="testpass-123456")
        self.assertEqual(resp.status_code, 400)
        self.assertIn(b"must be different", resp.data)
        self.assertEqual(self.env_text(), before)

    def test_change_holds_a_lock_across_the_check_write_and_swap(self):
        # Regression: write_password landing on disk and the in-memory
        # os.environ/secret_key swap used to be two separate, unlocked
        # steps, so two concurrent changes could interleave and leave the
        # file and the running server disagreeing about the password
        # until a restart. write_password runs inside _password_lock, so
        # a reentrant, non-blocking acquire from here must fail.
        observed = {}
        real_write = auth.write_password

        def spy(*a, **kw):
            # If the lock were NOT already held, this acquires it -- release
            # again right away so a buggy run doesn't leave it locked for
            # every later test that shares this module-level lock.
            got = server._password_lock.acquire(blocking=False)
            if got:
                server._password_lock.release()
            observed["locked"] = not got
            return real_write(*a, **kw)

        with mock.patch("dashboard.auth.write_password", side_effect=spy):
            self.change()
        self.assertTrue(observed.get("locked"))

    def test_not_available_without_an_env_file(self):
        with mock.patch.dict(os.environ, {}):
            os.environ.pop("CS370_DASHBOARD_ENV_FILE")
            resp = self.client.get("/password")
            self.assertIn(b"isn't available", resp.data)
            resp = self.change()
            self.assertEqual(resp.status_code, 200)
            self.assertIn(b"isn't available", resp.data)
        self.assertIn("testpass-123456", self.env_text())


class SessionLifetimeTests(DashboardCase):
    """Issue #92: bounded session lifetime; a password change logs everyone out."""

    def _cookie(self):
        cookie = self.client.get_cookie("session")
        self.assertIsNotNone(cookie)
        return cookie.value

    def test_login_sets_a_permanent_cookie_with_an_expiry(self):
        self.login()
        cookie = self.client.get_cookie("session")
        self.assertIsNotNone(cookie.expires)

    def test_session_is_rejected_after_a_password_change(self):
        self.login()
        captured = self._cookie()
        with mock.patch.dict(os.environ, {"CS370_DASHBOARD_PASSWORD": "a-new-password",
                                          "CS370_DASHBOARD_SECRET": "fixed"}):
            before = create_app().test_client()
            # Same secret, same password: a cookie from that app still works...
            before.post("/login", data={"password": "a-new-password"})
            self.assertEqual(before.get("/", follow_redirects=False).status_code, 200)
            kept = before.get_cookie("session").value
        with mock.patch.dict(os.environ, {"CS370_DASHBOARD_PASSWORD": "another-password",
                                          "CS370_DASHBOARD_SECRET": "fixed"}):
            after = create_app().test_client()
        # ...but not once the password has changed, even with the secret kept.
        after.set_cookie("session", kept)
        resp = after.get("/", follow_redirects=False)
        self.assertEqual(resp.status_code, 302)
        self.assertIn("/login", resp.headers["Location"])
        # And a cookie from the original app is rejected too.
        after.set_cookie("session", captured)
        self.assertEqual(after.get("/", follow_redirects=False).status_code, 302)

    def test_same_secret_and_password_keep_sessions_across_restarts(self):
        env = {"CS370_DASHBOARD_PASSWORD": "a-new-password", "CS370_DASHBOARD_SECRET": "fixed"}
        with mock.patch.dict(os.environ, env):
            first = create_app().test_client()
            first.post("/login", data={"password": "a-new-password"})
            kept = first.get_cookie("session").value
            second = create_app().test_client()
        second.set_cookie("session", kept)
        self.assertEqual(second.get("/", follow_redirects=False).status_code, 200)

    def test_session_expires_after_the_lifetime(self):
        from dashboard import server
        with mock.patch("dashboard.server.time.time") as mock_time:
            mock_time.return_value = 1_000_000.0
            self.login()
            mock_time.return_value = 1_000_000.0 + server.SESSION_LIFETIME_S - 60
            self.assertEqual(self.client.get("/", follow_redirects=False).status_code, 200)
            mock_time.return_value = 1_000_000.0 + server.SESSION_LIFETIME_S + 60
            resp = self.client.get("/", follow_redirects=False)
        self.assertEqual(resp.status_code, 302)
        self.assertIn("/login", resp.headers["Location"])

    def test_session_without_a_login_time_is_rejected(self):
        self.login()
        with self.client.session_transaction() as sess:
            del sess["login_at"]
        self.assertEqual(self.client.get("/", follow_redirects=False).status_code, 302)


class IndexPageTests(DashboardCase):
    """Issue #118: the recommendation card on / (dashboard/advisory.py's
    advise(), wired to the active profile and live status)."""

    def setUp(self):
        super().setUp()
        self._run_dir = tempfile.TemporaryDirectory()
        self.addCleanup(self._run_dir.cleanup)
        self._run_patch = mock.patch.dict(os.environ, {"CS370_RUN_DIR": self._run_dir.name},
                                           clear=False)
        self._run_patch.start()
        self.addCleanup(self._run_patch.stop)

    def _write_status(self, dht=None, light=None):
        data = {
            "generated_at": time.time(),
            "sources": {
                "dht": dht or {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
                               "value": {"temp_c": 26.0, "rh": 60.0}},
                "light": light or {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                                    "value": {"lux": 10.0}},
            },
        }
        with open(os.path.join(self._run_dir.name, "status.json"), "w") as f:
            json.dump(data, f)

    def _activate_profile(self, text=MIN_OK):
        self.client.post("/profiles",
                          data={"name": "gecko1", "text": text, "csrf_token": self.csrf()})
        self.client.post("/profiles/gecko1/activate", data={"csrf_token": self.csrf()})

    def _recommendation_html(self, resp) -> bytes:
        """Just the Recommendation card's own markup -- the sensor cards
        below it also render badge-fake/badge-suspect, so asserting
        against the whole page would pass even if the card itself dropped
        a badge."""
        html = resp.data
        start = html.index(b"<h2>Recommendation</h2>")
        end = html.index(b'<div class="card">', start)
        return html[start:end]

    def test_shows_unavailable_banner_with_no_status_json(self):
        self.login()
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("CS370_RUN_DIR", None)
            os.environ.pop("XDG_RUNTIME_DIR", None)
            resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)
        self.assertIn(b"Live status unavailable", resp.data)

    def test_no_active_profile_shows_plain_message(self):
        self.login()
        self._write_status()
        resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)
        self.assertIn(b"No active profile is set", resp.data)

    def test_within_range_shows_target_and_verdict(self):
        self.login()
        self._activate_profile()
        self._write_status()
        resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)
        card = self._recommendation_html(resp)
        self.assertIn(b"40.0-60.0", card)
        self.assertIn(b"within range", card)

    def test_dead_dht_explains_why_rather_than_just_saying_unknown(self):
        self.login()
        self._activate_profile()
        self._write_status(dht={"state": "dead", "suspect": False, "fake": False,
                                 "age_s": None, "value": {"temp_c": None, "rh": None}})
        resp = self.client.get("/")
        card = self._recommendation_html(resp)
        self.assertIn(b"unknown", card)
        self.assertIn(b"has not reported in too long to trust", card)

    def test_stale_dht_explains_why_on_the_recommendation(self):
        self.login()
        self._activate_profile()
        self._write_status(dht={"state": "stale", "suspect": False, "fake": False,
                                 "age_s": 30.0, "value": {"temp_c": 26.0, "rh": 60.0}})
        resp = self.client.get("/")
        card = self._recommendation_html(resp)
        self.assertIn(b"unknown", card)
        self.assertIn(b"last sample is too old to trust", card)

    def test_suspect_dht_explains_why_on_the_recommendation(self):
        self.login()
        self._activate_profile()
        self._write_status(dht={"state": "live", "suspect": True, "fake": False,
                                 "age_s": 1.0, "value": {"temp_c": 26.0, "rh": 60.0}})
        resp = self.client.get("/")
        card = self._recommendation_html(resp)
        self.assertIn(b"unknown", card)
        self.assertIn(b"failed a plausibility check", card)

    def test_fake_dht_value_shows_a_fake_badge_on_the_recommendation(self):
        self.login()
        self._activate_profile()
        self._write_status(dht={"state": "live", "suspect": False, "fake": True, "age_s": 1.0,
                                 "value": {"temp_c": 26.0, "rh": 50.0}})
        resp = self.client.get("/")
        self.assertIn(b"FAKE", self._recommendation_html(resp))

    def test_risk_note_is_shown_for_bright_light_with_direct_sunlight(self):
        self.login()
        self._activate_profile(MIN_OK + "sunlight=direct\n")
        self._write_status(light={"state": "live", "suspect": False, "fake": False,
                                   "age_s": 0.5, "value": {"lux": 5000.0}})
        resp = self.client.get("/")
        self.assertIn(b"evaporation", self._recommendation_html(resp))

    def test_fake_light_reading_shows_a_fake_badge_on_the_risk_note(self):
        self.login()
        self._activate_profile(MIN_OK + "sunlight=direct\n")
        self._write_status(light={"state": "live", "suspect": False, "fake": True,
                                   "age_s": 0.5, "value": {"lux": 5000.0}})
        resp = self.client.get("/")
        card = self._recommendation_html(resp)
        self.assertIn(b"evaporation", card)
        self.assertIn(b"FAKE", card)

    def test_unreadable_active_profile_shows_the_specific_reason_not_the_generic_one(self):
        # advise() itself cannot tell "no active profile" apart from "the
        # active profile could not be read" -- both arrive as fields=None.
        # index() is what tells them apart (dashboard/server.py's
        # active_profile_fields()); this proves that wiring actually works.
        self.login()
        self._activate_profile()
        self._write_status()
        profile_path = os.path.join(self._tmp.name, "profiles", "gecko1.profile")
        with open(profile_path, "w") as f:
            f.write("not a valid profile file at all\n")
        resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)
        card = self._recommendation_html(resp)
        self.assertNotIn(b"No active profile is set", card)
        self.assertIn(b"line 1: expected key=value", card)

    def test_unreadable_profiles_directory_shows_its_own_reason(self):
        self.login()
        self._write_status()
        profiles_dir = os.path.join(self._tmp.name, "profiles")
        os.makedirs(profiles_dir, exist_ok=True)
        with mock.patch("tools.profile.list_profiles",
                         side_effect=pf.ProfileError("cannot read the profiles directory")):
            resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)
        card = self._recommendation_html(resp)
        self.assertIn(b"The profiles directory could not be read.", card)


class ApiHistoryRouteTests(DashboardCase):
    def test_bad_metric_is_400(self):
        self.login()
        resp = self.client.get("/api/history?metric=bogus")
        self.assertEqual(resp.status_code, 400)
        self.assertIn("error", resp.get_json())

    def test_missing_rollup_dir_is_a_clean_200(self):
        self.login()
        resp = self.client.get("/api/history?metric=rh")  # default range, no data written yet
        self.assertEqual(resp.status_code, 200)
        body = resp.get_json()
        self.assertEqual(body["points"], [])
        self.assertTrue(body["problems"])

    def test_requires_login(self):
        resp = self.client.get("/api/history?metric=rh", follow_redirects=False)
        self.assertEqual(resp.status_code, 302)


class ProfileRoutesTests(DashboardCase):
    def test_create_list_edit_activate_delete_flow(self):
        self.login()

        resp = self.client.post("/profiles",
                                 data={"name": "gecko1", "text": MIN_OK, "csrf_token": self.csrf()},
                                 follow_redirects=True)
        self.assertEqual(resp.status_code, 200)
        self.assertIn(b"gecko1", resp.data)

        resp = self.client.get("/profiles/gecko1/edit")
        self.assertEqual(resp.status_code, 200)
        self.assertIn(b"target_rh_min", resp.data)

        resp = self.client.post("/profiles/gecko1/activate", data={"csrf_token": self.csrf()},
                                 follow_redirects=True)
        self.assertEqual(resp.status_code, 200)

        resp = self.client.post("/profiles/gecko1/delete", data={"csrf_token": self.csrf()},
                                 follow_redirects=True)
        self.assertEqual(resp.status_code, 200)
        self.assertNotIn(b">gecko1<", resp.data)

    def test_crlf_textarea_submission_is_accepted_not_rejected(self):
        # Every browser's <textarea> submits CRLF line endings regardless
        # of OS (the HTML spec requires it); the C validator rejects a
        # bare CR. Without normalizing this server-side, every real
        # browser save/edit of a profile fails, every time.
        self.login()
        crlf_text = MIN_OK.replace("\n", "\r\n")
        resp = self.client.post("/profiles",
                                 data={"name": "gecko1", "text": crlf_text,
                                       "csrf_token": self.csrf()})
        self.assertEqual(resp.status_code, 302)

        resp = self.client.get("/profiles/gecko1/edit")
        self.assertIn(b"target_rh_min=40", resp.data)

    def test_crlf_textarea_submission_is_accepted_on_edit_too(self):
        self.login()
        self.client.post("/profiles",
                          data={"name": "gecko1", "text": MIN_OK, "csrf_token": self.csrf()})
        edited = MIN_OK.replace("target_rh_min=40", "target_rh_min=35").replace("\n", "\r\n")
        resp = self.client.post("/profiles/gecko1",
                                 data={"text": edited, "csrf_token": self.csrf()})
        self.assertEqual(resp.status_code, 302)
        resp = self.client.get("/profiles/gecko1/edit")
        self.assertIn(b"target_rh_min=35", resp.data)

    def test_invalid_profile_text_is_rejected_with_message_shown(self):
        self.login()
        bad = MIN_OK + "sunlight=blazing\n"
        resp = self.client.post("/profiles",
                                 data={"name": "gecko1", "text": bad, "csrf_token": self.csrf()})
        self.assertEqual(resp.status_code, 400)
        self.assertIn(b"sunlight", resp.data)

    def test_name_url_mismatch_is_rejected(self):
        self.login()
        self.client.post("/profiles",
                          data={"name": "gecko1", "text": MIN_OK, "csrf_token": self.csrf()})
        other = MIN_OK.replace("name=gecko1", "name=gecko2")
        resp = self.client.post("/profiles/gecko1", data={"text": other, "csrf_token": self.csrf()})
        self.assertEqual(resp.status_code, 400)

    def test_create_without_csrf_token_is_rejected(self):
        self.login()
        resp = self.client.post("/profiles", data={"name": "gecko1", "text": MIN_OK})
        self.assertEqual(resp.status_code, 400)

    def test_non_ascii_csrf_token_is_a_plain_400_not_a_500(self):
        self.login()
        resp = self.client.post("/profiles",
                                 data={"name": "gecko1", "text": MIN_OK, "csrf_token": "töken"})
        self.assertEqual(resp.status_code, 400)

    def test_create_does_not_silently_overwrite_an_existing_profile(self):
        self.login()
        self.client.post("/profiles",
                          data={"name": "gecko1", "text": MIN_OK, "csrf_token": self.csrf()})
        other = MIN_OK.replace("target_rh_min=40", "target_rh_min=20")
        resp = self.client.post("/profiles",
                                 data={"name": "gecko1", "text": other, "csrf_token": self.csrf()})
        self.assertEqual(resp.status_code, 400)
        self.assertIn(b"already exists", resp.data)
        resp = self.client.get("/profiles/gecko1/edit")
        self.assertIn(b"target_rh_min=40", resp.data)

    def test_edit_nonexistent_profile_is_404(self):
        self.login()
        resp = self.client.get("/profiles/doesnotexist/edit")
        self.assertEqual(resp.status_code, 404)

    def test_profile_routes_require_login(self):
        resp = self.client.get("/profiles", follow_redirects=False)
        self.assertEqual(resp.status_code, 302)


class TabStripTests(DashboardCase):
    """Issue #111: every page shows the saved profiles as tabs, not just
    /profiles, so switching which animal is active doesn't need a trip
    there first."""

    def setUp(self):
        super().setUp()
        self.login()
        self.client.post("/profiles",
                          data={"name": "gecko1", "text": MIN_OK, "csrf_token": self.csrf()})
        other = MIN_OK.replace("name=gecko1", "name=gecko2").replace(
            "target_rh_min=40", "target_rh_min=50")
        self.client.post("/profiles",
                          data={"name": "gecko2", "text": other, "csrf_token": self.csrf()})
        self.client.post("/profiles/gecko1/activate", data={"csrf_token": self.csrf()})

    def tabs_html(self, resp) -> bytes:
        m = re.search(rb'<nav class="tabs">(.*?)</nav>', resp.data, re.S)
        self.assertIsNotNone(m, "no tabs nav found in the page")
        return m.group(1)

    def test_tabs_appear_on_the_status_and_history_pages(self):
        for path in ("/", "/history"):
            resp = self.client.get(path)
            self.assertIn(b'class="tab tab-active">gecko1<', resp.data, path)
            self.assertIn(b'/profiles/gecko2/activate', resp.data, path)

    def test_active_tab_is_not_a_clickable_form(self):
        # No <form> anywhere in the tab strip targets the active profile's
        # own activate route -- only the inactive one(s) do.
        tabs = self.tabs_html(self.client.get("/"))
        self.assertNotIn(b"/profiles/gecko1/activate", tabs)
        self.assertIn(b"/profiles/gecko2/activate", tabs)

    def test_no_tab_strip_when_logged_out(self):
        self.client.post("/logout", data={"csrf_token": self.csrf()})
        resp = self.client.get("/login")
        self.assertNotIn(b'class="tabs"', resp.data)

    def test_next_preserves_the_query_string(self):
        resp = self.client.get("/history?metric=lux")
        tabs = self.tabs_html(resp)
        self.assertIn(b'value="/history?metric=lux"', tabs)

    def test_clicking_a_tab_from_history_switches_active_and_returns_there(self):
        resp = self.client.post("/profiles/gecko2/activate",
                                 data={"csrf_token": self.csrf(), "next": "/history"},
                                 follow_redirects=False)
        self.assertEqual(resp.status_code, 302)
        self.assertEqual(resp.headers["Location"], "/history")
        resp = self.client.get("/history")
        self.assertIn(b'class="tab tab-active">gecko2<', resp.data)

    def test_the_profiles_table_activate_button_still_returns_to_profiles(self):
        # No "next" field (the /profiles table's own form, unlike a tab) --
        # must keep the pre-tabs behavior instead of defaulting to /.
        resp = self.client.post("/profiles/gecko2/activate", data={"csrf_token": self.csrf()},
                                 follow_redirects=False)
        self.assertEqual(resp.headers["Location"], "/profiles")

    def test_a_foreign_next_is_ignored_like_logins_next(self):
        resp = self.client.post("/profiles/gecko2/activate",
                                 data={"csrf_token": self.csrf(), "next": "https://evil.example/"},
                                 follow_redirects=False)
        self.assertEqual(resp.headers["Location"], "/")

    def test_tab_click_without_csrf_is_rejected(self):
        resp = self.client.post("/profiles/gecko2/activate", data={"next": "/history"})
        self.assertEqual(resp.status_code, 400)

    def test_unreadable_profiles_directory_shows_a_banner_not_a_500(self):
        with mock.patch("tools.profile.list_profiles", side_effect=pf.ProfileError("boom")):
            resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)
        self.assertIn(b"Profiles unavailable", resp.data)

    def test_an_unreadable_active_file_also_shows_a_banner_not_a_500(self):
        # get_active is a separate raise point from list_profiles.
        with mock.patch("tools.profile.get_active", side_effect=pf.ProfileError("boom")):
            resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)
        self.assertIn(b"Profiles unavailable", resp.data)

    def test_no_active_profile_is_noted_when_nothing_is_activated(self):
        with mock.patch("tools.profile.get_active", return_value=None):
            resp = self.client.get("/")
        self.assertIn(b"No active profile", resp.data)

    def test_activate_error_page_does_not_offer_a_next_back_into_itself(self):
        # Regression: that page's own request.method is POST, so a tab
        # clicked from it must not send a "next" pointing at the
        # POST-only /profiles/<name>/activate it was just rendered from --
        # the browser would GET that URL next and get a 405.
        with mock.patch("tools.profile.set_active", side_effect=pf.ProfileError("no such profile")):
            resp = self.client.post("/profiles/gecko2/activate", data={"csrf_token": self.csrf()})
        self.assertEqual(resp.status_code, 400)
        self.assertNotIn(b'name="next" value="/profiles/gecko2/activate"', resp.data)

    def test_activate_failure_page_survives_an_unreadable_directory(self):
        # Regression: profiles_activate's own 400 branch used to call
        # list_profiles/get_active again, unguarded -- an unreadable
        # directory at that moment turned the failure path itself into an
        # unhandled 500 instead of the 400 this is supposed to be.
        with mock.patch("tools.profile.set_active", side_effect=pf.ProfileError("no such profile")), \
                mock.patch("tools.profile.list_profiles", side_effect=pf.ProfileError("boom")):
            resp = self.client.post("/profiles/gecko2/activate", data={"csrf_token": self.csrf()})
        self.assertEqual(resp.status_code, 400)
        self.assertIn(b"no such profile", resp.data)


class SecurityHeaderTests(DashboardCase):
    """Issue #85: every response forbids framing (clickjacking: another
    site's page loading /profiles in an invisible iframe and steering a
    logged-in user's clicks), plus nosniff and a same-origin referrer."""

    EXPECTED = {
        "X-Frame-Options": "DENY",
        "Content-Security-Policy": "frame-ancestors 'none'",
        "X-Content-Type-Options": "nosniff",
        "Referrer-Policy": "same-origin",
    }

    def assert_headers(self, resp):
        for name, value in self.EXPECTED.items():
            self.assertEqual(resp.headers.get(name), value, f"{name} on {resp.request.path}")

    def test_login_page(self):
        self.assert_headers(self.client.get("/login"))

    def test_redirect_to_login(self):
        resp = self.client.get("/profiles", follow_redirects=False)
        self.assertEqual(resp.status_code, 302)
        self.assert_headers(resp)

    def test_authenticated_pages(self):
        self.login()
        for path in ("/", "/profiles", "/history", "/api/history?metric=rh"):
            self.assert_headers(self.client.get(path))


if __name__ == "__main__":
    unittest.main()
