# SPDX-License-Identifier: GPL-2.0-or-later
"""Builds and runs tests/test_wave5_ring.c (host only, no emulator)."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path


class RingTest(unittest.TestCase):
    def test_c(self):
        with tempfile.TemporaryDirectory() as d:
            exe = os.path.join(d, 'ring')
            subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                            str(Path(__file__).with_suffix('.c')), '-o', exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()
