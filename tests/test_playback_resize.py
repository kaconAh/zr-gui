# SPDX-License-Identifier: GPL-2.0-or-later
"""P-11 host-only B4 playback transfer and adjacent-slot regression."""
from pathlib import Path
import subprocess
import tempfile
import unittest


class PlaybackResizeTest(unittest.TestCase):
    def test_b4(self):
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / 'resize'
            subprocess.run(['cc', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                            Path(__file__).with_suffix('.c'), '-o', exe], check=True)
            result = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('P-11 playback resize PASS', result.stdout)


if __name__ == '__main__':
    unittest.main()
