# SPDX-License-Identifier: GPL-2.0-or-later
import sys
import unittest
from pathlib import Path
from unittest.mock import Mock, call, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'zrui'))
from ai_control import AIControl


@patch('ai_control.time.sleep')
class TouchTest(unittest.TestCase):
    def setUp(self):
        self.camera = Mock()
        self.camera._frame.return_value = (1, b'')
        self.addCleanup(self.check_release)

    def check_release(self):
        self.assertEqual(self.camera.m.set_touch.call_args_list, [call('360:746'), call('up')])

    def test_slow_guest(self, sleep):
        self.camera.m.touch_reports.side_effect = [20, 20, 21, 21, 23, 24, 25]
        AIControl.touch(self.camera, 360, 746)
        self.assertEqual(sleep.call_count, 6)

    def test_no_counter(self, sleep):
        self.camera.m.touch_reports.return_value = None
        AIControl.touch(self.camera, 360, 746)
        sleep.assert_called_once_with(.12)

    def test_explicit(self, sleep):
        AIControl.touch(self.camera, 360, 746, .3)
        self.camera.m.touch_reports.assert_not_called()
        sleep.assert_called_once_with(.3)

    def test_fault(self, sleep):
        self.camera.m.touch_reports.side_effect = [3, RuntimeError('controller unavailable')]
        with self.assertRaises(RuntimeError):
            AIControl.touch(self.camera, 360, 746)

    @patch('ai_control.time.monotonic', side_effect=[0, .5, 1, 1.25])
    def test_paused(self, clock, sleep):
        self.camera.m.touch_reports.return_value = 10
        AIControl.touch(self.camera, 360, 746)
        self.assertEqual(sleep.call_count, 2)
