import io
import os
import struct
import tempfile
import unittest
import zlib
from contextlib import redirect_stdout
from unittest import mock

from tools import dump_log as dl


def pack_record(mono_ns=0, seq=0, wall_s=0, lux=0.0, rh=0, temp_c=0, source=0, flags=0):
    body = struct.pack("<QIIfHhBB2s", mono_ns, seq, wall_s, lux, rh, temp_c, source, flags, b"\0\0")
    return body + struct.pack("<I", zlib.crc32(body))


def pack_header(boot_id=1, boot_wall_s=0, version=1, magic=dl.MAGIC):
    body = struct.pack("<8sQQI", magic, boot_id, boot_wall_s, version)
    return body + struct.pack("<I", zlib.crc32(body))


class DecodeRecordTests(unittest.TestCase):
    def test_decode_known_dht_record(self):
        data = pack_record(mono_ns=123, seq=42, wall_s=1700000000, temp_c=211, rh=550, source=0)
        r = dl.decode_record(data)
        self.assertTrue(r.crc_ok)
        self.assertEqual(r.seq, 42)
        self.assertEqual(r.mono_ns, 123)
        self.assertEqual(r.wall_s, 1700000000)
        self.assertEqual(r.source_name, "dht")
        self.assertAlmostEqual(r.temp_c, 21.1)
        self.assertAlmostEqual(r.rh, 55.0)
        self.assertIsNone(r.lux)
        self.assertEqual(r.labels(), "")

    def test_decode_known_light_record(self):
        data = pack_record(seq=7, lux=12.5, source=1)
        r = dl.decode_record(data)
        self.assertTrue(r.crc_ok)
        self.assertEqual(r.source_name, "light")
        self.assertEqual(r.lux, 12.5)
        self.assertIsNone(r.temp_c)
        self.assertIsNone(r.rh)

    def test_decode_bad_crc(self):
        data = pack_record(seq=1, temp_c=200, rh=500, source=0)
        corrupt = data[:5] + bytes([data[5] ^ 0xFF]) + data[6:]
        r = dl.decode_record(corrupt, offset=160)
        self.assertFalse(r.crc_ok)
        self.assertEqual(r.offset, 160)
        # Nothing else is promised once crc_ok is False; it must not claim a
        # real-looking reading from bytes that failed their own CRC.
        self.assertIsNone(r.temp_c)
        self.assertEqual(r.labels(), "")

    def test_wrong_size_raises(self):
        with self.assertRaises(ValueError):
            dl.decode_record(b"\x00" * 31)

    def test_unknown_source_has_no_values(self):
        data = pack_record(seq=1, source=9)
        r = dl.decode_record(data)
        self.assertTrue(r.crc_ok)
        self.assertEqual(r.source_name, "unknown(9)")
        self.assertIsNone(r.temp_c)
        self.assertIsNone(r.rh)
        self.assertIsNone(r.lux)
        self.assertFalse(r.is_valid)
        self.assertEqual(r.labels(), "INVALID")

    def test_well_formed_record_is_valid(self):
        r = dl.decode_record(pack_record(seq=1, source=0, temp_c=200, rh=500))
        self.assertTrue(r.is_valid)
        self.assertEqual(r.labels(), "")


class StructuralValidityTests(unittest.TestCase):
    """A record can have a self-consistent CRC and still be wrong, if
    whatever wrote it had a bug: the CRC only catches corruption after a
    write, not a bad write in the first place. Mirrors
    cs370_record_valid() (src/common/record.h) beyond the CRC."""

    def test_unknown_flag_bit(self):
        r = dl.decode_record(pack_record(source=0, flags=1 << 7))
        self.assertTrue(r.crc_ok)
        self.assertFalse(r.is_valid)
        self.assertIn("INVALID", r.labels())

    def test_nonzero_reserved(self):
        body = struct.pack("<QIIfHhBB", 0, 1, 0, 0.0, 0, 0, 0, 0) + b"\x01\x00"
        data = body + struct.pack("<I", zlib.crc32(body))
        r = dl.decode_record(data)
        self.assertTrue(r.crc_ok)
        self.assertFalse(r.is_valid)

    def test_negative_lux(self):
        r = dl.decode_record(pack_record(source=1, lux=-1.0))
        self.assertTrue(r.crc_ok)
        self.assertFalse(r.is_valid)

    def test_nan_lux(self):
        r = dl.decode_record(pack_record(source=1, lux=float("nan")))
        self.assertTrue(r.crc_ok)
        self.assertFalse(r.is_valid)

    def test_light_record_with_nonzero_dht_fields(self):
        # The C side zero-fills temp_c/rh for a LIGHT record; a writer bug
        # that didn't would still produce a self-consistent CRC.
        r = dl.decode_record(pack_record(source=1, lux=1.0, temp_c=50, rh=50))
        self.assertTrue(r.crc_ok)
        self.assertFalse(r.is_valid)

    def test_dht_record_with_nonzero_lux(self):
        r = dl.decode_record(pack_record(source=0, temp_c=200, rh=500, lux=1.0))
        self.assertTrue(r.crc_ok)
        self.assertFalse(r.is_valid)


