"""Key delivery: order and the minimum time in guest (not wall clock) time."""
import json
import sys
import threading
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "zrui"))
import server  # noqa: E402


class SlowGuest:
    """QMP stub whose clock runs at `rate` of the wall clock."""

    def __init__(self, rate):
        self.rate, self.t0, self.log, self.lock = rate, time.monotonic(), [], threading.Lock()

    def now(self):
        return int((time.monotonic() - self.t0) * self.rate * 1e9)

    def cmd(self, name, args):
        if name == "qom-get":
            return json.dumps({"now_ns": self.now()})
        with self.lock:
            self.log.append((self.now() / 1e6, bytes.fromhex(args["value"])))
        return {}


def machine(rate):
    m = server.ZRNativeMachine.__new__(server.ZRNativeMachine)
    m.qmp, m.state, m.proc = SlowGuest(rate), "running", object()
    m.held_keys, m.selector57, m.zoom_lever = set(), 1, 0
    m._key_cv = threading.Condition()
    m._key_queue, m._key_sent = server.collections.deque(), frozenset()
    m._key_changed, m._key_thread = {}, None
    return m


def settle(m, n, timeout=10):
    end = time.monotonic() + timeout
    while len(m.qmp.log) < n and time.monotonic() < end:
        time.sleep(0.01)
    time.sleep(0.05)
    return [(t, bool(b[server.KEY_OFFSETS["movie"]])) for t, b in m.qmp.log]


class KeyDelivery(unittest.TestCase):
    def test_short_click_on_slow_guest_is_held_in_guest_time(self):
        m = machine(0.1)
        m.set_keys(["movie"])
        m.set_keys([])
        log = settle(m, 2)
        self.assertEqual([x[1] for x in log], [True, False])
        self.assertGreaterEqual(log[1][0] - log[0][0], server.KEY_MIN_MS["movie"])

    def shutter(self, m, n):
        settle(m, n, 20)
        return [(t, bool(b[server.KEY_OFFSETS["half"]]), bool(b[server.KEY_OFFSETS["full"]])) for t, b in m.qmp.log]

    def test_full_press_closes_the_half_contact_first(self):
        for rate in (1.0, 0.1):
            m = machine(rate)
            m.set_keys(["full"])
            m.set_keys([])
            log = self.shutter(m, 3)
            self.assertEqual([x[1:] for x in log], [(True, False), (True, True), (False, False)])
            self.assertGreaterEqual(log[1][0] - log[0][0], server.SHUTTER_STAGE_MS)

    def test_quick_click_of_half_then_full_keeps_the_gap_in_guest_time(self):
        m = machine(0.1)
        m.set_keys(["half"])
        time.sleep(0.2)
        m.set_keys(["half", "full"])
        m.set_keys([])
        log = self.shutter(m, 3)
        self.assertEqual([x[1:] for x in log], [(True, False), (True, True), (False, False)])
        self.assertGreaterEqual(log[1][0] - log[0][0], server.SHUTTER_STAGE_MS)

    def test_double_press_stays_two_presses(self):
        m = machine(1.0)
        for _ in range(2):
            m.handle_key("movie")
        log = settle(m, 4)
        self.assertEqual([x[1] for x in log], [True, False, True, False])

    def test_dial_during_pending_release_keeps_the_key(self):
        m = machine(0.2)
        m.set_keys(["movie"])
        m.set_keys([])
        settle(m, 1)
        m.handle_key(dial=0, delta=1)
        log = settle(m, 3)
        self.assertEqual([x[1] for x in log], [True, True, False])

    def test_power_off_drops_pending_release(self):
        m = machine(0.01)
        m.set_keys(["movie"])
        m.set_keys([])
        settle(m, 1)
        m.proc = None
        m._reset_keys()
        time.sleep(0.2)
        self.assertEqual(len(m.qmp.log), 1)


if __name__ == "__main__":
    unittest.main()
