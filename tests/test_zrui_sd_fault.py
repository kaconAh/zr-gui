# SPDX-License-Identifier: GPL-2.0-or-later
"""Host checks of the opt-in microSD / CFexpress test interface (no emulator)."""
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

if sys.version_info < (3, 10):
    raise unittest.SkipTest("zrui requires Python 3.10 or later")

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "zrui"), str(ROOT / "tools")]
import sd_fault  # noqa: E402
from inspect_virtual_exfat import catalog  # noqa: E402
from server import ZRNativeMachine, create_exfat_card  # noqa: E402


class FakeQmp:
    def __init__(self):
        self.sent, self.present, self.ns = [], True, 0

    def cmd(self, name, args):
        if name == "qom-get":
            self.ns += 400_000_000
            return json.dumps({"enabled": True, "present": self.present, "guest_ns": self.ns})
        self.sent.append((args["property"], args["value"]))
        if args["property"] == "zr-sd-fault" and args["value"].split(":")[0] in ("remove", "insert"):
            self.present = args["value"] != "remove"


class SdFaultTest(unittest.TestCase):
    def setUp(self):
        root = tempfile.TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.root = Path(root.name).resolve()

    def machine(self, **env):
        with patch.dict("os.environ", dict(ZRUI_SD_CARD="1", ZRUI_SD_CARD_MIB="600", **env)):
            m = ZRNativeMachine("qemu", self.root, card_inserted=False)
            return m, m._build_argv(self.root)[0]

    def test_sd_only_and_cfexpress_reinsert(self):
        machine, sd = self.machine()
        opts = sd[sd.index("-M") + 1].split(",")
        self.assertIn("zr-sd-card=on", opts)
        self.assertIn("pcie-empty-fixture=on", opts)
        self.assertFalse(any(arg.startswith("nvme,") for arg in sd))
        deps = {"pcie-link-diagnostic-mask", "pcie-dbi-model", "pcie-intx-model",
                "pcie-ram-dma-input", "pcie-image-ram-dma-input"}
        self.assertFalse(deps.intersection(opt.partition("=")[0] for opt in opts))
        machine.card_inserted = True
        machine.card_path.touch()
        dual = machine._build_argv(self.root)[0]
        self.assertTrue(any(arg.startswith("nvme,") for arg in dual))
        self.assertIn("pcie-dbi-model=on", dual[dual.index("-M") + 1])
        self.assertIn("zr-sd-card=on", dual[dual.index("-M") + 1])

    def test_argv_only_changes_when_enabled(self):
        _, off = self.machine()
        _, zero = self.machine(ZRUI_SD_FAULT="0")
        _, on = self.machine(ZRUI_SD_FAULT="1")
        self.assertEqual(off, zero)
        self.assertNotIn("zr-sd-fault", " ".join(off))
        self.assertEqual([a.replace(",zr-sd-fault-model=on", "") for a in on], off)
        self.assertNotEqual(on, off)

    def ready(self):
        m, _ = self.machine()
        m.qmp, m.state, m.card_inserted = FakeQmp(), "running", True
        m.ai = SimpleNamespace(recording=lambda: self.rec)
        self.rec = False
        return m

    def test_disabled_interface_sends_nothing(self):
        m = self.ready()
        with patch.dict("os.environ", ZRUI_SD_FAULT="0"):
            self.assertFalse(m.sd_fault.status()["enabled"])
            self.assertFalse(m.sd_fault.cfe({})["enabled"])
            for call, body in ((m.sd_fault.run, dict(action="remove")), (m.sd_fault.cfe, dict(action="remove"))):
                with self.assertRaises(RuntimeError):
                    call(body)
        self.assertEqual(m.qmp.sent, [])

    @patch.dict("os.environ", ZRUI_SD_FAULT="1")
    def test_commands(self):
        m = self.ready()
        run = m.sd_fault.run
        run(dict(action="io-error", kind="timeout", count=2, after_writes=3, lba=[2048, 4096]))
        run(dict(action="slow", kib_s=500))
        run(dict(action="clear"))
        run(dict(action="remove"))
        run(dict(action="insert"))
        self.assertEqual([v for _, v in m.qmp.sent],
                         ["write-error:timeout:2:3:2048:4096", "slow:500:0", "clear", "remove", "insert"])
        for bad in (dict(action="io-error", kind="x"), dict(action="io-error", count=-1),
                    dict(action="io-error", lba=[9, 1]), dict(action="nope")):
            with self.assertRaises(ValueError):
                run(bad)

    @patch.dict("os.environ", ZRUI_SD_FAULT="1")
    def test_recording_and_foreign_images_refused(self):
        m = self.ready()
        self.rec = True
        for call, body in ((m.sd_fault.run, dict(action="disk-full")), (m.sd_fault.cfe, dict(action="remove")),
                           (m.sd_fault.cfe, dict(action="insert"))):
            with self.assertRaises(RuntimeError):
                call(body)
        self.rec = False
        with self.assertRaises(ValueError):
            m.sd_fault.cfe(dict(action="insert", image="/etc/hosts"))
        with self.assertRaises(ValueError):
            m.sd_fault.cfe(dict(action="insert", image=str(m.sd_path)))
        self.assertEqual(m.qmp.sent, [])

    def test_fill_card(self):
        for free in (0, 1, 8, 300):
            card = self.root / f"c{free}.raw"
            create_exfat_card(card, 600)
            r = sd_fault.fill_card(card, free)
            self.assertEqual(r["free_bytes"], free << 20)
            files = catalog(card)["files"]
            self.assertEqual([(f["path"], f["bytes"], f["valid_bytes"]) for f in files],
                             [(sd_fault.FILLER, r["filler_bytes"], 0)])
            self.assertLess(card.stat().st_blocks * 512, 16 << 20)
            if sys.platform == "darwin":
                self.fsck(card)

    def fsck(self, card):
        out = subprocess.run(["hdiutil", "attach", "-readonly", "-nomount", "-imagekey",
                              "diskimage-class=CRawDiskImage", card], text=True, capture_output=True, check=True).stdout
        disk = re.search(r"/dev/(disk\d+)\s", out)[1]
        try:
            r = subprocess.run(["/sbin/fsck_exfat", "-n", f"/dev/r{disk}s1"], text=True, capture_output=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        finally:
            subprocess.run(["hdiutil", "detach", disk], capture_output=True)


if __name__ == "__main__":
    unittest.main()
