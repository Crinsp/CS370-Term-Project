"""dashboard/prediction.py (analysis.json reader), dashboard/charts.py (the
24-hour SVG charts) and the prediction widget on / (docs/design/10-analysis.md)."""
import json
import os
import re
import tempfile
import time
import unittest
from unittest import mock

from dashboard import charts, prediction
from tests.test_dashboard_server import MIN_OK, DashboardCase

T0 = 1765000800


def sample(**over) -> dict:
    """An analysis.json body shaped like src/analysis/main.c writes it."""
    hours = []
    for h in range(24):
        hours.append({"start": T0 + h * 3600, "day": 7 <= h < 18, "fake": False,
                      "rh": 60.0 - (h % 4), "temp": 25.0, "lux": 300.0 if 7 <= h < 18 else 2.0,
                      "rh_rec": 58.0 - (h % 4), "temp_rec_min": 23.9, "temp_rec_max": 26.1})
    d = {
        "generated_at": T0, "available": True, "profile": "koba", "fake": False,
        "advice": "ok", "rh_min": 50.0, "rh_max": 70.0,
        "recommended_rh_after_mist": 56.8, "recommended_rh_avg": 54.4,
        "suggested_interval_min": None, "interval_min": 240.0, "interval_source": "profile",
        "threshold_trigger_every_min": 300.0, "rh_now": 57.0, "predicted_low_rh": 55.0,
        "horizon_min": 100, "next_mist_known": True, "minutes_to_below_min": 350,
        "drying_rate_day_per_h": -1.2, "drying_rate_night_per_h": None,
        "dry_downs_day": 5, "dry_downs_night": 0, "mists_detected": 6,
        "last_mist_at": T0 + 3600, "median_mist_rise": 6.0, "median_mist_peak": 66.0,
        "lamp_schedule": True, "hours": hours, "advisory_only": True,
    }
    d.update(over)
    return d


class ReaderTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.path = os.path.join(self._tmp.name, "analysis.json")

    def write(self, body, age_s=0.0):
        with open(self.path, "w") as f:
            f.write(body if isinstance(body, str) else json.dumps(body))
        t = time.time() - age_s
        os.utime(self.path, (t, t))

    def test_valid_file(self):
        self.write(sample())
        p = prediction.read_prediction(self.path)
        self.assertTrue(p["ok"] and p["available"])
        self.assertEqual(p["advice"], "ok")
        self.assertEqual(len(p["hours"]), 24)
        self.assertIsNone(p["suggested_interval_min"])  # null stays None, never 0

    def test_missing_file_says_so(self):
        p = prediction.read_prediction(self.path)
        self.assertFalse(p["ok"])
        self.assertIn("has not run", p["reason"])

    def test_stale_file_is_not_shown_as_current(self):
        self.write(sample(), age_s=prediction.MAX_FILE_AGE_S + 60)
        p = prediction.read_prediction(self.path)
        self.assertFalse(p["ok"])
        self.assertIn("may be down", p["reason"])

    def test_bad_json_and_bad_shapes_are_rejected(self):
        for body in ("{not json", json.dumps([1, 2]), json.dumps(sample(advice="maybe")),
                     json.dumps(sample(hours=[])), json.dumps(sample(rh_now="57")),
                     json.dumps(sample(horizon_min=1.5)), json.dumps(sample(fake=None))):
            with self.subTest(body=body[:40]):
                self.write(body)
                p = prediction.read_prediction(self.path)
                self.assertFalse(p["ok"])
                self.assertIn("unexpected shape", p["reason"])

    def test_unavailable_passes_the_reason_through(self):
        self.write({"generated_at": T0, "available": False, "reason": "No active profile is set.",
                    "advisory_only": True})
        p = prediction.read_prediction(self.path)
        self.assertTrue(p["ok"])
        self.assertFalse(p["available"])
        self.assertEqual(p["reason"], "No active profile is set.")


