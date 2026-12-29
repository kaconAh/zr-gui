# SPDX-License-Identifier: GPL-2.0-or-later
"""Settings save: power switch, shutdown state and proof of a complete NOR write."""
import io
import struct
import sys
import tempfile
import threading
import unittest
from contextlib import nullcontext
from pathlib import Path
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "zrui"))
import server  # noqa: E402
import settings_save  # noqa: E402

GROUP, HEAD = 0x068e0000, 0x06940000


def erase(base, size):
    return b"".join(struct.pack("<4sIII", b"ZNOR", 0, base + i, 0x10000) for i in range(0, size, 0x10000))


def program(offset, data):
    out = b""
    for i in range(0, len(data), 256):
        part = data[i:i + 256]
        out += struct.pack("<4sIII", b"ZNOR", 1, offset + i, len(part)) + part
    return out


def section(base=GROUP, size=0x20000, generation=7):
    return (erase(base, size) + program(base, b"s" * 512) +
            program(base + size - 8, struct.pack("<I", generation)) + program(base + size - 4, b"ENDM"))


def header(base=HEAD):
    return erase(base, 0x80000) + program(base, b"h" * 512) + program(base + 512, b"ENDM")


def clock(base=HEAD, at=516):
    return program(base + at, b"\1\0\0\0" + b"t" * 60)


MAIN = section(0x071a0000, 0x80000, 1)


class Validate(unittest.TestCase):
    def check(self, new, old=b""):
        return settings_save._validate(io.BytesIO(old + new), len(old))

    def test_complete_save(self):
        info = self.check(header() + section(0x071a0000, 0x80000, 3) + section() + clock(), section(generation=6))
        self.assertEqual(info["nor_sections"], {"0x71a0000": 3, "0x68e0000": 7})

    def test_unchanged_settings_are_not_written_again(self):
        first = MAIN + header() + section()
        for new in (header(0x06d20000) + clock(0x06d20000), clock()):
            self.assertEqual(self.check(new, first)["nor_sections"], {})
        with self.assertRaises(ValueError):     # no earlier save holds the settings
            self.check(header() + clock())
        with self.assertRaises(ValueError):     # the only copy is being erased
            self.check(erase(0x071a0000, 0x80000), first)

    def test_partial_saves_are_refused(self):
        full, end = section(), struct.calcsize("<4sIII") + 4
        cases = {
            "nothing": b"",
            "no ENDM": full[:-end],
            "no generation": full[:-2 * end],
            "short record": full[:-2],
            "erase only": erase(GROUP, 0x20000),
            "half erased": full[16:],
            "no erase": full[32:],
            "gap": erase(GROUP, 0x20000) + program(GROUP, b"s" * 256) + program(GROUP + 512, b"s" * 256),
            "open header": erase(HEAD, 0x80000) + program(HEAD, b"h" * 512) + section(),
            "ENDM inside the header": erase(HEAD, 0x80000) + program(HEAD, b"h" * 252 + b"ENDM"),
            "earlier section open": section(0x07220000, 0x80000)[:-end] + full,
        }
        for name, log in cases.items():
            with self.subTest(name), self.assertRaises(ValueError):
                self.check(log, MAIN + header())


def words(state, steps, finished=False, waits=0):
    return state | steps << 32 | (waits | finished << 16) << 64


RUNNING, LAST_STEP, OFF = words(1, 6), words(5, 0x1f, waits=1), words(5, 0x1f, True, 0x101)
CANCELLED = words(5, 6, True, 0x100)        # as read from a camera woken by a lens event


class Camera:
    c200, persist_settings, firmware_fault, media_generation, run_id = True, True, "", 0, "run"

    def __init__(self, root, writes):
        self.nor_log, self.runs_root = root / "nor.log", root
        self.nor_log.write_bytes(MAIN + section(generation=1))
        self.proc = SimpleNamespace(poll=lambda: None)
        self.lock, self._transition_lock = threading.RLock(), threading.RLock()
        self._stop_evt, self._nor_changed = threading.Event(), threading.Event()
        self.writes, self.state, self.offs, self.restarts = list(writes), 0, 0, 0
        self.ai = SimpleNamespace(recipe_lock=threading.Lock(), recipe_owner="", _read=self.read,
                                  operation=lambda timeout: nullcontext())

    def switch_off(self):
        self.offs += 1
        self.state = RUNNING

    def restart(self): self.restarts += 1

    def read(self, addr, n=4):
        assert addr == settings_save.SHUTDOWN_STATE_ADDR
        if n == 4:
            return self.state & 0xffffffff
        if self.state and self.writes:
            write = self.writes.pop(0)
            if isinstance(write, bytes):
                with self.nor_log.open("ab") as f:
                    f.write(write)
            else:
                self.state = write
        elif self.state in (RUNNING, LAST_STEP):
            self.state = OFF
        return self.state


