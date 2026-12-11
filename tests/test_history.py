import io
import os
import struct
import tempfile
import unittest
import zlib
from contextlib import redirect_stderr, redirect_stdout
from unittest import mock

from dashboard import api
from tools import history as h

T0 = 1767225600  # 2026-01-01 00:00:00 UTC


def pack_row(minute_s, metric=0, n_total=1, n_used=1, n_suspect=0, n_missing=0, n_fake=0,
             vmin=0.0, vmax=0.0, vmean=0.0, reserved0=0):
    body = struct.pack("<IBBHHHHHfff", minute_s, metric, reserved0, n_total, n_used, n_suspect,
                       n_missing, n_fake, vmin, vmax, vmean)
    return body + struct.pack("<I", zlib.crc32(body))


class RollupDirCase(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.data_dir = self._tmp.name
        self.rollup = os.path.join(self.data_dir, "rollup")
        os.mkdir(self.rollup)

    def write_day(self, name, *chunks):
        with open(os.path.join(self.rollup, name), "wb") as f:
            for c in chunks:
                f.write(c)


class DecodeRowTests(unittest.TestCase):
    def test_decode_good_row(self):
        r = h.decode_row(pack_row(T0, 1, 10, 8, 1, 1, 2, 20.0, 22.0, 21.0))
        self.assertEqual((r.minute_s, r.metric_name, r.n_total, r.n_used), (T0, "temp", 10, 8))
        self.assertEqual((r.n_suspect, r.n_missing, r.n_fake), (1, 1, 2))
        self.assertEqual((r.min, r.max, r.mean), (20.0, 22.0, 21.0))

    def test_rejects_bad_crc(self):
        data = bytearray(pack_row(T0))
        data[17] ^= 0xFF
        self.assertIsNone(h.decode_row(bytes(data)))

    def test_rejects_malformed_rows(self):
        self.assertIsNone(h.decode_row(pack_row(T0, metric=3)))
        self.assertIsNone(h.decode_row(pack_row(T0 + 1)))  # not minute aligned
        self.assertIsNone(h.decode_row(pack_row(T0, reserved0=1)))
        self.assertIsNone(h.decode_row(pack_row(T0, n_total=1, n_used=2)))
        self.assertIsNone(h.decode_row(pack_row(T0, n_total=1, n_fake=2)))
        self.assertIsNone(h.decode_row(pack_row(T0, vmean=float("nan"))))

    def test_wrong_length_raises(self):
        with self.assertRaises(ValueError):
            h.decode_row(b"\0" * 31)


class ReadRowsTests(RollupDirCase):
    def test_orders_dedupes_and_filters(self):
        self.write_day(
            "roll-20260101.cs370r",
            pack_row(T0 + 120, 0, vmean=50.0),
            pack_row(T0 + 60, 0, vmean=40.0),
            pack_row(T0 + 60, 1, vmean=21.0),
            pack_row(T0 + 120, 0, vmean=51.0),  # repeat after a crash: later copy wins
        )
        rows, problems = h.read_rows(self.rollup, T0, T0 + 86400)
        self.assertEqual(problems, [])
        self.assertEqual([(r.minute_s, r.metric) for r in rows], [(T0 + 60, 0), (T0 + 60, 1), (T0 + 120, 0)])
        self.assertEqual(rows[2].mean, 51.0)
        rows, _ = h.read_rows(self.rollup, T0, T0 + 86400, metric=h.METRIC_TEMP)
        self.assertEqual(len(rows), 1)
        rows, _ = h.read_rows(self.rollup, T0 + 120, T0 + 180)  # end exclusive, start inclusive
        self.assertEqual([r.minute_s for r in rows], [T0 + 120])

    def test_reports_bad_and_torn_rows(self):
        bad = bytearray(pack_row(T0 + 60))
        bad[0] ^= 1
        self.write_day("roll-20260101.cs370r", pack_row(T0), bytes(bad), b"xxxxx")
        rows, problems = h.read_rows(self.rollup, T0, T0 + 86400)
        self.assertEqual(len(rows), 1)
        self.assertEqual(len(problems), 2)
        self.assertTrue(any("bad row" in p for p in problems))
        self.assertTrue(any("5 trailing bytes" in p for p in problems))

    def test_skips_other_files_and_out_of_range_days(self):
        self.write_day("roll-20260101.cs370r", pack_row(T0))
        self.write_day("roll-20260105.cs370r", pack_row(T0 + 4 * 86400))
        self.write_day("cursor", b"1 0 32\n")
        self.write_day("roll-20260230.cs370r", b"junk")  # impossible date: not a day file
        rows, problems = h.read_rows(self.rollup, T0, T0 + 86400)
        self.assertEqual([r.minute_s for r in rows], [T0])
        self.assertEqual(problems, [])

    def test_missing_dir_raises(self):
        with self.assertRaises(FileNotFoundError):
            h.read_rows(os.path.join(self.data_dir, "nope"), T0, T0 + 60)


class HistoryTests(RollupDirCase):
    def test_downsample_weights_by_samples_and_sums_counts(self):
        self.write_day(
            "roll-20260101.cs370r",
            pack_row(T0, 0, n_total=3, n_used=1, n_suspect=1, n_missing=1, vmin=40, vmax=40, vmean=40),
            pack_row(T0 + 60, 0, n_total=3, n_used=3, vmin=50, vmax=60, vmean=55),
        )
        out = h.history(self.rollup, "rh", T0, T0 + 3600, 3600)
        self.assertEqual(len(out["points"]), 1)
        p = out["points"][0]
        self.assertEqual((p["t"], p["minutes"], p["n_total"], p["n_used"]), (T0, 2, 6, 4))
        self.assertEqual((p["n_suspect"], p["n_missing"]), (1, 1))
        self.assertEqual((p["min"], p["max"]), (40, 60))
        self.assertAlmostEqual(p["mean"], (40 * 1 + 55 * 3) / 4)
        self.assertEqual(out["unit"], "%RH")
        self.assertFalse(out["fake"])
        self.assertEqual(out["gaps"], [])

    def test_no_good_samples_is_none_not_zero(self):
        self.write_day("roll-20260101.cs370r", pack_row(T0, 2, n_total=2, n_used=0, n_missing=2))
        p = h.history(self.rollup, "lux", T0, T0 + 3600, 3600)["points"][0]
        self.assertIsNone(p["min"])
        self.assertIsNone(p["max"])
        self.assertIsNone(p["mean"])
        self.assertEqual(p["n_missing"], 2)

    def test_fake_is_labeled(self):
        self.write_day(
            "roll-20260101.cs370r",
            pack_row(T0, 0, n_total=2, n_used=2, n_fake=2, vmean=45),
            pack_row(T0 + 3600, 0, vmean=47),
        )
        out = h.history(self.rollup, "rh", T0, T0 + 7200, 3600)
        self.assertEqual([p["fake"] for p in out["points"]], [True, False])
        self.assertTrue(out["fake"])

    def test_gaps_are_reported_not_filled(self):
        self.write_day(
            "roll-20260101.cs370r",
            pack_row(T0, 0, vmean=45),
            pack_row(T0 + 4 * 3600, 0, vmean=46),
        )
        out = h.history(self.rollup, "rh", T0, T0 + 6 * 3600, 3600)
        self.assertEqual([p["t"] for p in out["points"]], [T0, T0 + 4 * 3600])
        self.assertEqual(out["gaps"], [{"from": T0 + 3600, "to": T0 + 4 * 3600},
                                       {"from": T0 + 5 * 3600, "to": T0 + 6 * 3600}])

    def test_empty_range_is_one_gap(self):
        out = h.history(self.rollup, "rh", T0, T0 + 7200, 3600)
        self.assertEqual(out["points"], [])
        self.assertEqual(out["gaps"], [{"from": T0, "to": T0 + 7200}])

    def test_unaligned_start_keeps_gap_inside_range(self):
        out = h.history(self.rollup, "rh", T0 + 600, T0 + 7200, 3600)
        self.assertEqual(out["gaps"], [{"from": T0 + 600, "to": T0 + 7200}])

    def test_bad_arguments(self):
        with self.assertRaises(ValueError):
            h.history(self.rollup, "humidity", T0, T0 + 60)
        with self.assertRaises(ValueError):
            h.history(self.rollup, "rh", T0, T0 + 60, 90)
        with self.assertRaises(ValueError):
            h.history(self.rollup, "rh", T0, T0)

    def test_problems_are_passed_through(self):
        self.write_day("roll-20260101.cs370r", pack_row(T0), b"zz")
        out = h.history(self.rollup, "rh", T0, T0 + 3600, 3600)
        self.assertEqual(len(out["problems"]), 1)


class CliTests(RollupDirCase):
    def run_main(self, *argv):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            rc = h.main(["--dir", self.data_dir, *argv])
        return rc, out.getvalue(), err.getvalue()

    def test_prints_fake_suspect_and_no_data(self):
        self.write_day(
            "roll-20260101.cs370r",
            pack_row(T0, 0, n_total=3, n_used=2, n_suspect=1, n_fake=3, vmin=40, vmax=50, vmean=45),
        )
        rc, out, err = self.run_main("--metric", "rh", "--from", str(T0), "--to", str(T0 + 7200),
                                     "--step", "3600")
        self.assertEqual(rc, 0, err)
        self.assertIn("FAKE DATA PRESENT", out)
        self.assertIn("mean=45.0", out)
        self.assertIn("FAKE", out.splitlines()[1])
        self.assertIn("SUSPECT x1", out)
        self.assertIn("NO DATA", out)

    def test_missing_dir_and_corruption_exit_1(self):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            self.assertEqual(h.main(["--dir", os.path.join(self.data_dir, "x"), "--metric", "rh"]), 1)
        self.write_day("roll-20260101.cs370r", pack_row(T0), b"zz")
        rc, _, err = self.run_main("--metric", "rh", "--from", str(T0), "--to", str(T0 + 3600))
        self.assertEqual(rc, 1)
        self.assertIn("trailing bytes", err)


class ApiTests(RollupDirCase):
    NOW = T0 + 10 * 86400

    def get(self, **query):
        return api.handle_history({k: str(v) for k, v in query.items()}, self.data_dir, self.NOW)

    def test_ok_response_shape(self):
        self.write_day("roll-20260102.cs370r", pack_row(T0 + 86400, 0, vmean=45, vmin=44, vmax=46))
        status, body = self.get(metric="rh", **{"from": T0, "to": T0 + 3 * 86400, "step": 86400})
        self.assertEqual(status, 200)
        self.assertEqual(len(body["points"]), 1)
        self.assertEqual(body["generated_at"], self.NOW)
        self.assertEqual(body["retention_days"], 365)
        self.assertFalse(body["clamped_from"])
        self.assertIn("clock_advisory", body)

    def test_defaults_pick_a_reasonable_step(self):
        status, body = self.get(metric="temp")
        self.assertEqual(status, 200)
        self.assertEqual(body["to"], self.NOW)
        self.assertEqual(body["from"], self.NOW - 30 * 86400)
        self.assertEqual(body["step_s"] % 60, 0)
        self.assertLessEqual((body["to"] - body["from"]) / body["step_s"], api.TARGET_POINTS)

    def test_from_is_clamped_to_retention(self):
        status, body = self.get(metric="rh", **{"from": 0, "step": 86400})
        self.assertEqual(status, 200)
        self.assertTrue(body["clamped_from"])
        self.assertEqual(body["from"], self.NOW - 365 * 86400)

    def test_bad_requests_are_400(self):
        for q in (
            {},
            {"metric": "humidity"},
            {"metric": "rh", "from": "abc"},
            {"metric": "rh", "to": "1.5"},
            {"metric": "rh", "step": "90"},
            {"metric": "rh", "step": "0"},
            {"metric": "rh", "from": T0, "to": T0},
            {"metric": "rh", "from": T0 + 5 * 86400, "to": T0 + 4 * 86400},
            {"metric": "rh", "from": T0, "to": T0 + 365 * 86400, "step": "60"},  # too many points
        ):
            status, body = api.handle_history({k: str(v) for k, v in q.items()}, self.data_dir, self.NOW)
            self.assertEqual(status, 400, q)
            self.assertIn("error", body)

    def test_read_error_is_a_500_without_a_path(self):
        # Issue #98: log the OSError (it holds absolute paths), send a generic message.
        err = PermissionError(13, "Permission denied", os.path.join(self.data_dir, "rollup"))
        with mock.patch("dashboard.api.hist.history", side_effect=err), \
                mock.patch("sys.stderr") as stderr:
            status, body = self.get(metric="rh")
        self.assertEqual(status, 500)
        self.assertNotIn(self.data_dir, body["error"])
        logged = "".join(c.args[0] for c in stderr.write.call_args_list)
        self.assertIn(self.data_dir, logged)

    def test_no_history_yet_is_one_gap_with_a_message(self):
        os.rmdir(self.rollup)
        status, body = self.get(metric="rh", **{"from": T0, "to": T0 + 86400, "step": 3600})
        self.assertEqual(status, 200)
        self.assertEqual(body["points"], [])
        self.assertEqual(body["gaps"], [{"from": T0, "to": T0 + 86400}])
        self.assertTrue(body["problems"])


if __name__ == "__main__":
    unittest.main()
