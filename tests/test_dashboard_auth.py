import os
import tempfile
import threading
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
        with mock.patch.dict("os.environ", {"CS370_DASHBOARD_PASSWORD": "secret-123456"}, clear=True):
            self.assertEqual(auth.configured_password(), "secret-123456")


    def test_password_shorter_than_minimum_raises_config_error(self):
        short = "a" * (auth.MIN_PASSWORD_LEN - 1)
        with mock.patch.dict("os.environ", {"CS370_DASHBOARD_PASSWORD": short}, clear=True):
            with self.assertRaises(auth.ConfigError):
                auth.configured_password()

    def test_password_of_exactly_the_minimum_is_accepted(self):
        pw = "a" * auth.MIN_PASSWORD_LEN
        with mock.patch.dict("os.environ", {"CS370_DASHBOARD_PASSWORD": pw}, clear=True):
            self.assertEqual(auth.configured_password(), pw)


class TryLoginTests(unittest.TestCase):
    def setUp(self):
        self._patch = mock.patch.dict("os.environ", {"CS370_DASHBOARD_PASSWORD": "right-password"},
                                       clear=True)
        self._patch.start()
        self.addCleanup(self._patch.stop)
        auth._attempts.clear()
        self.addCleanup(auth._attempts.clear)

    def test_correct_password(self):
        self.assertEqual(auth.try_login("1.2.3.4", "right-password"), (True, 0.0))

    def test_wrong_password(self):
        self.assertEqual(auth.try_login("1.2.3.4", "wrong"), (False, 0.0))

    def test_locked_out_address_is_not_evaluated(self):
        for _ in range(auth._MAX_ATTEMPTS):
            auth.try_login("1.2.3.4", "wrong", now=1000.0)
        with mock.patch.object(auth, "_matches", wraps=auth._matches) as m:
            ok, wait = auth.try_login("1.2.3.4", "right-password", now=1000.0)
        self.assertFalse(ok)
        self.assertGreater(wait, 0)
        m.assert_not_called()

    def test_concurrent_wrong_attempts_evaluate_at_most_max_attempts(self):
        # Issue #95: before, locked_out() and check_password() took the lock
        # separately, so parallel requests all passed the check before any
        # failure was recorded. The barrier lines every thread up to call
        # try_login() at once.
        n = 20
        barrier = threading.Barrier(n)
        evaluated = []
        real = auth._matches

        def counting(given):
            evaluated.append(given)
            return real(given)

        def attempt():
            barrier.wait()
            auth.try_login("1.2.3.4", "wrong", now=1000.0)

        with mock.patch.object(auth, "_matches", side_effect=counting):
            threads = [threading.Thread(target=attempt) for _ in range(n)]
            for t in threads:
                t.start()
            for t in threads:
                t.join()
        self.assertLessEqual(len(evaluated), auth._MAX_ATTEMPTS)
        self.assertGreater(auth.locked_out("1.2.3.4", now=1000.0), 0)

    def test_attempts_table_is_bounded(self):
        for i in range(auth._MAX_ADDRS + 50):
            auth.try_login(f"10.0.{i // 256}.{i % 256}", "wrong", now=1000.0 + i)
        self.assertLessEqual(len(auth._attempts), auth._MAX_ADDRS)

    def test_full_table_evicts_the_oldest_address_first(self):
        for i in range(auth._MAX_ADDRS):
            auth.try_login(f"addr{i}", "wrong", now=1000.0 + i * 0.001)
        auth.try_login("newcomer", "wrong", now=1002.0)
        self.assertNotIn("addr0", auth._attempts)
        self.assertIn("addr1", auth._attempts)
        self.assertIn("newcomer", auth._attempts)

    def test_full_table_drops_expired_entries_before_evicting_live_ones(self):
        for i in range(auth._MAX_ADDRS - 1):
            auth.try_login(f"old{i}", "wrong", now=1000.0)
        auth.try_login("live", "wrong", now=1000.0 + auth._LOCKOUT_S)
        later = 1000.0 + auth._LOCKOUT_S + 1
        auth.try_login("newcomer", "wrong", now=later)
        self.assertIn("live", auth._attempts)
        self.assertIn("newcomer", auth._attempts)
        self.assertEqual(len(auth._attempts), 2)


