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

    # advise() cannot tell "no active profile" apart from "the active
    # profile could not be read" -- both arrive as None. The caller
    # (dashboard/server.py, issue #118) is what tells those two apart for
    # the exact wording shown; this module only needs the one branch
    # test_no_active_profile_is_unavailable above already covers.

    def test_status_unavailable_is_unavailable(self):
        result = advisory.advise(profile(), status(ok=False, reason="the hub may be down"))
        self.assertFalse(result["available"])
        self.assertEqual(result["reason"], "the hub may be down")

    def test_status_unavailable_with_no_reason_uses_the_fallback_text(self):
        result = advisory.advise(profile(), {"ok": False})
        self.assertFalse(result["available"])
        self.assertEqual(result["reason"], "Live status unavailable.")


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

    def test_value_exactly_at_min_is_within_range(self):
        dht = {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
               "value": {"temp_c": 26.0, "rh": 55.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["rh_verdict"], "within_range")

    def test_value_exactly_at_max_is_within_range(self):
        dht = {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
               "value": {"temp_c": 26.0, "rh": 65.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["rh_verdict"], "within_range")

    def test_fake_dht_reading_is_labeled_fake(self):
        dht = {"state": "live", "suspect": False, "fake": True, "age_s": 1.0,
               "value": {"temp_c": 26.0, "rh": 60.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["rh_verdict"], "within_range")
        self.assertTrue(result["rh_fake"])
        self.assertTrue(result["temp_fake"])

    def test_dead_dht_is_not_labeled_fake_since_nothing_is_shown(self):
        dht = {"state": "dead", "suspect": False, "fake": True, "age_s": None,
               "value": {"temp_c": None, "rh": None}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertFalse(result["rh_fake"])
        self.assertFalse(result["temp_fake"])

    def test_stale_fake_dht_is_not_labeled_fake_since_nothing_is_shown(self):
        dht = {"state": "stale", "suspect": False, "fake": True, "age_s": 30.0,
               "value": {"temp_c": 26.0, "rh": 60.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertFalse(result["rh_fake"])
        self.assertFalse(result["temp_fake"])

    def test_suspect_fake_dht_is_not_labeled_fake_since_nothing_is_shown(self):
        dht = {"state": "live", "suspect": True, "fake": True, "age_s": 1.0,
               "value": {"temp_c": 26.0, "rh": 60.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertFalse(result["rh_fake"])
        self.assertFalse(result["temp_fake"])

    def test_fake_dht_with_nan_rh_labels_only_the_value_actually_shown(self):
        dht = {"state": "live", "suspect": False, "fake": True, "age_s": 1.0,
               "value": {"temp_c": 26.0, "rh": float("nan")}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertIsNone(result["rh_value"])
        self.assertFalse(result["rh_fake"])
        self.assertEqual(result["temp_value"], 26.0)
        self.assertTrue(result["temp_fake"])

    def test_dht_state_and_suspect_are_passed_through_when_dead(self):
        dht = {"state": "dead", "suspect": False, "fake": False, "age_s": None,
               "value": {"temp_c": None, "rh": None}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["dht_state"], "dead")
        self.assertFalse(result["dht_suspect"])

    def test_dht_suspect_is_passed_through_when_true(self):
        dht = {"state": "live", "suspect": True, "fake": False, "age_s": 1.0,
               "value": {"temp_c": 26.0, "rh": 60.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["dht_state"], "live")
        self.assertTrue(result["dht_suspect"])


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

    def test_lux_exactly_at_threshold_gives_a_note(self):
        light = {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                 "value": {"lux": advisory.BRIGHT_LUX_THRESHOLD}}
        result = advisory.advise(profile(sunlight="direct"), status(light=light))
        self.assertIsNotNone(result["risk_note"])

    def test_fake_light_reading_labels_the_note_fake(self):
        light = {"state": "live", "suspect": False, "fake": True, "age_s": 0.5,
                 "value": {"lux": 5000.0}}
        result = advisory.advise(profile(sunlight="direct"), status(light=light))
        self.assertIsNotNone(result["risk_note"])
        self.assertTrue(result["light_fake"])

    def test_no_note_means_light_fake_is_false(self):
        result = advisory.advise(profile(sunlight="none"), status())
        self.assertFalse(result["light_fake"])


class TargetRangeTests(unittest.TestCase):
    def test_min_greater_than_max_is_unknown_not_a_guess(self):
        fields = profile(target_rh_min="70", target_rh_max="50")
        result = advisory.advise(fields, status())
        self.assertIsNone(result["target_rh"])
        self.assertEqual(result["rh_verdict"], "unknown")

    def test_nan_target_is_unknown(self):
        fields = profile(target_rh_min="nan", target_rh_max="65")
        result = advisory.advise(fields, status())
        self.assertIsNone(result["target_rh"])
        self.assertEqual(result["rh_verdict"], "unknown")

    def test_missing_target_key_is_unknown_not_a_crash(self):
        fields = profile()
        del fields["target_rh_min"]
        result = advisory.advise(fields, status())
        self.assertIsNone(result["target_rh"])
        self.assertEqual(result["rh_verdict"], "unknown")

    def test_none_target_value_is_unknown_not_a_crash(self):
        fields = profile(target_rh_min=None)
        result = advisory.advise(fields, status())
        self.assertIsNone(result["target_rh"])
        self.assertEqual(result["rh_verdict"], "unknown")


class DefensiveInputTests(unittest.TestCase):
    """status.json's own shape should already be guaranteed by
    dashboard/status.py's validation before advise() ever sees it, but
    advise() takes an arbitrary dict per its docstring and must not crash
    or, worse, mislabel garbage as a trustworthy reading."""

    def test_nan_rh_is_unknown_not_within_range(self):
        dht = {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
               "value": {"temp_c": 26.0, "rh": float("nan")}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertIsNone(result["rh_value"])

    def test_non_numeric_rh_is_unknown_not_a_crash(self):
        dht = {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
               "value": {"temp_c": 26.0, "rh": "garbage"}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertIsNone(result["rh_value"])

    def test_nan_temp_c_is_unknown_not_within_range(self):
        dht = {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
               "value": {"temp_c": float("nan"), "rh": 60.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["temp_verdict"], "unknown")
        self.assertIsNone(result["temp_value"])

    def test_non_numeric_temp_c_is_unknown_not_a_crash(self):
        dht = {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
               "value": {"temp_c": "garbage", "rh": 60.0}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["temp_verdict"], "unknown")
        self.assertIsNone(result["temp_value"])

    def test_bool_rh_is_unknown_not_treated_as_zero_or_one(self):
        dht = {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
               "value": {"temp_c": 26.0, "rh": True}}
        result = advisory.advise(profile(), status(dht=dht))
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertIsNone(result["rh_value"])

    def test_nan_lux_gives_no_note(self):
        light = {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                 "value": {"lux": float("nan")}}
        result = advisory.advise(profile(sunlight="direct"), status(light=light))
        self.assertIsNone(result["risk_note"])

    def test_non_numeric_lux_gives_no_note_not_a_crash(self):
        light = {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                 "value": {"lux": "garbage"}}
        result = advisory.advise(profile(sunlight="direct"), status(light=light))
        self.assertIsNone(result["risk_note"])

    def test_missing_sources_key_does_not_crash(self):
        result = advisory.advise(profile(), {"ok": True, "generated_at": 1000})
        self.assertTrue(result["available"])
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertIsNone(result["risk_note"])

    def test_missing_dht_and_light_keys_do_not_crash(self):
        result = advisory.advise(profile(), {"ok": True, "generated_at": 1000, "sources": {}})
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertIsNone(result["risk_note"])

    def test_value_not_a_dict_does_not_crash(self):
        dht = {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
               "value": "garbage"}
        light = {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                 "value": "garbage"}
        result = advisory.advise(profile(), status(dht=dht, light=light))
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertIsNone(result["rh_value"])
        self.assertIsNone(result["risk_note"])

    def test_sources_not_a_dict_does_not_crash(self):
        result = advisory.advise(profile(), {"ok": True, "generated_at": 1000, "sources": "garbage"})
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertIsNone(result["risk_note"])

    def test_dht_not_a_dict_does_not_crash(self):
        result = advisory.advise(profile(),
                                  {"ok": True, "generated_at": 1000,
                                   "sources": {"dht": ["garbage"], "light": {}}})
        self.assertEqual(result["rh_verdict"], "unknown")
        self.assertIsNone(result["rh_value"])

    def test_light_not_a_dict_does_not_crash(self):
        result = advisory.advise(profile(sunlight="direct"),
                                  {"ok": True, "generated_at": 1000,
                                   "sources": {"dht": {}, "light": "garbage"}})
        self.assertIsNone(result["risk_note"])

    def test_status_with_no_ok_key_is_unavailable_not_a_crash(self):
        result = advisory.advise(profile(), {})
        self.assertFalse(result["available"])
        self.assertEqual(result["reason"], "Live status unavailable.")

    def test_status_with_falsy_non_bool_ok_is_unavailable(self):
        result = advisory.advise(profile(), {"ok": 0})
        self.assertFalse(result["available"])


if __name__ == "__main__":
    unittest.main()
