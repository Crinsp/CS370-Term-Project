import os
import subprocess
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools import profile as pf

REPO = Path(__file__).resolve().parent.parent

MIN_OK = (
    "format=1\nname=gecko1\nspecies_preset=custom\n"
    "target_rh_min=40\ntarget_rh_max=60\ntarget_temp_min=24\ntarget_temp_max=30\n"
)


def text_for(name, **extra):
    t = MIN_OK.replace("name=gecko1", f"name={name}")
    for k, v in extra.items():
        t += f"{k}={v}\n"
    return t


class ProfileCase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # The C validator is the authority, so these tests run the real one.
        subprocess.run(["make", "build/profilecheck"], cwd=REPO, check=True, capture_output=True)

    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.dir = os.path.join(self._tmp.name, "profiles")  # does not exist yet: save creates it

    def files(self):
        return sorted(os.listdir(self.dir)) if os.path.isdir(self.dir) else []


class SaveTests(ProfileCase):
    def test_save_writes_validated_text(self):
        path = pf.save(self.dir, "gecko1", MIN_OK)
        self.assertEqual(path, os.path.join(self.dir, "gecko1.profile"))
        self.assertEqual(Path(path).read_text(), MIN_OK)
        self.assertEqual(self.files(), ["gecko1.profile"])  # no temp file left behind
        self.assertEqual(os.stat(path).st_mode & 0o777, 0o644)

    def test_invalid_text_is_rejected_with_the_validators_message(self):
        with self.assertRaises(pf.ProfileError) as cm:
            pf.save(self.dir, "gecko1", text_for("gecko1", sunlight="blazing"))
        self.assertIn("line 8: sunlight must be", str(cm.exception))
        self.assertNotIn("profilecheck", str(cm.exception))
        self.assertEqual(self.files(), [])

    def test_invalid_save_leaves_the_old_profile_untouched(self):
        pf.save(self.dir, "gecko1", MIN_OK)
        with self.assertRaises(pf.ProfileError):
            pf.save(self.dir, "gecko1", MIN_OK.replace("target_rh_max=60", "target_rh_max=10"))
        self.assertEqual(Path(self.dir, "gecko1.profile").read_text(), MIN_OK)
        self.assertEqual(self.files(), ["gecko1.profile"])

    def test_failed_rename_leaves_old_profile_and_no_temp_file(self):
        pf.save(self.dir, "gecko1", MIN_OK)
        newer = MIN_OK.replace("target_rh_max=60", "target_rh_max=65")
        with mock.patch("tools.profile.os.rename", side_effect=OSError("disk gone")):
            with self.assertRaises(pf.ProfileError) as cm:
                pf.save(self.dir, "gecko1", newer)
        self.assertIn("disk gone", str(cm.exception))
        self.assertEqual(Path(self.dir, "gecko1.profile").read_text(), MIN_OK)
        self.assertEqual(self.files(), ["gecko1.profile"])

    def test_name_must_match_the_text_and_be_a_legal_name(self):
        with self.assertRaises(pf.ProfileError) as cm:
            pf.save(self.dir, "other", MIN_OK)
        self.assertIn("expected other", str(cm.exception))
        for bad in ("", "../x", "a/b", "a.b", "x" * 33, "a b", None):
            with self.assertRaises(pf.ProfileError, msg=repr(bad)):
                pf.save(self.dir, bad, MIN_OK)
        self.assertEqual(self.files(), [])
        self.assertFalse(os.path.exists(os.path.join(self._tmp.name, "x.profile")))

    def test_unencodable_and_oversized_text(self):
        with self.assertRaises(pf.ProfileError):
            pf.validate(MIN_OK + "notes=\ud800\n")
        with self.assertRaises(pf.ProfileError) as cm:
            pf.validate(MIN_OK + "#" * pf.MAX_BYTES)
        self.assertIn("larger than", str(cm.exception))

    def test_utf8_text_round_trips(self):
        text = text_for("gecko1", location_label="São Paulo", notes="🦎 ok")
        pf.save(self.dir, "gecko1", text)
        fields = pf.read(self.dir, "gecko1")
        self.assertEqual(fields["location_label"], "São Paulo")
        self.assertEqual(fields["notes"], "🦎 ok")

    def test_missing_validator_refuses_to_save(self):
        with mock.patch.dict(os.environ, {"CS370_PROFILECHECK": "/nonexistent/profilecheck"}):
            with self.assertRaises(pf.ProfileError) as cm:
                pf.save(self.dir, "gecko1", MIN_OK)
        self.assertIn("cannot run the profile validator", str(cm.exception))
        self.assertEqual(self.files(), [])


