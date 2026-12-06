import importlib.util
import io
import os
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout

from tests.test_dump_log import pack_header, pack_record

_SCRIPTS_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "scripts")
_spec = importlib.util.spec_from_file_location(
    "durability_measure", os.path.join(_SCRIPTS_DIR, "durability_measure.py")
)
dm = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(dm)


def write_segment(d, name, data):
    with open(os.path.join(d, name), "wb") as f:
        f.write(data)


class MeasureCorruptCountingTests(unittest.TestCase):
    """Covers the #34 review finding: a segment with no readable header at
    all must count as corrupt, not be silently skipped -- a torn header is
    exactly what a power cut mid-write looks like."""

    def test_header_too_short_counts_as_corrupt(self):
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-1-0.cs370", b"\x00" * 10)
            loss_window, corrupt = dm.measure(d, boot_id=1, cut_mono_ns=1000)
            self.assertEqual(corrupt, 1)
            self.assertEqual(loss_window, -1.0)  # no records at all: unmeasurable

    def test_bad_header_counts_as_corrupt_but_records_still_read(self):
        bad_header = bytearray(pack_header(boot_id=1))
        bad_header[0] ^= 0xFF  # corrupt the magic -- header.ok is False
        data = bytes(bad_header) + pack_record(mono_ns=3_000_000_000, seq=1)
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-1-0.cs370", data)
            loss_window, corrupt = dm.measure(d, boot_id=1, cut_mono_ns=8_000_000_000)
            self.assertEqual(corrupt, 1)
            self.assertAlmostEqual(loss_window, 5.0)

    def test_boot_id_comes_from_filename_not_header(self):
        """A segment's boot_id is attributed by its filename
        (seg-<boot_id>-<index>.cs370), never by the header's own boot_id
        field -- a corrupt header has no boot_id worth trusting, and this
        must not let it slip through the filter as a different boot's
        segment (or be excluded from the boot actually being measured)."""
        bad_header = bytearray(pack_header(boot_id=999))  # header disagrees with filename
        bad_header[0] ^= 0xFF
        data = bytes(bad_header) + pack_record(mono_ns=3_000_000_000, seq=1)
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-7-0.cs370", data)
            loss_window, corrupt = dm.measure(d, boot_id=7, cut_mono_ns=8_000_000_000)
            self.assertEqual(corrupt, 1)
            self.assertAlmostEqual(loss_window, 5.0)

    def test_trailing_bytes_on_good_header_counts_as_corrupt_after_retries_exhaust(self):
        """A good header with a nonzero trailing tail is retried (it's
        exactly the shape of a recovery race -- see measure()'s docstring)
        before counting as corrupt; a static fixture never resolves, so
        retries must exhaust and still report it."""
        data = pack_header(boot_id=1) + pack_record(mono_ns=1, seq=1) + b"\x00" * 5
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-1-0.cs370", data)
            slept = []
            _, corrupt = dm.measure(
                d, boot_id=1, cut_mono_ns=100, retries=3, sleep=slept.append
            )
            self.assertEqual(corrupt, 1)
            self.assertEqual(len(slept), 3)  # retried the full budget, not zero, not infinite

    def test_trailing_bytes_resolved_before_retries_exhaust_is_not_corrupt(self):
        """If the race resolves (the store's own recovery truncates the
        tail) before retries run out, re-reading from disk must pick that
        up and not count the now-stale trailing-bytes finding."""
        data = pack_header(boot_id=1) + pack_record(mono_ns=1, seq=1)
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, "seg-1-0.cs370")
            write_segment(d, "seg-1-0.cs370", data + b"\x00" * 5)

            def fix_on_first_sleep(_delay):
                with open(path, "r+b") as f:
                    f.truncate(len(data))

            _, corrupt = dm.measure(
                d, boot_id=1, cut_mono_ns=100, retries=3, sleep=fix_on_first_sleep
            )
            self.assertEqual(corrupt, 0)

    def test_bad_header_with_trailing_bytes_is_not_treated_as_a_race(self):
        """Recovery never touches a segment whose header it can't even
        recognize (seglog_recover() returns early and leaves it as found),
        so this combination must count immediately, with no retry delay."""
        bad_header = bytearray(pack_header(boot_id=1))
        bad_header[0] ^= 0xFF
        data = bytes(bad_header) + pack_record(mono_ns=1, seq=1) + b"\x00" * 5
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-1-0.cs370", data)
            slept = []
            _, corrupt = dm.measure(d, boot_id=1, cut_mono_ns=100, sleep=slept.append)
            self.assertEqual(corrupt, 2)  # bad header, and its trailing bytes
            self.assertEqual(slept, [])  # no retry: not a recovery race

    def test_bad_crc_record_counts_as_corrupt(self):
        good = pack_record(mono_ns=1, seq=1)
        bad = bytearray(pack_record(mono_ns=2, seq=2))
        bad[0] ^= 0xFF
        data = pack_header(boot_id=1) + good + bytes(bad)
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-1-0.cs370", data)
            _, corrupt = dm.measure(d, boot_id=1, cut_mono_ns=100)
            self.assertEqual(corrupt, 1)

    def test_segment_for_a_different_boot_is_ignored_entirely(self):
        data = pack_header(boot_id=1) + pack_record(mono_ns=1, seq=1)
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-1-0.cs370", data)
            loss_window, corrupt = dm.measure(d, boot_id=2, cut_mono_ns=100)
            self.assertEqual(corrupt, 0)
            self.assertEqual(loss_window, -1.0)

    def test_non_segment_files_are_ignored(self):
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "boot_id", b"1")
            write_segment(d, "notaseg.txt", b"garbage")
            loss_window, corrupt = dm.measure(d, boot_id=1, cut_mono_ns=100)
            self.assertEqual(corrupt, 0)
            self.assertEqual(loss_window, -1.0)


