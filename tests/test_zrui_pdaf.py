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


class PDAFTest(unittest.TestCase):
    def read(self, response):
        qmp = Mock()
        qmp.cmd.side_effect = [response]
        result = ZRNativeMachine.pdaf_state(SimpleNamespace(state="running", qmp=qmp))
        qmp.cmd.assert_called_once_with("qom-get", {"path": "/machine", "property": "zr-pdaf-state"})
        return result

    def test_disabled_is_not_missing(self):
        self.assertEqual(self.read('{"enabled":false,"frames":0,"other":3}'),
                         dict(available=True, enabled=False, frames=0))

    def test_unsupported(self):
        for raw in (RuntimeError("unsupported"), "{}", "bad JSON", None, "[]"):
            self.assertEqual(self.read(raw), dict(available=False))

    def test_stopped(self):
        machine = SimpleNamespace(state="off", qmp=Mock())
        self.assertEqual(ZRNativeMachine.pdaf_state(machine), dict(available=False))
        machine.qmp.cmd.assert_not_called()
