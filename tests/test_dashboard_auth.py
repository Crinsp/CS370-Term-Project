import unittest
from unittest import mock

from dashboard import auth


class ConfiguredPasswordTests(unittest.TestCase):
    def test_missing_password_raises_config_error(self):
        with mock.patch.dict("os.environ", {}, clear=True):
            with self.assertRaises(auth.ConfigError):
                auth.configured_password()

    def test_empty_password_raises_config_error(self):
        with mock.patch.dict("os.environ", {"CS370_DASHBOARD_PASSWORD": ""}, clear=True):
            with self.assertRaises(auth.ConfigError):
                auth.configured_password()

    def test_set_password_is_returned(self):
        with mock.patch.dict("os.environ", {"CS370_DASHBOARD_PASSWORD": "secret"}, clear=True):
            self.assertEqual(auth.configured_password(), "secret")


class CheckPasswordTests(unittest.TestCase):
    def setUp(self):
        self._patch = mock.patch.dict("os.environ", {"CS370_DASHBOARD_PASSWORD": "right"},
                                       clear=True)
        self._patch.start()
        self.addCleanup(self._patch.stop)
        auth._attempts.clear()

    def test_correct_password_passes(self):
        self.assertTrue(auth.check_password("1.2.3.4", "right"))

    def test_wrong_password_fails(self):
        self.assertFalse(auth.check_password("1.2.3.4", "wrong"))

    def test_lockout_after_max_attempts(self):
        for _ in range(auth._MAX_ATTEMPTS):
            auth.check_password("1.2.3.4", "wrong")
        self.assertGreater(auth.locked_out("1.2.3.4"), 0)

    def test_lockout_is_per_address(self):
        for _ in range(auth._MAX_ATTEMPTS):
            auth.check_password("1.2.3.4", "wrong")
        self.assertEqual(auth.locked_out("5.6.7.8"), 0)

    def test_correct_password_clears_the_lockout(self):
        for _ in range(auth._MAX_ATTEMPTS - 1):
            auth.check_password("1.2.3.4", "wrong")
        self.assertTrue(auth.check_password("1.2.3.4", "right"))
        self.assertEqual(auth.locked_out("1.2.3.4"), 0)

    def test_lockout_expires(self):
        now = 1000.0
        for _ in range(auth._MAX_ATTEMPTS):
            auth.check_password("1.2.3.4", "wrong", now=now)
        self.assertGreater(auth.locked_out("1.2.3.4", now=now), 0)
        self.assertEqual(auth.locked_out("1.2.3.4", now=now + auth._LOCKOUT_S + 1), 0)

    def test_non_ascii_attempt_fails_cleanly_instead_of_raising(self):
        self.assertFalse(auth.check_password("1.2.3.4", "wröng"))

    def test_non_ascii_attempt_still_counts_toward_lockout(self):
        for _ in range(auth._MAX_ATTEMPTS):
            auth.check_password("1.2.3.4", "wröng")
        self.assertGreater(auth.locked_out("1.2.3.4"), 0)


class NonAsciiConfiguredPasswordTests(unittest.TestCase):
    def setUp(self):
        self._patch = mock.patch.dict("os.environ", {"CS370_DASHBOARD_PASSWORD": "pâsswörd"},
                                       clear=True)
        self._patch.start()
        self.addCleanup(self._patch.stop)
        auth._attempts.clear()

    def test_non_ascii_configured_password_can_be_matched(self):
        self.assertTrue(auth.check_password("1.2.3.4", "pâsswörd"))

    def test_wrong_ascii_attempt_against_non_ascii_password_fails_cleanly(self):
        self.assertFalse(auth.check_password("1.2.3.4", "wrong"))


if __name__ == "__main__":
    unittest.main()
