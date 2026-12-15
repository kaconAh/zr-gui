# SPDX-License-Identifier: GPL-2.0-or-later
import io
import os
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "zrui"), str(ROOT / "tools")]
import prepare_firmware
import server


class FirmwareTest(unittest.TestCase):
    def test_pinned_image(self):
        with patch.dict(os.environ, {"ZRUI_FIRMWARE": "/pinned.bin"}):
            self.assertEqual(server.boot_firmware(), "/pinned.bin")
        with patch.dict(os.environ, {}, clear=True):
            self.assertIsNone(server.boot_firmware())

    def test_foreign_data_is_refused(self):
        with self.assertRaises(ValueError):
            prepare_firmware.resources(bytes(prepare_firmware.MAIN_SIZE), io.BytesIO(b""))

    def test_color_bars(self):
        raw = prepare_firmware.color_bars(64, 16)
        self.assertEqual(len(raw), 32 + 64 * 16 * 2)
        self.assertEqual(raw[:8], b"NZ9RAW1\0")

    def test_command_has_no_unresolved_text(self):
        argv = prepare_firmware.command(Path("/out"), Path("/main.bin"), [("a.bin", 0x1000, b"")])
        self.assertIn("loader,file=/out/a.bin,addr=0x1000,force-raw=on", argv)
        self.assertTrue(argv[2].startswith("nikon-zr-lab,bootstrap-fixtures=on,"))


if __name__ == "__main__":
    unittest.main()
