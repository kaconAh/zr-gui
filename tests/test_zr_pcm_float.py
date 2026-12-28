# SPDX-License-Identifier: GPL-2.0-or-later
"""Playback of a 32-bit float track: the audio DSP conversion and its use on the board."""
import pathlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent


class PcmFloatTest(unittest.TestCase):
    def test_conversion(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = pathlib.Path(tmp) / "pcm"
            subprocess.run(["cc", "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            f"-I{ROOT / 'qemu'}", str(ROOT / "tests/test_zr_pcm_float.c"), "-lm", "-o", str(exe)],
                           check=True)
            subprocess.run([str(exe)], check=True)

    def test_equal_sizes_are_playback(self):
        dsp = (ROOT / "qemu/nikon-zr-audio-dsp.h").read_text()
        job = dsp[dsp.index("static void zr_adsp_float32("):dsp.index("/* ARM AAC loop")]
        self.assertLess(job.index("in_bytes == out_bytes"), job.index("out_bytes > in_bytes / 2"))


if __name__ == "__main__":
    unittest.main()
