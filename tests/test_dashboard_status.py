import json
import os
import tempfile
import time
import unittest
from unittest import mock

from dashboard import status as st


def good_status(now):
    return {
        "generated_at": now,
        "sources": {
            "dht": {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
                    "value": {"temp_c": 24.1, "rh": 55.0}},
            "light": {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                      "value": {"lux": 120.0}},
        },
    }


class RunDirTests(unittest.TestCase):
    def test_cs370_run_dir_wins(self):
        with mock.patch.dict(os.environ, {"CS370_RUN_DIR": "/a/b", "XDG_RUNTIME_DIR": "/x"}):
            self.assertEqual(st.run_dir(), "/a/b")

    def test_falls_back_to_xdg(self):
        with mock.patch.dict(os.environ, {"XDG_RUNTIME_DIR": "/x"}, clear=True):
            self.assertEqual(st.run_dir(), "/x/cs370")

    def test_none_when_neither_set(self):
        with mock.patch.dict(os.environ, {}, clear=True):
            self.assertIsNone(st.run_dir())


class ReadStatusTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.path = os.path.join(self._tmp.name, "status.json")

    def write(self, obj):
        with open(self.path, "w") as f:
            json.dump(obj, f)

    def test_missing_file_is_unavailable_not_an_error(self):
        result = st.read_status(path=self.path)
        self.assertFalse(result["ok"])
        self.assertIn("not found", result["reason"])

    def test_fresh_well_formed_file_is_ok(self):
        now = time.time()
        self.write(good_status(now))
        result = st.read_status(path=self.path, now=now)
        self.assertTrue(result["ok"])
        self.assertEqual(result["sources"]["dht"]["value"]["rh"], 55.0)

    def test_stale_mtime_is_unavailable_even_with_good_json(self):
        now = time.time()
        self.write(good_status(now))
        result = st.read_status(path=self.path, now=now + st.MAX_FILE_AGE_S + 1)
        self.assertFalse(result["ok"])
        self.assertIn("old", result["reason"])

    def test_malformed_json_is_unavailable(self):
        with open(self.path, "w") as f:
            f.write("not json{")
        result = st.read_status(path=self.path, now=time.time())
        self.assertFalse(result["ok"])

    def test_wrong_shape_is_unavailable_not_half_trusted(self):
        now = time.time()
        bad = good_status(now)
        del bad["sources"]["dht"]["state"]
        self.write(bad)
        result = st.read_status(path=self.path, now=now)
        self.assertFalse(result["ok"])
        self.assertIn("unexpected shape", result["reason"])

    def test_dead_sensor_state_is_passed_through_not_hidden(self):
        now = time.time()
        body = good_status(now)
        body["sources"]["dht"] = {"state": "dead", "suspect": False, "fake": False,
                                   "age_s": None, "value": {"temp_c": None, "rh": None}}
        self.write(body)
        result = st.read_status(path=self.path, now=now)
        self.assertTrue(result["ok"])
        self.assertEqual(result["sources"]["dht"]["state"], "dead")

    def test_live_claim_past_the_sources_own_period_is_downgraded_to_stale(self):
        now = time.time()
        body = good_status(now)
        body["sources"]["dht"]["age_s"] = st.MAX_LIVE_AGE_S["dht"] + 1
        self.write(body)
        result = st.read_status(path=self.path, now=now)
        self.assertTrue(result["ok"])
        self.assertEqual(result["sources"]["dht"]["state"], "stale")
        # light is still within its own (shorter) period, untouched
        self.assertEqual(result["sources"]["light"]["state"], "live")

    def test_live_claim_with_no_age_at_all_is_downgraded_to_stale(self):
        now = time.time()
        body = good_status(now)
        body["sources"]["light"]["age_s"] = None
        self.write(body)
        result = st.read_status(path=self.path, now=now)
        self.assertTrue(result["ok"])
        self.assertEqual(result["sources"]["light"]["state"], "stale")


if __name__ == "__main__":
    unittest.main()