class MeasureLossWindowTests(unittest.TestCase):
    def test_loss_window_is_gap_to_last_valid_record(self):
        data = pack_header(boot_id=1) + pack_record(mono_ns=3_000_000_000, seq=1)
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-1-0.cs370", data)
            loss_window, corrupt = dm.measure(d, boot_id=1, cut_mono_ns=8_000_000_000)
            self.assertEqual(corrupt, 0)
            self.assertAlmostEqual(loss_window, 5.0)

    def test_takes_the_latest_record_across_multiple(self):
        data = (
            pack_header(boot_id=1)
            + pack_record(mono_ns=1_000_000_000, seq=1)
            + pack_record(mono_ns=4_000_000_000, seq=2)
            + pack_record(mono_ns=2_000_000_000, seq=3)  # out of order on disk
        )
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-1-0.cs370", data)
            loss_window, _ = dm.measure(d, boot_id=1, cut_mono_ns=9_000_000_000)
            self.assertAlmostEqual(loss_window, 5.0)  # (9e9 - 4e9) / 1e9

    def test_record_after_cut_is_clamped_to_zero_not_negative(self):
        """cut_mono_ns is captured slightly before the real cut instant
        (see durability_measure.py's module docstring), so a record can
        legitimately land at or after it. Must clamp to 0, never report a
        negative loss window."""
        data = pack_header(boot_id=1) + pack_record(mono_ns=5_000_000_000, seq=1)
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-1-0.cs370", data)
            loss_window, _ = dm.measure(d, boot_id=1, cut_mono_ns=1_000_000_000)
            self.assertEqual(loss_window, 0.0)

    def test_no_records_for_boot_is_unmeasurable_not_zero(self):
        with tempfile.TemporaryDirectory() as d:
            loss_window, corrupt = dm.measure(d, boot_id=1, cut_mono_ns=100)
            self.assertEqual(loss_window, -1.0)
            self.assertEqual(corrupt, 0)


class MainCliTests(unittest.TestCase):
    def run_main(self, data_dir, boot_id, cut_mono_ns):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            rc = dm.main(
                ["--dir", data_dir, "--boot-id", str(boot_id), "--cut-mono-ns", str(cut_mono_ns)]
            )
        return rc, out.getvalue(), err.getvalue()

    def test_prints_one_csv_line(self):
        data = pack_header(boot_id=1) + pack_record(mono_ns=1_000_000_000, seq=1)
        with tempfile.TemporaryDirectory() as d:
            write_segment(d, "seg-1-0.cs370", data)
            rc, out, _ = self.run_main(d, 1, 6_000_000_000)
            self.assertEqual(rc, 0)
            self.assertEqual(out.strip(), "5.000,0")

    def test_unmeasurable_cycle_is_flagged_by_exit_code_and_stderr(self):
        """The #34 review flagged that an unmeasurable cycle (-1) must not
        read as a silent, clean one -- and that a caller shouldn't have to
        pattern-match the printed float to tell. main() exits 2 (not 0)
        and prints to stderr, while still printing the row either way."""
        with tempfile.TemporaryDirectory() as d:
            rc, out, err = self.run_main(d, 1, 100)
            self.assertEqual(rc, 2)
            self.assertEqual(out.strip(), "-1.000,0")
            self.assertIn("no records found", err)


if __name__ == "__main__":
    unittest.main()
