# SPDX-License-Identifier: GPL-2.0-or-later
import io
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

if sys.version_info < (3, 10):
    raise unittest.SkipTest("zrui requires Python 3.10 or later")


sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "zrui"))
from server import ZRNativeMachine

HEADER = "**** !! exception !! ****\n"
TASK = " task       : [DSPS1]\n"


class FirmwareFaultTest(unittest.TestCase):
    def setUp(self):
        root = tempfile.TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.machine = ZRNativeMachine("qemu", Path(root.name), card_inserted=False)
        self.machine.state = "running"

    def feed(self, output, stale=False):
        proc = SimpleNamespace(pid=123, stdout=io.StringIO(output), poll=lambda: None)
        if not stale:
            self.machine.proc = proc
        self.machine._pump_stderr(proc)
        return self.machine.status_dict()["firmware_fault"]

    def test_guest_exception_while_process_alive(self):
        self.assertEqual(self.feed(HEADER + " Sync error\n run task   : 0x64\n" + TASK), "DSPS1")

    def test_ignore_unrelated_task_or_previous_run(self):
        self.assertEqual(self.feed(TASK), "")
        self.assertEqual(self.feed(HEADER + "\n" * 50 + TASK), "")
        self.assertEqual(self.feed(HEADER + TASK, stale=True), "")

    @patch.dict("os.environ", ZRUI_LENS_AF="1", ZRUI_PDAF="1")
    def test_recovery_disables_both_models(self):
        for recovery in (True, False):
            self.machine.recovery_lens = recovery
            args = " ".join(self.machine._build_argv(self.machine.runs_root)[0])
            self.assertEqual("zr-lens-af=on" in args, not recovery)
            self.assertEqual("zr-pdaf-model=on" in args, not recovery)
