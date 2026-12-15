# SPDX-License-Identifier: GPL-2.0-or-later
"""clip_meta.py: values, sources, unknown versus zero, damaged input. Synthetic files only.

CLIP_FUZZ=<n> sets the number of mutated files (default 4000)."""
import json
import os
import random
import struct
import subprocess
import sys
import tempfile
import time
import types
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.dont_write_bytecode = True
sys.path[:0] = [str(ROOT / "zrui"), str(ROOT / "tools"), str(ROOT / "tests")]
import card_clips  # noqa: E402
import clip_fixtures as fx  # noqa: E402
import clip_meta as cm  # noqa: E402

T0 = fx.T0


def meta(data, name="DCIM/100NIKON/DSC_0001.R3D", size=None):
    return cm.file_meta(cm.BytesFile(data, size), name, "cfexpress")


class Video(unittest.TestCase):
    def test_values_and_sources(self):
        r = meta(fx.clip(local=T0, tc=0, name="DSC_0001.R3D"))
        self.assertEqual((r["status"], r["issues"]), ("ok", []))
        t = r["time"]
        self.assertEqual((t["source"], t["utc"], t["local"], t["offset_min"], t["zone"], t["precision"]),
                         ("mvhd", "2026-09-11T08:00:00", "2026-09-11T10:00:00", 120, "known", "second"))
        self.assertEqual([x["source"] for x in r["times"]],
                         ["mvhd", "tkhd", "mdhd", "nctg:0x0012", "nctg:0x0011"])
        self.assertEqual(r["frames"], {"value": 48, "source": "stsz"})
        self.assertEqual(r["fps"], {"num": 24000, "den": 1001, "source": "stts"})
        self.assertEqual(r["timecode"]["value"], "00:00:00:00")      # present and zero
        self.assertEqual((r["width"], r["height"], r["codec"]), (6060, 3410, "NR3D"))
        self.assertEqual(r["embedded_name"], "DSC_0001.R3D")

    def test_unknown_is_not_zero(self):
        r = meta(fx.clip(b"avc1", local=None, nikon=False), "A.MP4")
        self.assertIsNone(r["time"])                                 # mvhd 0 = 1904 = unknown
        self.assertIsNone(r["timecode"])
        self.assertIsNone(r["shared_id"])
        self.assertIsNone(r["camera_key"])
        self.assertEqual(r["status"], "ok")

    def test_other_maker_zone_is_assumed(self):
        r = meta(fx.clip(b"avc1", local=T0, offset=0, nikon=False), "A.MP4")
        self.assertEqual((r["time"]["zone"], r["time"]["local"]), ("assumed", None))

    def test_time_from_tag_when_mvhd_is_zero(self):
        r = meta(fx.clip(local=T0, mvhd=False))
        self.assertEqual((r["time"]["source"], r["time"]["utc"]), ("nctg:0x0012", "2026-09-11T08:00:00"))

    def test_local_time_without_zone(self):
        r = meta(fx.clip(local=T0, offset=None, mvhd=False))
        self.assertEqual((r["time"]["zone"], r["time"]["unix"], r["time"]["local"]),
                         ("unknown", None, "2026-09-11T10:00:00"))

    def test_zero_frames(self):
        r = meta(fx.clip(local=T0, stsz=0))
        self.assertEqual(r["frames"]["value"], 0)
        self.assertEqual(r["status"], "damaged")

    def test_exact_rates(self):
        for rate in ((24000, 1001), (25, 1), (30000, 1001), (50000, 1000), (60000, 1001), (120000, 1001)):
            f = meta(fx.clip(local=T0, rate=rate))["fps"]
            self.assertAlmostEqual(f["num"] / f["den"], rate[0] / rate[1], places=12)
        self.assertEqual(meta(fx.clip(local=T0, rate=(50000, 1000)))["fps"]["num"], 50)

    def test_variable_rate_is_named(self):
        r = meta(fx.clip(local=T0, frames=48, stsz=49, extra_stts=((1, 2002),)))
        self.assertEqual(r["fps"]["source"], "stts:average")
        self.assertIn("variable_frame_rate", r["issues"])

    def test_drop_frame_timecode(self):
        for counter, text in ((1799, "00:00:59;29"), (1800, "00:01:00;02"), (17981, "00:09:59;29"),
                              (17982, "00:10:00;00"), (107892, "01:00:00;00")):
            self.assertEqual(cm.counter_to_tc(counter, 30, True), text)
        self.assertEqual(cm.counter_to_tc(3600, 60, True), "00:01:00;04")
        self.assertEqual(cm.counter_to_tc(90000, 25, False), "01:00:00:00")

        def back(tc, nominal, skip):            # independent inverse: SMPTE numbering
            h, m, s, f = map(int, tc.replace(";", ":").split(":"))
            minutes = h * 60 + m
            return (minutes * 60 + s) * nominal + f - skip * (minutes - minutes // 10)
        for nominal, skip in ((30, 2), (60, 4)):
            for v in range(0, 24 * 3600 * 29, 997):
                self.assertEqual(back(cm.counter_to_tc(v, nominal, True), nominal, skip), v)

    def test_truncated_at_every_part(self):
        data = fx.clip(local=T0, tc=100)
        for cut in range(len(data)):
            r = meta(data[:cut])
            self.assertNotEqual(r["status"], "ok", cut)
        self.assertEqual(meta(data)["status"], "ok")

    def test_still_being_written(self):
        r = meta(fx.box(b"ftyp", b"niko\0\0\0\1niko") + struct.pack(">I4sQ", 1, b"mdat", 1 << 40) + bytes(500))
        self.assertEqual(r["status"], "incomplete")
        self.assertIn("no_moov", r["issues"])
        self.assertIsNone(r["frames"])

    def test_invalid_box_size(self):
        r = meta(fx.clip(local=T0) + struct.pack(">I4s", 4, b"free") + bytes(64))
        self.assertEqual((r["status"], r["issues"]), ("damaged", ["box_size_invalid:/free"]))

    def test_renamed(self):
        self.assertIn("renamed", meta(fx.clip(local=T0, name="DSC_0009.R3D"))["issues"])

    def test_bombs_are_bounded(self):
        many = fx.box(b"moov", fx.box(b"free") * 200000)
        deep = b""
        for _ in range(3000):
            deep = fx.box(b"moov", deep)
        table = fx.clip(local=T0).replace(b"stts" + struct.pack(">II", 0, 1), b"stts" + struct.pack(">II", 0, 0xFFFFFFFF))
        size = fx.clip(local=T0).replace(b"stsz" + struct.pack(">III", 0, 64, 48), b"stsz" + struct.pack(">III", 0, 0xFFFFFFFF, 0xFFFFFFFF))
        start = time.time()
        for data in (many, deep, table, size, fx.box(b"moov") * 100000):
            self.assertNotEqual(meta(data)["status"], "ok")
        self.assertLess(time.time() - start, 5)


class Photo(unittest.TestCase):
    def test_exif_time_with_fraction_and_zone(self):
        for data, name in ((fx.jpeg(local=T0, shutter=7), "A.JPG"), (fx.nef(local=T0, shutter=7), "A.NEF")):
            r = meta(data, name)
            self.assertEqual((r["status"], r["issues"]), ("ok", []), name)
            t = r["time"]
            self.assertEqual((t["source"], t["utc"], t["ms"], t["precision"], t["offset_source"]),
                             ("exif:DateTimeOriginal", "2026-09-11T08:00:00", 440, "10ms", "exif:0x9011"))
            self.assertEqual((r["shutter_count"], r["width"], r["height"]), (7, 6048, 4032))

    def test_fraction_zero_is_known_and_missing_is_second(self):
        self.assertEqual([(t["ms"], t["precision"]) for t in (
            meta(fx.jpeg(local=T0, sub=b"00"), "A.JPG")["time"], meta(fx.jpeg(local=T0, sub=None), "A.JPG")["time"],
            meta(fx.jpeg(local=T0, sub=b"5"), "A.JPG")["time"])], [(0, "10ms"), (0, "second"), (500, "100ms")])

    def test_zone_from_makernote_and_unknown(self):
        t = meta(fx.jpeg(local=T0, offset=None, world=60), "A.JPG")["time"]
        self.assertEqual((t["offset_min"], t["offset_source"]), (60, "makernote:0x0024"))
        t = meta(fx.jpeg(local=T0, offset=None), "A.JPG")["time"]
        self.assertEqual((t["zone"], t["unix"]), ("unknown", None))

    def test_same_camera_key_in_clip_and_photo(self):
        a, b = meta(fx.clip(local=T0)), meta(fx.nef(local=T0), "A.NEF")
        self.assertEqual(a["camera_key"], b["camera_key"])
        self.assertNotEqual(a["camera_key"], meta(fx.nef(local=T0, serial=b"9900002"), "A.NEF")["camera_key"])

    def test_without_exif(self):
        r = meta(fx.jpeg(with_exif=False), "A.JPG")
        self.assertEqual((r["status"], r["time"], r["issues"]), ("ok", None, ["no_exif"]))

    def test_truncated(self):
        for data, name in ((fx.jpeg(local=T0), "A.JPG"), (fx.nef(local=T0), "A.NEF")):
            for cut in range(0, len(data), 3):
                self.assertNotEqual(meta(data[:cut], name)["status"], "ok", (name, cut))

    def test_blank_dates(self):
        for raw in (b"0000:00:00 00:00:00\0", b"    :  :     :  :  \0", b"2026:13:01 00:00:00\0", b"2026:02:30 10:00:00\0", b"", b"\xff" * 20):
            self.assertIsNone(cm.parse_datetime(raw))
        for raw in (b"", b"   :  \0", b"+25:00\0", b"02:00\0"):
            self.assertIsNone(cm.parse_offset(raw))
        self.assertEqual(cm.parse_offset(b"-03:30\0"), -210)


class CardImage(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = Path(self.tmp.name)

    def tearDown(self):
        self.tmp.cleanup()

    def scan(self, files, slot="cfexpress", **kw):
        return cm.scan_card(fx.card_image(self.dir / "c.raw", files, **kw), slot)

    def test_identity_and_paths(self):
        for mbr in (False, True):
            s = self.scan([fx.File("DCIM/100NIKON/DSC_0001.R3D", fx.clip(local=T0)),
                           fx.File("DCIM/101NIKON/DSC_0001.R3D", fx.clip(local=T0 + 9)),
                           fx.File("DCIM/100NIKON/._DSC_0001.R3D", b"x"),
                           fx.File("NC_FLLST.DAT", b"x" * 100)], mbr=mbr)
            self.assertEqual((s["state"], s["volume"]), ("ok", {"serial": "1234-ABCD", "label": "TEST"}))
            self.assertEqual([r["path"] for r in s["files"]],
                             ["DCIM/100NIKON/DSC_0001.R3D", "DCIM/101NIKON/DSC_0001.R3D"])
            self.assertTrue(all(r["status"] == "ok" for r in s["files"]))

    def test_directory_time(self):
        s = self.scan([fx.File("A.R3D", b"broken", when=T0 + 1, centis=23),
                       fx.File("B.R3D", b"broken", when=T0, utc=0x88), fx.File("C.R3D", b"broken")])
        a, b, c = s["files"]
        self.assertEqual((a["time"]["source"], a["time"]["local"], a["time"]["zone"], a["time"]["ms"], a["time"]["precision"]),
                         ("exfat:create", "2026-09-11T10:00:01", "unknown", 230, "10ms"))
        self.assertEqual((b["time"]["utc"], b["time"]["zone"], b["time"]["precision"]), ("2026-09-11T08:00:00", "known", "2s"))
        self.assertIsNone(c["time"])

    def test_fragmented_file(self):
        data = fx.clip(local=T0, frames=400)
        r = self.scan([fx.File("A.R3D", data, fragmented=True)])["files"][0]
        self.assertEqual((r["status"], r["frames"]["value"]), ("ok", 400))

    def test_cyclic_chain_and_short_valid_length(self):
        data = fx.clip(local=T0, frames=400)
        path = fx.card_image(self.dir / "c.raw", [fx.File("A.R3D", data, fragmented=True),
                                                  fx.File("B.R3D", data, valid=700)])
        image = bytearray(path.read_bytes())
        struct.pack_into("<I", image, 24 * 512 + 4 * 4, 2)          # 2 -> 4 -> 2
        path.write_bytes(image)
        a, b = cm.scan_card(path, "cfexpress")["files"]
        self.assertNotEqual(a["status"], "ok")
        self.assertEqual(b["status"], "incomplete")

    def test_one_damaged_entry_does_not_hide_the_rest(self):
        files = [fx.File(f"DCIM/100NIKON/DSC_000{i}.R3D", fx.clip(local=T0 + 60 * i)) for i in (1, 2, 3)]
        path = fx.card_image(self.dir / "c.raw", files)
        image = path.read_bytes()
        at = image.index("DSC_0002".encode("utf-16le"))
        path.write_bytes(image[:at] + b"X" + image[at + 1:])
        s = cm.scan_card(path, "cfexpress")
        self.assertEqual(len(s["files"]), 2)
        self.assertTrue(s["problems"])

    def test_missing_and_foreign_card(self):
        self.assertEqual(cm.scan_card(self.dir / "none.raw", "microsd")["state"], "missing")
        (self.dir / "z.raw").write_bytes(bytes(4096))
        self.assertEqual(cm.scan_card(self.dir / "z.raw", "microsd")["state"], "error")


class Fuzz(unittest.TestCase):
    N = int(os.environ.get("CLIP_FUZZ", "4000"))
    NAMES = {"R3D": fx.clip(local=T0, tc=5, name="DSC_0001.R3D"), "MP4": fx.clip(b"avc1", local=T0),
             "JPG": fx.jpeg(local=T0, shutter=3), "NEF": fx.nef(local=T0, shutter=3)}
    BAD = (0, 1, 7, 8, 15, 16, 255, 0x7FFFFFFF, 0x80000000, 0xFFFFFFF0, 0xFFFFFFFF)

    def mutate(self, rnd, data):
        data = bytearray(data)
        for _ in range(rnd.randint(1, 6)):
            at, how = rnd.randrange(len(data)), rnd.random()
            if how < .4:
                data[at] = rnd.randrange(256)
            elif how < .8 and at + 4 <= len(data):
                struct.pack_into(rnd.choice("<>") + "I", data, at, rnd.choice(self.BAD))
            elif how < .9:
                del data[at:at + rnd.randint(1, 64)]
            else:
                del data[at:]
            if not data:
                return b""
        return bytes(data)

    def check(self, r):
        self.assertIn(r["status"], ("ok", "incomplete", "damaged"))
        json.dumps(r)
        for t in r["times"]:
            self.assertTrue(t["unix"] is None or cm.TIME_MIN <= t["unix"] < cm.TIME_MAX)
        self.assertTrue(r["fps"] is None or (r["fps"]["num"] > 0 and r["fps"]["den"] > 0))
        self.assertLessEqual(len(r["issues"]), 32)

    def test_files(self):
        rnd, worst = random.Random(20261214), 0
        for i in range(self.N):
            ext = rnd.choice(list(self.NAMES))
            data = self.mutate(rnd, self.NAMES[ext])
            start = time.perf_counter()
            self.check(cm.file_meta(cm.BytesFile(data), "DCIM/100NIKON/DSC_0001." + ext, "cfexpress"))
            worst = max(worst, time.perf_counter() - start)
        self.assertLess(worst, 2)

    def test_cards(self):
        rnd = random.Random(7)
        with tempfile.TemporaryDirectory() as d:
            files = [fx.File(f"DCIM/10{i % 2}NIKON/DSC_{i:04d}.R3D", self.NAMES["R3D"], when=T0, fragmented=i % 3 == 0) for i in range(6)]
            path = fx.card_image(Path(d) / "c.raw", files)
            good = path.read_bytes()
            for _ in range(max(50, self.N // 8)):
                path.write_bytes(self.mutate(rnd, good) if rnd.random() < .5 else self.hit_structures(rnd, good))
                s = cm.scan_card(path, "cfexpress")
                self.assertIn(s["state"], ("ok", "error"))
                for r in s["files"]:
                    self.check(r)

    def hit_structures(self, rnd, good):
        """Boot sector, FAT and the directories (the last clusters) only."""
        data = bytearray(good)
        for _ in range(rnd.randint(1, 4)):
            at = rnd.choice((rnd.randrange(64, 120), 24 * 512 + rnd.randrange(512),
                             len(data) - rnd.randrange(1, 12 * fx.CLUSTER)))
            if rnd.random() < .5:
                data[at] = rnd.randrange(256)
            elif at + 4 <= len(data):
                struct.pack_into("<I", data, at, rnd.choice(self.BAD))
        return bytes(data)


if __name__ == "__main__":
    unittest.main()