class FlagLabelTests(unittest.TestCase):
    def test_fake_label(self):
        r = dl.decode_record(pack_record(source=0, flags=dl.FLAG_FAKE))
        self.assertTrue(r.is_fake)
        self.assertEqual(r.labels(), "FAKE")

    def test_suspect_label(self):
        r = dl.decode_record(pack_record(source=1, lux=1.0, flags=dl.FLAG_SUSPECT))
        self.assertTrue(r.is_suspect)
        self.assertEqual(r.labels(), "SUSPECT")

    def test_missing_label_and_no_values(self):
        data = pack_record(source=0, temp_c=0, rh=0, flags=dl.FLAG_MISSING)
        r = dl.decode_record(data)
        self.assertTrue(r.is_missing)
        self.assertEqual(r.labels(), "MISSING")
        # A failed read, not a real 0.0 reading (CLAUDE.md: never silently
        # show a real value for a dead/missing sensor).
        self.assertIsNone(r.temp_c)
        self.assertIsNone(r.rh)

    def test_combined_labels_fixed_order(self):
        flags = dl.FLAG_FAKE | dl.FLAG_SUSPECT | dl.FLAG_MISSING
        r = dl.decode_record(pack_record(source=0, flags=flags))
        self.assertEqual(r.labels(), "FAKE SUSPECT MISSING")

    def test_no_labels_when_no_flags_set(self):
        r = dl.decode_record(pack_record(source=0))
        self.assertEqual(r.labels(), "")


class DecodeHeaderTests(unittest.TestCase):
    def test_decode_known_header(self):
        h = dl.decode_header(pack_header(boot_id=5, boot_wall_s=1700000000, version=1))
        self.assertEqual(h.boot_id, 5)
        self.assertEqual(h.boot_wall_s, 1700000000)
        self.assertEqual(h.version, 1)
        self.assertTrue(h.magic_ok)
        self.assertTrue(h.crc_ok)
        self.assertTrue(h.ok)

    def test_bad_magic(self):
        h = dl.decode_header(pack_header(magic=b"WRONGMAG"))
        self.assertFalse(h.magic_ok)
        self.assertTrue(h.crc_ok)  # self-consistent CRC, still not a real segment
        self.assertFalse(h.ok)

    def test_bad_crc(self):
        data = pack_header(boot_id=1)
        corrupt = data[:30] + bytes([data[30] ^ 0xFF]) + data[31:]
        h = dl.decode_header(corrupt)
        self.assertTrue(h.magic_ok)
        self.assertFalse(h.crc_ok)
        self.assertFalse(h.ok)

    def test_unsupported_version(self):
        # A good magic and CRC, but a version this module doesn't know how
        # to decode records for: must not be treated as ok, since a
        # different layout could still decode as plausible-looking values.
        h = dl.decode_header(pack_header(version=2))
        self.assertTrue(h.magic_ok)
        self.assertTrue(h.crc_ok)
        self.assertFalse(h.version_ok)
        self.assertFalse(h.ok)


class ListSegmentsTests(unittest.TestCase):
    def test_numeric_not_lexicographic_order(self):
        with tempfile.TemporaryDirectory() as d:
            for name in ("seg-1-10.cs370", "seg-1-2.cs370", "seg-2-0.cs370", "boot_id", "notaseg.txt"):
                open(os.path.join(d, name), "w").close()
            self.assertEqual(
                dl.list_segments(d), ["seg-1-2.cs370", "seg-1-10.cs370", "seg-2-0.cs370"]
            )


class SegmentBootIdTests(unittest.TestCase):
    """#34 review: scripts/durability_measure.py attributes a segment to a
    boot_id by filename via this public helper (never by the header's own
    boot_id field, see tests/test_durability_measure.py) -- the one case
    that was never directly covered is a name that isn't a segment at
    all, which must return None rather than raise or misparse."""

    def test_matching_filename_returns_its_boot_id(self):
        self.assertEqual(dl.segment_boot_id("seg-7-0.cs370"), 7)

    def test_non_segment_filename_returns_none(self):
        for name in ("boot_id", "notaseg.txt", "seg-7-0.cs370.bak", "seg-a-0.cs370"):
            self.assertIsNone(dl.segment_boot_id(name), f"expected None for {name!r}")