class NoPathsInErrorsTests(ProfileCase):
    """Issue #98: error text reaches the web GUI, so it must not carry
    absolute paths (the detail goes to stderr instead)."""

    def assertNoPath(self, msg):
        self.assertNotIn(self._tmp.name, msg)
        self.assertNotIn("/nonexistent", msg)
        self.assertNotIn(str(REPO), msg)

    def test_missing_validator_message_has_no_path(self):
        with mock.patch.dict(os.environ, {"CS370_PROFILECHECK": "/nonexistent/profilecheck"}):
            with mock.patch("sys.stderr"), self.assertRaises(pf.ProfileError) as cm:
                pf.save(self.dir, "gecko1", MIN_OK)
        self.assertNoPath(str(cm.exception))

    def test_unreadable_profile_message_has_no_path(self):
        pf.save(self.dir, "gecko1", MIN_OK)
        err = PermissionError(13, "Permission denied", os.path.join(self.dir, "gecko1.profile"))
        with mock.patch("builtins.open", side_effect=err), mock.patch("sys.stderr"):
            with self.assertRaises(pf.ProfileError) as cm:
                pf.read_text(self.dir, "gecko1")
        self.assertEqual(str(cm.exception), "cannot read gecko1: Permission denied")

    def test_unlistable_directory_message_has_no_path(self):
        err = PermissionError(13, "Permission denied", self.dir)
        with mock.patch("tools.profile.os.listdir", side_effect=err), mock.patch("sys.stderr"):
            with self.assertRaises(pf.ProfileError) as cm:
                pf.list_profiles(self.dir)
        self.assertNoPath(str(cm.exception))
        self.assertIn("Permission denied", str(cm.exception))

    def test_detail_is_logged_to_stderr(self):
        err = PermissionError(13, "Permission denied", self.dir)
        with mock.patch("tools.profile.os.listdir", side_effect=err), \
                mock.patch("sys.stderr") as stderr:
            with self.assertRaises(pf.ProfileError):
                pf.list_profiles(self.dir)
        logged = "".join(c.args[0] for c in stderr.write.call_args_list)
        self.assertIn(self.dir, logged)


class ReadListTests(ProfileCase):
    def test_list_sorted_and_ignores_other_files(self):
        self.assertEqual(pf.list_profiles(self.dir), [])  # no directory yet
        pf.save(self.dir, "b", text_for("b"))
        pf.save(self.dir, "a", text_for("a"))
        for junk in ("active", "notes.txt", "bad name.profile", ".hidden.tmp", "x.profile.bak"):
            Path(self.dir, junk).write_text("x")
        self.assertEqual(pf.list_profiles(self.dir), ["a", "b"])

    def test_read_returns_fields_and_skips_comments(self):
        pf.save(self.dir, "gecko1", "# my tank\n" + text_for("gecko1", sunlight="direct"))
        fields = pf.read(self.dir, "gecko1")
        self.assertEqual(fields["format"], "1")
        self.assertEqual(fields["target_rh_min"], "40")
        self.assertEqual(fields["sunlight"], "direct")
        self.assertNotIn("# my tank", fields)

    def test_read_reports_a_damaged_file(self):
        os.makedirs(self.dir)
        Path(self.dir, "gecko1.profile").write_text(MIN_OK + "colour=red\n")
        with self.assertRaises(pf.ProfileError) as cm:
            pf.read(self.dir, "gecko1")
        self.assertIn("unknown key", str(cm.exception))

    def test_read_missing_or_bad_name(self):
        with self.assertRaises(pf.ProfileError) as cm:
            pf.read(self.dir, "nothere")
        self.assertIn("no such profile", str(cm.exception))
        with self.assertRaises(pf.ProfileError):
            pf.read(self.dir, "../etc/passwd")


class ActiveTests(ProfileCase):
    def test_active_lifecycle(self):
        self.assertIsNone(pf.get_active(self.dir))
        with self.assertRaises(pf.ProfileError):
            pf.set_active(self.dir, "gecko1")  # nothing to point at
        pf.save(self.dir, "gecko1", MIN_OK)
        pf.save(self.dir, "b", text_for("b"))
        pf.set_active(self.dir, "gecko1")
        self.assertEqual(pf.get_active(self.dir), "gecko1")
        self.assertEqual(Path(self.dir, "active").read_text(), "gecko1\n")
        pf.set_active(self.dir, "b")
        self.assertEqual(pf.get_active(self.dir), "b")

    def test_garbage_active_file_means_none(self):
        os.makedirs(self.dir)
        Path(self.dir, "active").write_text("../etc\n")
        self.assertIsNone(pf.get_active(self.dir))
        Path(self.dir, "active").write_text("")
        self.assertIsNone(pf.get_active(self.dir))

    def test_delete_clears_the_active_pointer_only_if_it_pointed_there(self):
        pf.save(self.dir, "a", text_for("a"))
        pf.save(self.dir, "b", text_for("b"))
        pf.set_active(self.dir, "a")
        pf.delete(self.dir, "b")
        self.assertEqual(pf.get_active(self.dir), "a")
        self.assertEqual(pf.list_profiles(self.dir), ["a"])
        pf.delete(self.dir, "a")
        self.assertIsNone(pf.get_active(self.dir))
        self.assertEqual(self.files(), [])

    def test_delete_missing_and_bad_name(self):
        with self.assertRaises(pf.ProfileError):
            pf.delete(self.dir, "nothere")
        with self.assertRaises(pf.ProfileError):
            pf.delete(self.dir, "../x")


class DefaultsTests(unittest.TestCase):
    def test_default_dir_follows_data_dir(self):
        with mock.patch.dict(os.environ, {"CS370_DATA_DIR": "/data/x"}):
            self.assertEqual(pf.default_profiles_dir(), "/data/x/profiles")


if __name__ == "__main__":
    unittest.main()
