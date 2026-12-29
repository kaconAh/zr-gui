# SPDX-License-Identifier: GPL-2.0-or-later
"""tools/build.py must notice that an update brought other QEMU patches."""
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location("zr_build", Path(__file__).resolve().parents[1] / "tools/build.py")
build = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(build)


class PatchesChanged(unittest.TestCase):
    def test_only_other_patches_need_a_fresh_source_tree(self):
        now = {"qemu/a.patch": "1", "qemu/board.c": "1"}
        with tempfile.TemporaryDirectory() as tmp:
            sidecar = Path(tmp) / "receipt.json"
            self.assertFalse(build.patches_changed(now, sidecar))
            for prior, changed in ((now, False), ({**now, "qemu/board.c": "2"}, False),
                                   ({**now, "qemu/a.patch": "2"}, True),
                                   ({**now, "qemu/b.patch": "1"}, True), ({"qemu/board.c": "1"}, True)):
                sidecar.write_text(json.dumps({"sources": prior}))
                self.assertEqual(build.patches_changed(now, sidecar), changed, prior)
            sidecar.write_text("[]")
            self.assertFalse(build.patches_changed(now, sidecar))


if __name__ == "__main__":
    unittest.main()