class ChartTests(unittest.TestCase):
    def test_draws_measured_recommended_and_current(self):
        svg = str(charts.chart(sample()["hours"], "rh", 57.0, "%"))
        self.assertTrue(svg.startswith("<svg"))
        self.assertEqual(svg.count("<polyline"), 2)  # measured + recommended
        self.assertIn('stroke-dasharray="4 3"', svg)  # the recommendation is dashed
        self.assertIn(charts.COLOR_NOW, svg)
        self.assertIn("57.0%", svg)

    def test_a_gap_is_drawn_as_a_gap(self):
        hours = sample()["hours"]
        for h in hours[10:12]:
            h["rh"] = None
        svg = str(charts.chart(hours, "rh", None, "%"))
        measured = [m for m in re.findall(r'<polyline[^>]*>', svg) if "dasharray" not in m]
        self.assertEqual(len(measured), 2)  # broken in two, not bridged

    def test_no_current_value_means_no_marker(self):
        svg = str(charts.chart(sample()["hours"], "temp", None, "°C"))
        self.assertNotIn(charts.COLOR_NOW, svg)
        self.assertIn(charts.COLOR_BAND, svg)  # the target band

    def test_lamp_hours_shaded_for_light(self):
        svg = str(charts.chart(sample()["hours"], "lux", 300.0, " lx"))
        self.assertEqual(svg.count(charts.COLOR_LAMP), 11)  # hours 7..17

    def test_no_data_at_all(self):
        hours = sample()["hours"]
        for h in hours:
            h["rh"] = h["rh_rec"] = None
        svg = str(charts.chart(hours, "rh", None, "%"))
        self.assertIn("No data in the last 24 hours", svg)
        self.assertNotIn("<polyline", svg)

    def test_fake_hours_are_marked(self):
        hours = sample()["hours"]
        hours[5]["fake"] = True
        self.assertTrue(charts.any_fake(hours, "rh"))
        self.assertIn(charts.COLOR_FAKE, str(charts.chart(hours, "rh", None, "%")))
        hours[5]["rh"] = None  # a FAKE flag on an hour with no value is not shown
        self.assertFalse(charts.any_fake(hours, "rh"))

    def test_no_lamp_schedule_means_no_shading(self):
        # Without lamp hours the C side marks every hour "day"; that must
        # not be drawn as 24 hours of "lamp scheduled on".
        svg = str(charts.chart(sample()["hours"], "lux", None, " lx", lamp_schedule=False))
        self.assertNotIn(charts.COLOR_LAMP, svg)

    def test_zero_is_a_reading(self):
        svg = str(charts.chart(sample()["hours"], "lux", 0.0, " lx"))
        self.assertIn(charts.COLOR_NOW, svg)

    def test_unit_is_escaped(self):
        svg = str(charts.chart(sample()["hours"], "rh", 57.0, "<b>"))
        self.assertIn("&lt;b&gt;", svg)
        self.assertNotIn("<b>", svg)