class ReadSegmentTests(unittest.TestCase):
    def write(self, d, name, data):
        path = os.path.join(d, name)
        with open(path, "wb") as f:
            f.write(data)
        return path

    def test_header_too_short(self):
        with tempfile.TemporaryDirectory() as d:
            path = self.write(d, "seg-1-0.cs370", b"\x00" * 10)
            seg = dl.read_segment(path)
            self.assertIsNone(seg.header)
            self.assertEqual(seg.records, [])
            self.assertEqual(seg.trailing_bytes, 10)

    def test_trailing_partial_record_reported_not_hidden(self):
        with tempfile.TemporaryDirectory() as d:
            data = pack_header(boot_id=1) + pack_record(seq=1) + b"\x00" * 10
            path = self.write(d, "seg-1-0.cs370", data)
            seg = dl.read_segment(path)
            self.assertTrue(seg.header.ok)
            self.assertEqual(len(seg.records), 1)
            self.assertEqual(seg.trailing_bytes, 10)

    def test_bad_record_in_the_middle_does_not_hide_later_good_ones(self):
        good1 = pack_record(seq=1)
        bad = bytearray(pack_record(seq=2))
        bad[0] ^= 0xFF
        good2 = pack_record(seq=3)
        with tempfile.TemporaryDirectory() as d:
            data = pack_header(boot_id=1) + good1 + bytes(bad) + good2
            path = self.write(d, "seg-1-0.cs370", data)
            seg = dl.read_segment(path)
            self.assertEqual(len(seg.records), 3)
            self.assertTrue(seg.records[0].crc_ok and seg.records[0].seq == 1)
            self.assertFalse(seg.records[1].crc_ok)
            self.assertTrue(seg.records[2].crc_ok and seg.records[2].seq == 3)


class DefaultDataDirTests(unittest.TestCase):
    def test_env_override(self):
        with mock.patch.dict(os.environ, {"CS370_DATA_DIR": "/some/path"}):
            self.assertEqual(dl.default_data_dir(), "/some/path")

    def test_falls_back_to_home(self):
        env = {k: v for k, v in os.environ.items() if k != "CS370_DATA_DIR"}
        env["HOME"] = "/home/testuser"
        with mock.patch.dict(os.environ, env, clear=True):
            self.assertEqual(dl.default_data_dir(), "/home/testuser/.local/share/cs370/data")


class ParseSinceTests(unittest.TestCase):
    def test_integer_timestamp(self):
        self.assertEqual(dl._parse_since("1700000000"), 1700000000)

    def test_iso_datetime(self):
        self.assertEqual(dl._parse_since("2023-11-14T22:13:20+00:00"), 1700000000)

    def test_garbage_raises(self):
        import argparse

        with self.assertRaises(argparse.ArgumentTypeError):
            dl._parse_since("not a date")


