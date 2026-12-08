import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from dashboard import auth
from dashboard.auth import ConfigError
from dashboard.server import create_app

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
            mock_time.return_value = 1_000_000.0 + 13 * 3600
            resp = self.client.get("/", follow_redirects=False)
        self.assertEqual(resp.status_code, 302)
        self.assertIn("/login", resp.headers["Location"])

    def test_session_without_a_login_time_is_rejected(self):
        self.login()
        with self.client.session_transaction() as sess:
            del sess["login_at"]
        self.assertEqual(self.client.get("/", follow_redirects=False).status_code, 302)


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

    def test_not_available_without_an_env_file(self):
        with mock.patch.dict(os.environ, {}):
            os.environ.pop("CS370_DASHBOARD_ENV_FILE")
            resp = self.client.get("/password")
            self.assertIn(b"isn't available", resp.data)
            resp = self.change()
        self.assertIn("testpass-123456", self.env_text())


class IndexPageTests(DashboardCase):
    def test_shows_unavailable_banner_with_no_status_json(self):
        self.login()
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("CS370_RUN_DIR", None)
            os.environ.pop("XDG_RUNTIME_DIR", None)
            resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)
        self.assertIn(b"Live status unavailable", resp.data)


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
