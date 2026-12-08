import unittest

from dashboard import advisory


def profile(**overrides):
    fields = {
        "target_rh_min": "55",
        "target_rh_max": "65",
        "target_temp_min": "24",
        "target_temp_max": "28",
        "sunlight": "direct",
    }
    fields.update(overrides)
    return fields


def status(dht=None, light=None, ok=True, reason=None):
    if not ok:
        return {"ok": False, "reason": reason or "status.json not found"}
    return {
        "ok": True,
        "generated_at": 1000,
        "sources": {
            "dht": dht or {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
                           "value": {"temp_c": 26.0, "rh": 60.0}},
            "light": light or {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                               "value": {"lux": 10.0}},
        },
    }


class AdviseAvailabilityTests(unittest.TestCase):
    def test_no_active_profile_is_unavailable(self):
        result = advisory.advise(None, status())
        self.assertFalse(result["available"])
        self.assertIn("No active profile", result["reason"])

    def test_unreadable_profile_is_unavailable_same_as_none(self):
        # advise() cannot tell "no active profile" apart from "the active
        # profile could not be read" -- both arrive as None. The caller
        # (dashboard/server.py, issue #118) is what tells those two apart
        # for the exact wording shown; this module only needs one branch.
        result = advisory.advise(None, status())
        self.assertFalse(result["available"])

    def test_status_unavailable_is_unavailable(self):
        result = advisory.advise(profile(), status(ok=False, reason="the hub may be down"))
        self.assertFalse(result["available"])
        self.assertEqual(result["reason"], "the hub may be down")


class AdviseVerdictTests(unittest.TestCase):
    def test_within_range(self):
        result = advisory.advise(profile(), status())
        self.assertTrue(result["available"])
        self.assertEqual(result["rh_verdict"], "within_range")
        self.assertEqual(result["temp_verdict"], "within_range")
        self.assertEqual(result["target_rh"], (55.0, 65.0))
        self.assertEqual(result["rh_value"], 60.0)

    def test_too_low(self):
        dht = {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
               "value": {"temp_c": 20.0, "rh": 40.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["rh_verdict"], "too_low")
        self.assertEqual(result["temp_verdict"], "too_low")

    def test_too_high(self):
        dht = {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
               "value": {"temp_c": 32.0, "rh": 80.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["rh_verdict"], "too_high")
        self.assertEqual(result["temp_verdict"], "too_high")

    def test_dht_dead_is_unknown_not_a_guess(self):
        dht = {"state": "dead", "suspect": False, "fake": False, "age_s": None,
               "value": {"temp_c": None, "rh": None}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertTrue(result["available"])  # the target range still shows
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertEqual(result["temp_verdict"], "unknown")
        self.assertIsNone(result["rh_value"])
        self.assertEqual(result["target_rh"], (55.0, 65.0))

    def test_dht_stale_is_unknown(self):
        dht = {"state": "stale", "suspect": False, "fake": False, "age_s": 30.0,
               "value": {"temp_c": 26.0, "rh": 60.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertIsNone(result["rh_value"])

    def test_dht_suspect_is_unknown_even_though_live(self):
        dht = {"state": "live", "suspect": True, "fake": False, "age_s": 1.0,
               "value": {"temp_c": 26.0, "rh": 60.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertIsNone(result["temp_value"])


class RiskNoteTests(unittest.TestCase):
    def test_bright_light_with_direct_sunlight_profile_gives_a_note(self):
        light = {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                 "value": {"lux": 5000.0}}
        result = advisory.advise(profile(sunlight="direct"), status(light=light))
        self.assertIsNotNone(result["risk_note"])

    def test_bright_light_with_indirect_sunlight_profile_gives_a_note(self):
        light = {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                 "value": {"lux": 5000.0}}
        result = advisory.advise(profile(sunlight="indirect"), status(light=light))
        self.assertIsNotNone(result["risk_note"])

    def test_dim_light_gives_no_note(self):
        light = {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                 "value": {"lux": 10.0}}
        result = advisory.advise(profile(sunlight="direct"), status(light=light))
        self.assertIsNone(result["risk_note"])

    def test_sunlight_none_gives_no_note_regardless_of_brightness(self):
        light = {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                 "value": {"lux": 50000.0}}
        result = advisory.advise(profile(sunlight="none"), status(light=light))
        self.assertIsNone(result["risk_note"])

    def test_sunlight_unset_gives_no_note(self):
        light = {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                 "value": {"lux": 50000.0}}
        fields = profile()
        del fields["sunlight"]
        result = advisory.advise(fields, status(light=light))
        self.assertIsNone(result["risk_note"])

    def test_dead_light_gives_no_note_even_if_last_known_value_was_bright(self):
        light = {"state": "dead", "suspect": False, "fake": False, "age_s": None,
                 "value": {"lux": None}}
        result = advisory.advise(profile(sunlight="direct"), status(light=light))
        self.assertIsNone(result["risk_note"])

    def test_suspect_light_gives_no_note(self):
        light = {"state": "live", "suspect": True, "fake": False, "age_s": 0.5,
                 "value": {"lux": 5000.0}}
        result = advisory.advise(profile(sunlight="direct"), status(light=light))
        self.assertIsNone(result["risk_note"])


if __name__ == "__main__":
    unittest.main()