class MainCliTests(unittest.TestCase):
    def run_main(self, data_dir, extra_args=()):
        out = io.StringIO()
        with redirect_stdout(out):
            rc = dl.main(["--dir", data_dir, *extra_args])
        return rc, out.getvalue()

    def test_missing_dir_is_an_error(self):
        rc, _ = self.run_main("/no/such/directory")
        self.assertEqual(rc, 1)

    def test_bad_crc_reported_even_when_filters_would_exclude_it(self):
        with tempfile.TemporaryDirectory() as d:
            good = pack_record(seq=1, source=1, lux=1.0, wall_s=1700000000)
            bad = bytearray(pack_record(seq=2, source=0, temp_c=200, rh=500, wall_s=1700000000))
            bad[0] ^= 0xFF
            data = pack_header(boot_id=1) + good + bytes(bad)
            with open(os.path.join(d, "seg-1-0.cs370"), "wb") as f:
                f.write(data)

            # Filtered to light only, since far in the future: the good DHT
            # record is excluded by both filters, but the bad record (whose
            # source/wall_s can't be trusted) still must not be hidden.
            rc, output = self.run_main(d, ["--source", "light", "--since", "9999999999"])
            self.assertEqual(rc, 1)  # a bad CRC was found
            self.assertIn("BAD CRC", output)
            self.assertNotIn("seq=1", output)

    def test_fake_and_missing_labels_appear_on_the_printed_line(self):
        with tempfile.TemporaryDirectory() as d:
            fake = pack_record(seq=1, source=1, lux=2.0, wall_s=1700000000, flags=dl.FLAG_FAKE)
            missing = pack_record(seq=2, source=0, wall_s=1700000000, flags=dl.FLAG_MISSING)
            data = pack_header(boot_id=1) + fake + missing
            with open(os.path.join(d, "seg-1-0.cs370"), "wb") as f:
                f.write(data)

            rc, output = self.run_main(d)
            self.assertEqual(rc, 0)
            lines = [line for line in output.splitlines() if line.strip()]
            self.assertEqual(len(lines), 2)
            self.assertIn("FAKE", lines[0])
            self.assertIn("MISSING", lines[1])

    def test_too_short_header_is_reported_and_nonzero_exit(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "seg-1-0.cs370"), "wb") as f:
                f.write(b"\x00" * 10)
            rc, output = self.run_main(d)
            self.assertEqual(rc, 1)
            self.assertEqual(output, "")  # nothing decodable; the report is on stderr

    def test_bad_header_is_reported_and_nonzero_exit(self):
        with tempfile.TemporaryDirectory() as d:
            data = bytearray(pack_header(boot_id=1))
            data[0] ^= 0xFF  # corrupt the magic
            data += pack_record(seq=1, source=1, lux=1.0)
            with open(os.path.join(d, "seg-1-0.cs370"), "wb") as f:
                f.write(bytes(data))
            rc, output = self.run_main(d)
            self.assertEqual(rc, 1)
            self.assertEqual(output, "")  # the file is skipped entirely, records included

    def test_clean_log_is_exit_code_zero(self):
        with tempfile.TemporaryDirectory() as d:
            data = pack_header(boot_id=1) + pack_record(seq=1, source=1, lux=1.0)
            with open(os.path.join(d, "seg-1-0.cs370"), "wb") as f:
                f.write(data)
            rc, _ = self.run_main(d)
            self.assertEqual(rc, 0)

    def test_unsupported_version_is_reported_and_nonzero_exit(self):
        with tempfile.TemporaryDirectory() as d:
            data = pack_header(boot_id=1, version=2) + pack_record(seq=1, source=1, lux=1.0)
            with open(os.path.join(d, "seg-1-0.cs370"), "wb") as f:
                f.write(data)
            rc, output = self.run_main(d)
            self.assertEqual(rc, 1)
            self.assertEqual(output, "")  # the file is skipped entirely, records included

    def test_structurally_invalid_record_through_main(self):
        # decode_record() is covered at the unit level (StructuralValidityTests);
        # this is the main() wiring: exit code and the printed INVALID label.
        with tempfile.TemporaryDirectory() as d:
            data = pack_header(boot_id=1) + pack_record(seq=1, source=9)  # unknown source
            with open(os.path.join(d, "seg-1-0.cs370"), "wb") as f:
                f.write(data)
            rc, output = self.run_main(d)
            self.assertEqual(rc, 1)
            self.assertIn("INVALID", output)

    def test_filters_keep_matching_records_and_drop_others(self):
        with tempfile.TemporaryDirectory() as d:
            keep = pack_record(seq=1, source=1, lux=1.0, wall_s=1700000000)
            drop_source = pack_record(seq=2, source=0, temp_c=200, rh=500, wall_s=1700000000)
            drop_since = pack_record(seq=3, source=1, lux=2.0, wall_s=1)
            data = pack_header(boot_id=1) + keep + drop_source + drop_since
            with open(os.path.join(d, "seg-1-0.cs370"), "wb") as f:
                f.write(data)

            rc, output = self.run_main(d, ["--source", "light", "--since", "1699999999"])
            self.assertEqual(rc, 0)
            self.assertIn("seq=1", output)
            self.assertNotIn("seq=2", output)
            self.assertNotIn("seq=3", output)

    def test_listdir_failure_is_logged_not_a_crash(self):
        with tempfile.TemporaryDirectory() as d:
            with mock.patch.object(dl, "list_segments", side_effect=OSError("boom")):
                rc, _ = self.run_main(d)
            self.assertEqual(rc, 1)

    def test_segment_vanishing_mid_scan_is_logged_not_a_crash(self):
        """A segment can be deleted by the store's own rotation/retention
        (#27) between list_segments() and read_segment(): this must be
        logged and counted, not a traceback."""
        with tempfile.TemporaryDirectory() as d:
            data = pack_header(boot_id=1) + pack_record(seq=1, source=1, lux=1.0)
            with open(os.path.join(d, "seg-1-0.cs370"), "wb") as f:
                f.write(data)

            real_read_segment = dl.read_segment

            def flaky(path):
                if os.path.basename(path) == "seg-1-0.cs370":
                    raise FileNotFoundError(2, "No such file or directory")
                return real_read_segment(path)

            with mock.patch.object(dl, "read_segment", side_effect=flaky):
                rc, output = self.run_main(d)
            self.assertEqual(rc, 1)
            self.assertEqual(output, "")


if __name__ == "__main__":
    unittest.main()