class Save(unittest.TestCase):
    def save(self, writes, timeout=5, **kw):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.camera = camera = Camera(Path(tmp.name), writes)
        for name, value in kw.items():
            setattr(camera, name, value)
        job = settings_save.SettingsSave(camera, True, "x", timeout)
        job.run()
        self.published = Path(tmp.name) / "nor-saved" / "x.nor"
        return job.status

    def test_saves_after_the_last_shutdown_state(self):
        # The commit of a section alone is not the end: another section follows it.
        status = self.save([header(), section(), section(0x07220000, 0x80000), clock()])
        self.assertTrue(status["ok"], status)
        self.assertEqual(self.published.read_bytes(), self.camera.nor_log.read_bytes())
        self.assertEqual((self.camera.offs, self.camera.restarts), (1, 1))
        self.assertEqual(len(status["nor_sections"]), 2)

    def test_incomplete_save_is_not_published(self):
        for writes in ([], [header(), section()[:-20]]):
            status = self.save(writes)
            self.assertFalse(status["ok"])
            self.assertFalse(self.published.exists())
            self.assertEqual(self.camera.restarts, 0)

    def test_unchanged_settings_are_a_complete_save(self):
        status = self.save([clock()])
        self.assertTrue(status["ok"], status)
        self.assertEqual(status["nor_sections"], {})

    def test_needs_the_final_state(self):
        status = self.save([header(), section()] + [b""] * 1000, timeout=.7)
        self.assertTrue(status["timeout"])
        self.assertFalse(self.published.exists())

    def test_waits_for_the_second_save_of_the_last_step(self):
        # The last step notes folder and file number of the card and saves once more.
        second = section(generation=3)
        status = self.save([header(), section(), LAST_STEP, b"", second])
        self.assertTrue(status["ok"], status)
        self.assertTrue(self.published.read_bytes().endswith(second))
        status = self.save([header(), section(), LAST_STEP] + [b""] * 1000, timeout=.7)
        self.assertTrue(status["timeout"])
        self.assertFalse(self.published.exists())

    def test_a_cancelled_power_off_is_not_the_end(self):
        status = self.save([header(), section(), CANCELLED] + [b""] * 1000, timeout=.7)
        self.assertTrue(status["timeout"])
        self.assertEqual(self.camera.restarts, 0)
        second = section(generation=3)
        status = self.save([header(), section(), CANCELLED, RUNNING, second])
        self.assertTrue(status["ok"], status)
        self.assertTrue(self.published.read_bytes().endswith(second))

    def test_refuses_a_second_shutdown(self):
        status = self.save([header()], state=words(3, 0xe))
        self.assertFalse(status["ok"])
        self.assertEqual(self.camera.offs, 0)


class Switch(unittest.TestCase):
    def test_switch_stays_off_in_later_reports(self):
        m = object.__new__(server.ZRNativeMachine)
        sent = []
        m.qmp = SimpleNamespace(cmd=lambda name, args: sent.append(bytes.fromhex(args["value"])))
        m._key_cv, m.state, m.selector57 = threading.Condition(threading.RLock()), "running", 1
        m.held_keys, m._key_queue, m._key_sent = {"ok"}, [], frozenset({"ok"})
        m._key_changed, m.zoom_lever = threading.Event(), 4
        m._send_key_body()
        m.switch_off()
        m._send_key_body()
        self.assertEqual([b[4] for b in sent], [1, 0, 0])
        self.assertEqual(sum(sent[1]), 2)       # valid report and VIDEO selector, no contact
        self.assertEqual(sent[1][0x57], 1)


if __name__ == "__main__":
    unittest.main()