class CheckPasswordTests(unittest.TestCase):
    def setUp(self):
        self._patch = mock.patch.dict("os.environ", {"CS370_DASHBOARD_PASSWORD": "right-password"},
                                       clear=True)
        self._patch.start()
        self.addCleanup(self._patch.stop)
        auth._attempts.clear()

    def test_correct_password_passes(self):
        self.assertTrue(auth.check_password("1.2.3.4", "right-password"))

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
        self.assertTrue(auth.check_password("1.2.3.4", "right-password"))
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
        self._patch = mock.patch.dict("os.environ", {"CS370_DASHBOARD_PASSWORD": "pâsswörd-pâsswörd"},
                                       clear=True)
        self._patch.start()
        self.addCleanup(self._patch.stop)
        auth._attempts.clear()

    def test_non_ascii_configured_password_can_be_matched(self):
        self.assertTrue(auth.check_password("1.2.3.4", "pâsswörd-pâsswörd"))

    def test_wrong_ascii_attempt_against_non_ascii_password_fails_cleanly(self):
        self.assertFalse(auth.check_password("1.2.3.4", "wrong"))


class WritePasswordTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.env_file = os.path.join(self._tmp.name, "dashboard.env")

    def _write(self, text):
        with open(self.env_file, "w") as f:
            f.write(text)

    def _read(self):
        with open(self.env_file) as f:
            return f.read()

    def test_rewrites_the_password_line_and_keeps_the_rest(self):
        self._write("CS370_DASHBOARD_PASSWORD=old\nCS370_DASHBOARD_SECRET=abc\n")
        auth.write_password(self.env_file, "new-password")
        self.assertEqual(self._read(), "CS370_DASHBOARD_PASSWORD=new-password\n"
                                        "CS370_DASHBOARD_SECRET=abc\n")

    def test_a_duplicate_password_line_collapses_to_one(self):
        self._write("CS370_DASHBOARD_PASSWORD=old\nCS370_DASHBOARD_PASSWORD=also-old\n")
        auth.write_password(self.env_file, "new-password")
        self.assertEqual(self._read(), "CS370_DASHBOARD_PASSWORD=new-password\n")

    def test_a_missing_password_line_is_appended(self):
        self._write("CS370_DASHBOARD_SECRET=abc\n")
        auth.write_password(self.env_file, "new-password")
        self.assertEqual(self._read(), "CS370_DASHBOARD_SECRET=abc\n"
                                        "CS370_DASHBOARD_PASSWORD=new-password\n")

    def test_a_missing_file_raises_oserror(self):
        with self.assertRaises(OSError):
            auth.write_password(os.path.join(self._tmp.name, "no-such-file"), "new-password")

    def test_a_directory_fsync_failure_does_not_raise_or_undo_the_rename(self):
        # Regression for the bug where a failure here (after the rename
        # already landed the new password on disk) made write_password
        # raise, so the caller reported the change as failed and left the
        # running server on the old password -- while the file on disk
        # already held the new one.
        self._write("CS370_DASHBOARD_PASSWORD=old\n")
        real_open = os.open

        def flaky_open(path, *a, **kw):
            if path == self._tmp.name:
                raise OSError("simulated directory open failure")
            return real_open(path, *a, **kw)

        with mock.patch("os.open", side_effect=flaky_open), mock.patch("sys.stderr"):
            auth.write_password(self.env_file, "new-password")  # must not raise
        self.assertEqual(self._read(), "CS370_DASHBOARD_PASSWORD=new-password\n")


if __name__ == "__main__":
    unittest.main()
