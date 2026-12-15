# SPDX-License-Identifier: GPL-2.0-or-later
import sys
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock

if sys.version_info < (3, 10):
    raise unittest.SkipTest("zrui requires Python 3.10 or later")

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "zrui"))
from server import ZRNativeMachine


class HistogramTest(unittest.TestCase):
    def read(self, scene):
        qmp = Mock()
        qmp.cmd.side_effect = ['{"histogram_frames":42,"other":3}', scene]
        machine = SimpleNamespace(state="running", qmp=qmp)
        result = ZRNativeMachine.histogram_state(machine)
        qmp.cmd.assert_called_with("qom-get", {"path": "/machine", "property": "zr-still-scene-state"})
        return result

    def test_reads_are_separate_from_frames(self):
        for reads in (0, 768):
            scene = '{"histogram_frames":43,"histogram_reads":%d}' % reads
            self.assertEqual(self.read(scene), dict(available=True, histogram_frames=42, histogram_reads=reads))

    def test_older_model(self):
        for scene in (RuntimeError("unsupported"), "{}", "bad JSON", None):
            self.assertEqual(self.read(scene), dict(available=True, histogram_frames=42))
