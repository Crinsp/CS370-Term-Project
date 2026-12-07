import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from dashboard import auth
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
            {"CS370_DASHBOARD_PASSWORD": "testpass", "CS370_DATA_DIR": self._tmp.name},
            clear=False,
        )
        self._patch.start()
        self.addCleanup(self._patch.stop)
        self.app = create_app()
        self.client = self.app.test_client()

    def login(self):
        return self.client.post("/login", data={"password": "testpass"},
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
            resp = self.client.post(f"/login?next={evil}", data={"password": "testpass"})
            self.assertEqual(resp.status_code, 302)
            self.assertEqual(resp.headers["Location"], "/")

    def test_next_to_a_local_path_is_honored(self):
        resp = self.client.post("/login?next=/history", data={"password": "testpass"})
        self.assertEqual(resp.status_code, 302)
        self.assertEqual(resp.headers["Location"], "/history")

    def test_unauthenticated_post_redirect_lands_on_index_not_a_405(self):
        # A POST-only route's own path is not a safe "next": replaying it
        # as a GET after login would 405 instead of landing somewhere real.
        resp = self.client.post("/profiles/gecko1/delete", follow_redirects=False)
        self.assertEqual(resp.status_code, 302)
        self.assertNotIn("delete", resp.headers["Location"])
        resp = self.client.post(resp.headers["Location"], data={"password": "testpass"},
                                 follow_redirects=True)
        self.assertEqual(resp.status_code, 200)

    def test_lockout_blocks_further_attempts(self):
        for _ in range(auth._MAX_ATTEMPTS):
            self.client.post("/login", data={"password": "nope"})
        resp = self.client.post("/login", data={"password": "testpass"})
        self.assertIn(b"Too many attempts", resp.data)

    def test_lockout_expires_through_the_http_layer(self):
        with mock.patch("dashboard.auth.time.time") as mock_time:
            mock_time.return_value = 1_000_000.0
            for _ in range(auth._MAX_ATTEMPTS):
                self.client.post("/login", data={"password": "nope"})
            resp = self.client.post("/login", data={"password": "testpass"})
            self.assertIn(b"Too many attempts", resp.data)

            mock_time.return_value = 1_000_000.0 + auth._LOCKOUT_S + 1
            resp = self.client.post("/login", data={"password": "testpass"})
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

    def test_unreadable_profiles_dir_is_a_plain_error_not_a_500(self):
        self.login()
        with mock.patch("dashboard.server.pf.list_profiles",
                         side_effect=pf.ProfileError("cannot read profiles: Permission denied")):
            resp = self.client.get("/profiles")
        self.assertEqual(resp.status_code, 200)
        self.assertIn(b"Permission denied", resp.data)

    def test_unreadable_profiles_dir_on_create_is_a_plain_500_not_unhandled(self):
        self.login()
        with mock.patch("dashboard.server.pf.list_profiles",
                         side_effect=pf.ProfileError("cannot read profiles: Permission denied")):
            resp = self.client.post("/profiles",
                                     data={"name": "gecko1", "text": MIN_OK,
                                           "csrf_token": self.csrf()})
        self.assertEqual(resp.status_code, 500)
        self.assertIn(b"Permission denied", resp.data)

    def test_unreadable_profiles_dir_while_rendering_a_delete_error_degrades_gracefully(self):
        self.login()
        self.client.post("/profiles",
                          data={"name": "gecko1", "text": MIN_OK, "csrf_token": self.csrf()})
        with mock.patch("dashboard.server.pf.delete",
                         side_effect=pf.ProfileError("no such profile: gecko1")), \
             mock.patch("dashboard.server.pf.list_profiles",
                        side_effect=pf.ProfileError("cannot read profiles: Permission denied")):
            resp = self.client.post("/profiles/gecko1/delete", data={"csrf_token": self.csrf()})
        self.assertEqual(resp.status_code, 400)
        self.assertIn(b"no such profile", resp.data)


if __name__ == "__main__":
    unittest.main()