class IndexWidgetTests(DashboardCase):
    def setUp(self):
        super().setUp()
        self._run = tempfile.TemporaryDirectory()
        self.addCleanup(self._run.cleanup)
        p = mock.patch.dict(os.environ, {"CS370_RUN_DIR": self._run.name}, clear=False)
        p.start()
        self.addCleanup(p.stop)
        self.login()
        self.client.post("/profiles", data={"name": "gecko1", "text": MIN_OK,
                                            "csrf_token": self.csrf()})
        self.client.post("/profiles/gecko1/activate", data={"csrf_token": self.csrf()})

    def write(self, name, body):
        with open(os.path.join(self._run.name, name), "w") as f:
            json.dump(body, f)

    def write_status(self):
        self.write("status.json", {"generated_at": time.time(), "sources": {
            "dht": {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
                    "value": {"temp_c": 25.0, "rh": 57.0}},
            "light": {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                      "value": {"lux": 300.0}}}})

    def widget(self, resp) -> str:
        html = resp.data.decode()
        start = html.index('<div class="card card-predict">')
        return html[start:html.index("</div>\n\n", start)]

    def test_shows_recommendation_labeled_as_prediction(self):
        self.write_status()
        self.write("analysis.json", sample())
        w = self.widget(self.client.get("/"))
        self.assertIn("PREDICTION", w)
        self.assertIn("54%", w)  # recommended average
        self.assertIn("57%", w)  # after each mist (56.8 rounded)
        self.assertIn("Keep the current routine", w)
        self.assertNotIn("FAKE", w)

    def test_fake_is_labeled(self):
        self.write_status()
        self.write("analysis.json", sample(fake=True))
        self.assertIn("FAKE", self.widget(self.client.get("/")))

    def test_mist_more_often_and_raise_peak_wording(self):
        self.write_status()
        self.write("analysis.json", sample(advice="mist_more_often", suggested_interval_min=180.0,
                                           recommended_rh_after_mist=70.0))
        self.assertIn("every\n      180 minutes", self.widget(self.client.get("/")))
        self.write("analysis.json", sample(advice="raise_peak", median_mist_peak=54.0))
        self.assertIn("A longer mist", self.widget(self.client.get("/")))

    def test_ok_without_a_measured_peak_does_not_crash(self):
        # Review of #128: advice "ok" with median_mist_peak null used to
        # format None and take the whole status page down with a 500.
        self.write_status()
        self.write("analysis.json", sample(median_mist_peak=None, mists_detected=0))
        resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)
        self.assertIn("No mists were detected", self.widget(resp))

    def test_aim_advice_wording(self):
        self.write_status()
        self.write("analysis.json", sample(advice="aim", median_mist_peak=None, mists_detected=0))
        w = self.widget(self.client.get("/"))
        self.assertIn("Aim for about 57%", w)
        self.assertNotIn("already reach", w)

    def test_live_zero_lux_is_shown_as_now(self):
        self.write("status.json", {"generated_at": time.time(), "sources": {
            "dht": {"state": "live", "suspect": False, "fake": False, "age_s": 1.0,
                    "value": {"temp_c": 25.0, "rh": 57.0}},
            "light": {"state": "live", "suspect": False, "fake": False, "age_s": 0.5,
                      "value": {"lux": 0.0}}}})
        self.write("analysis.json", sample())
        html = self.client.get("/").data.decode()
        self.assertEqual(html.count(charts.COLOR_NOW), 3)
        self.assertNotIn("no live reading", html)

    def test_below_minimum_uses_the_band_for_now(self):
        self.write_status()
        self.write("analysis.json", sample(rh_min_now=45.0, minutes_to_below_min=0))
        self.assertIn("Already below 45%", self.widget(self.client.get("/")))

    def test_insufficient_data_says_so_without_numbers(self):
        self.write_status()
        self.write("analysis.json", sample(advice="insufficient_data", recommended_rh_avg=None,
                                           recommended_rh_after_mist=None))
        w = self.widget(self.client.get("/"))
        self.assertIn("Not enough history", w)
        self.assertNotIn("predict-value", w)

    def test_missing_analysis_is_plainly_unavailable(self):
        self.write_status()
        resp = self.client.get("/")
        self.assertEqual(resp.status_code, 200)
        self.assertIn("Unavailable: the analysis has not run yet", self.widget(resp))

    def test_charts_render_in_each_card_with_live_marker(self):
        self.write_status()
        self.write("analysis.json", sample())
        html = self.client.get("/").data.decode()
        self.assertEqual(html.count('<svg class="spark"'), 3)
        self.assertEqual(html.count(charts.COLOR_NOW), 3)

    def test_charts_still_shown_when_live_status_is_down(self):
        self.write("analysis.json", sample())  # no status.json
        html = self.client.get("/").data.decode()
        self.assertIn("Live status unavailable", html)
        self.assertEqual(html.count('<svg class="spark"'), 3)
        self.assertNotIn(charts.COLOR_NOW, html)  # no current value claimed


if __name__ == "__main__":
    unittest.main()
