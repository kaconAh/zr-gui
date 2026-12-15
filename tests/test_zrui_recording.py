# SPDX-License-Identifier: GPL-2.0-or-later
import sys
import unittest
from pathlib import Path

if sys.version_info < (3, 10):
    raise unittest.SkipTest("zrui requires Python 3.10 or later")

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "zrui"))
from ai_control import W, H, is_recording


class RecordingTest(unittest.TestCase):
    def test_red_dot_at_the_top_left(self):
        rgb = bytearray(W * H * 3)
        self.assertFalse(is_recording(rgb))
        for y in range(20, 45):
            for x in range(115, 140):
                offset = 3 * (y * W + x)
                rgb[offset:offset + 3] = bytes((230, 10, 10))
        self.assertTrue(is_recording(rgb))

    def test_truncated_frame(self):
        self.assertFalse(is_recording(None))
        self.assertFalse(is_recording(bytes(W * 3)))


if __name__ == "__main__":
    unittest.main()
