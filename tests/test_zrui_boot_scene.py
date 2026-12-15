# SPDX-License-Identifier: GPL-2.0-or-later
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

if sys.version_info < (3, 10):
    raise unittest.SkipTest("zrui requires Python 3.10 or later")

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "zrui"))
from server import ZRNativeMachine


class BootSceneTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        env = patch.dict("os.environ", ZRUI_LATE_MOUNTAINS="1", ZRUI_LENS_AF="1",
                         ZRUI_PDAF="1", ZRUI_DIRECT_VIDEO="", ZRUI_SCENE="mountains")
        env.start()
        self.addCleanup(env.stop)
        self.m = ZRNativeMachine("qemu", Path(temp.name), card_inserted=False)
        self.m.state = "running"
        self.m.proc = object()
        self.m.qmp = Mock()
        self.m.qmp.cmd.return_value = "{}"

    def argv(self):
        return " ".join(self.m._build_argv(self.m.runs_root)[0])

    def test_apply_once_after_current_boot(self):
        self.assertNotIn("zr-scene=", self.argv())
        self.m._apply_boot_scene(object())
        self.m.qmp.cmd.assert_not_called()
        self.assertTrue(self.m._apply_boot_scene(self.m.proc))
        self.assertFalse(self.m._apply_boot_scene(self.m.proc))
        self.m.qmp.cmd.assert_called_once()
        key, args = self.m.qmp.cmd.call_args.args
        self.assertEqual((key, args["property"]), ("qom-set", "zr-scene"))
        self.assertTrue(args["value"].endswith("/mountains.nz9raw"))

    def test_user_change_wins(self):
        self.argv()
        self.m.set_scene("color-bars")
        self.m.qmp.cmd.reset_mock()
        self.m._apply_boot_scene(self.m.proc)
        self.m.qmp.cmd.assert_not_called()

    def test_preserve_other_modes(self):
        self.m.boot_mode = "photo"
        self.assertIn("mountains.nz9raw", self.argv())
        self.m.boot_mode = "video"
        self.m.direct_video = True
        self.assertIn("mountains.nz9raw", self.argv())
        self.m.direct_video = False
        with patch.dict("os.environ", ZRUI_PDAF="0"):
            self.assertIn("mountains.nz9raw", self.argv())
        self.m.scene = "clip-g"
        self.assertIn("zr-scene=clip-g", self.argv())

    def test_explicit_early_loading(self):
        with patch.dict("os.environ", ZRUI_LATE_MOUNTAINS="0"):
            self.assertIn("mountains.nz9raw", self.argv())
            self.assertFalse(self.m._apply_boot_scene(self.m.proc))
