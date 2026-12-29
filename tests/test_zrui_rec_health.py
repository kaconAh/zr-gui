# SPDX-License-Identifier: GPL-2.0-or-later
"""Deterministic host tests for P0.1 recording-phase and preview-health detection."""
import io
import contextlib
from pathlib import Path
import sys
import tempfile
import time
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "zrui"))
import ai_control as ai  # noqa: E402
from qmp_transport import Observation, QMPClient  # noqa: E402
import rec_health  # noqa: E402
import server  # noqa: E402


# Historical traces from standby-ab.json (5 runs: 4 FAIL, 1 PASS).
HISTORICAL_RUNS = {
    "e0ef6": {
        "expected_pass": True,
        "trace": [
            {"label": "rec-before", "guest": 55.911, "old_rec": "ready", "btn": 0, "active": 0, "flags": 2, "shoot": 8, "raw": 868, "video": 868, "composed": 1636, "pool": 16},
            {"label": "rec-run", "guest": 56.133, "old_rec": "recording", "btn": 6, "active": 1, "flags": 18, "shoot": 8, "raw": 879, "video": 879, "composed": 1643, "pool": 15},
            {"label": "rec-end", "guest": 57.184, "old_rec": "recording", "btn": 6, "active": 1, "flags": 18, "shoot": 8, "raw": 941, "video": 941, "composed": 1674, "pool": 14},
            {"label": "rec-stopped", "guest": 62.158, "old_rec": "stopping", "btn": 0, "active": 0, "flags": 2, "shoot": 8, "raw": 996, "video": 996, "composed": 1821, "pool": 16},
        ],
    },
    "061f2": {
        "expected_pass": False,
        "trace": [
            {"label": "rec-before", "guest": 38.225, "old_rec": "ready", "btn": 0, "active": 0, "flags": 2, "shoot": 8, "raw": 386, "video": 386, "composed": 1114, "pool": 0},
            {"label": "rec-fail", "guest": 99.705, "old_rec": "recording", "btn": 5, "active": 0, "flags": 18, "shoot": 8, "raw": 406, "video": 406, "composed": 2929, "pool": 0},
        ],
    },
    "cea35": {
        "expected_pass": False,
        "trace": [
            {"label": "rec-before", "guest": 45.242, "old_rec": "ready", "btn": 0, "active": 0, "flags": 2, "shoot": 8, "raw": 449, "video": 449, "composed": 1321, "pool": 0},
            {"label": "rec-fail", "guest": 106.707, "old_rec": "ready", "btn": 0, "active": 0, "flags": 2, "shoot": 8, "raw": 449, "video": 449, "composed": 3136, "pool": 0},
        ],
    },
    "c3c62": {
        "expected_pass": False,
        "trace": [
            {"label": "rec-before", "guest": 35.369, "old_rec": "ready", "btn": 0, "active": 0, "flags": 2, "shoot": 8, "raw": 403, "video": 403, "composed": 1030, "pool": 0},
            {"label": "rec-fail", "guest": 96.756, "old_rec": "ready", "btn": 0, "active": 0, "flags": 2, "shoot": 8, "raw": 404, "video": 404, "composed": 2842, "pool": 17},
        ],
    },
    "21ea2": {
        "expected_pass": False,
        "trace": [
            {"label": "rec-before", "guest": 38.397, "old_rec": "wait", "btn": 0, "active": 0, "flags": 2, "shoot": 6, "raw": 381, "video": 381, "composed": 1119, "pool": 18},
            {"label": "rec-fail", "guest": 99.932, "old_rec": "wait", "btn": 0, "active": 0, "flags": 2, "shoot": 6, "raw": 381, "video": 381, "composed": 2936, "pool": 18},
        ],
    },
}


def _old_rec_from_words(shoot: int, flags: int, live_seen: bool) -> tuple[str, bool]:
    """Legacy 2-word classifier before P0.1 (for before/after regression assertions)."""
    if flags & 0x10:
        return {6: "starting", 8: "recording"}.get(shoot, "stopping"), live_seen
    live_seen = live_seen or shoot == 8
    return ("ready" if live_seen and shoot != 6 else "wait"), live_seen


class HistoricalEvidenceTest(unittest.TestCase):
    def _replay(self, run_name: str) -> list[dict]:
        tracker = rec_health.RecHealthTracker()
        out = []
        for row in HISTORICAL_RUNS[run_name]["trace"]:
            snap = tracker.update(
                running=True,
                telemetry_valid=True,
                shoot=row["shoot"],
                btn=row["btn"],
                active=row["active"],
                flags=row["flags"],
                virtual_ns=int(row["guest"] * 1e9),
                raw_frames=row["raw"],
                video_frames=row["video"],
                mode_selector="video",
            )
            out.append(snap)
        return out

    def test_061f2_stuck_state5_never_reports_recording(self):
        # Before: legacy 2-word classifier falsely reported "recording" for shoot=8, flags=18.
        old_val, _ = _old_rec_from_words(8, 18, True)
        self.assertEqual(old_val, "recording")

        snaps = self._replay("061f2")
        final = snaps[-1]
        self.assertNotEqual(final["rec_phase"], "recording")
        self.assertNotEqual(final["rec"], "recording")
        self.assertEqual(final["preview_health"], "degraded")
        self.assertEqual(final["rec"], "fault")
        self.assertFalse(final["input_ready"])
        # Stopping must still be allowed when btn=5, flags=18!
        self.assertTrue(final["rec_stop_allowed"])

        # Continuous polling while stuck in state 5 for 12s -> explicit fault rec_start_stuck_state5.
        tracker = rec_health.RecHealthTracker()
        tracker.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                       virtual_ns=38_000_000_000, raw_frames=386, video_frames=386)
        s1 = tracker.update(running=True, telemetry_valid=True, shoot=8, btn=5, active=0, flags=18,
                            virtual_ns=39_000_000_000, raw_frames=387, video_frames=387)
        self.assertEqual(s1["rec_phase"], "starting")
        self.assertNotEqual(s1["rec"], "recording")
        s2 = tracker.update(running=True, telemetry_valid=True, shoot=8, btn=5, active=0, flags=18,
                            virtual_ns=51_000_000_000, raw_frames=395, video_frames=395)
        self.assertEqual(s2["rec_phase"], "fault")
        self.assertEqual(s2["rec_fault"], "rec_start_stuck_state5")
        self.assertEqual(s2["rec"], "fault")
        self.assertTrue(s2["rec_stop_allowed"])

    def test_cea35_frozen_preview_never_reports_ready(self):
        # Before: legacy classifier reported "ready" despite RAW stuck at 449 for 61.5s.
        old_val, _ = _old_rec_from_words(8, 2, True)
        self.assertEqual(old_val, "ready")

        snaps = self._replay("cea35")
        final = snaps[-1]
        self.assertEqual(final["preview_health"], "frozen")
        self.assertEqual(final["rec_fault"], "preview_frozen")
        self.assertNotEqual(final["rec"], "ready")
        self.assertEqual(final["rec"], "fault")
        self.assertFalse(final["input_ready"])

    def test_c3c62_stalled_single_frame_in_61s_never_reports_ready(self):
        # Before: legacy classifier reported "ready" when RAW advanced 403->404 in 61.4s.
        old_val, _ = _old_rec_from_words(8, 2, True)
        self.assertEqual(old_val, "ready")

        snaps = self._replay("c3c62")
        final = snaps[-1]
        self.assertEqual(final["preview_health"], "frozen")
        self.assertEqual(final["rec_fault"], "preview_stalled")
        self.assertNotEqual(final["rec"], "ready")
        self.assertEqual(final["rec"], "fault")
        self.assertFalse(final["input_ready"])

    def test_21ea2_shoot6_stuck_is_not_rec_btn6_and_faults(self):
        snaps = self._replay("21ea2")
        self.assertEqual(snaps[0]["rec_phase"], "idle")
        self.assertEqual(snaps[0]["preview_health"], "transition")
        self.assertEqual(snaps[0]["rec"], "wait")
        self.assertFalse(snaps[0]["input_ready"])

        final = snaps[-1]
        self.assertNotEqual(final["rec_phase"], "recording")
        self.assertEqual(final["rec_phase"], "fault")
        self.assertEqual(final["preview_health"], "frozen")
        self.assertEqual(final["rec_fault"], "shoot_transition_stuck")
        self.assertEqual(final["rec"], "fault")
        self.assertFalse(final["input_ready"])

    def test_e0ef6_valid_recording_and_clean_stop_passes(self):
        snaps = self._replay("e0ef6")
        # rec-before: healthy standby
        self.assertEqual(snaps[0]["rec_phase"], "idle")
        self.assertEqual(snaps[0]["preview_health"], "ok")
        self.assertEqual(snaps[0]["rec"], "ready")
        self.assertTrue(snaps[0]["input_ready"])
        # rec-run & rec-end: confirmed recording
        for s in snaps[1:3]:
            self.assertEqual(s["rec_phase"], "recording")
            self.assertEqual(s["preview_health"], "ok")
            self.assertEqual(s["rec"], "recording")
            self.assertFalse(s["input_ready"])
            self.assertTrue(s["rec_stop_allowed"])
        # rec-stopped: clean return to healthy standby
        self.assertEqual(snaps[3]["rec_phase"], "idle")
        self.assertEqual(snaps[3]["preview_health"], "ok")
        self.assertEqual(snaps[3]["rec"], "ready")
        self.assertTrue(snaps[3]["input_ready"])
        self.assertEqual(snaps[3]["rec_fault"], "")


class SyntheticTimeSeriesTest(unittest.TestCase):
    def test_delayed_start_5_to_6_succeeds_without_fault(self):
        t = rec_health.RecHealthTracker()
        t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                 virtual_ns=10_000_000_000, raw_frames=100)
        s_start = t.update(running=True, telemetry_valid=True, shoot=8, btn=5, active=0, flags=18,
                           virtual_ns=11_000_000_000, raw_frames=130)
        self.assertEqual(s_start["rec_phase"], "starting")
        self.assertEqual(s_start["rec"], "starting")
        self.assertEqual(s_start["rec_fault"], "")
        self.assertTrue(s_start["rec_stop_allowed"])

        s_rec = t.update(running=True, telemetry_valid=True, shoot=8, btn=6, active=1, flags=18,
                         virtual_ns=13_000_000_000, raw_frames=190)
        self.assertEqual(s_rec["rec_phase"], "recording")
        self.assertEqual(s_rec["preview_health"], "ok")
        self.assertEqual(s_rec["rec"], "recording")
        self.assertEqual(s_rec["rec_fault"], "")

    def test_counter_reset_on_lv_rebuild_is_not_freeze(self):
        t = rec_health.RecHealthTracker()
        t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                 virtual_ns=10_000_000_000, raw_frames=500)
        t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                 virtual_ns=11_000_000_000, raw_frames=530)
        # LV rebuild resets raw_frames from 530 -> 2.
        s_reset = t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                           virtual_ns=12_000_000_000, raw_frames=2)
        self.assertEqual(s_reset["preview_health"], "ok")
        self.assertEqual(s_reset["rec_fault"], "")
        self.assertTrue(s_reset["input_ready"])
        s_after = t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                           virtual_ns=13_000_000_000, raw_frames=32)
        self.assertEqual(s_after["preview_health"], "ok")
        self.assertTrue(s_after["input_ready"])

    def test_qmp_outage_never_yields_ready_or_pass(self):
        t = rec_health.RecHealthTracker()
        s_ok = t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                        virtual_ns=10_000_000_000, raw_frames=100)
        self.assertTrue(s_ok["input_ready"])
        self.assertEqual(s_ok["rec"], "ready")

        s_bad = t.update(running=True, telemetry_valid=False, telemetry_error="socket timeout")
        self.assertEqual(s_bad["rec_phase"], "unknown")
        self.assertEqual(s_bad["preview_health"], "unknown")
        self.assertEqual(s_bad["rec"], "")
        self.assertFalse(s_bad["input_ready"])
        self.assertEqual(s_bad["rec_fault"], "telemetry_unavailable")

        # Recovery on next valid sample.
        s_recov = t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                           virtual_ns=25_000_000_000, raw_frames=550)
        self.assertEqual(s_recov["preview_health"], "ok")
        self.assertTrue(s_recov["input_ready"])

    def test_slow_1fps_lv_is_healthy(self):
        t = rec_health.RecHealthTracker()
        snap = None
        for sec in range(1, 12):
            snap = t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                            virtual_ns=sec * 1_000_000_000, raw_frames=100 + sec)
        self.assertEqual(snap["preview_health"], "ok")
        self.assertEqual(snap["rec"], "ready")
        self.assertTrue(snap["input_ready"])

    def test_photo_slow_shutter_does_not_false_freeze(self):
        t = rec_health.RecHealthTracker()
        t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=0,
                 virtual_ns=10_000_000_000, raw_frames=100, mode_selector="photo")
        # 20-second long exposure in PHOTO mode with shutter active.
        s_exp = t.update(running=True, telemetry_valid=True, shoot=3, btn=0, active=0, flags=0,
                         virtual_ns=30_000_000_000, raw_frames=100, mode_selector="photo",
                         photo_shutter_active=True)
        self.assertEqual(s_exp["preview_health"], "transition")
        self.assertEqual(s_exp["rec_fault"], "")
        # Even without photo_shutter_active flag, 20s < 35s photo threshold.
        s_idle = t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=0,
                          virtual_ns=50_000_000_000, raw_frames=100, mode_selector="photo")
        self.assertEqual(s_idle["preview_health"], "ok")

    def test_menu_and_playback_are_non_lv_not_frozen(self):
        t = rec_health.RecHealthTracker()
        t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                 virtual_ns=10_000_000_000, raw_frames=200)
        s_menu = t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                          virtual_ns=40_000_000_000, raw_frames=200, menu_open=True)
        self.assertEqual(s_menu["preview_health"], "non_lv")
        self.assertEqual(s_menu["rec_fault"], "")
        self.assertFalse(s_menu["input_ready"])

        s_play = t.update(running=True, telemetry_valid=True, shoot=8, btn=0, active=0, flags=2,
                          virtual_ns=70_000_000_000, raw_frames=200, playback_active=True)
        self.assertEqual(s_play["preview_health"], "non_lv")
        self.assertEqual(s_play["rec_fault"], "")
        self.assertFalse(s_play["input_ready"])

    def test_live_view_off_for_menu_or_playback_is_not_a_freeze(self):
        def at(t, sec, shoot):
            return t.update(running=True, telemetry_valid=True, shoot=shoot, btn=0, active=0, flags=2,
                            virtual_ns=int(sec * 1e9), raw_frames=300)
        t = rec_health.RecHealthTracker()
        at(t, 10, 8)
        for sec, shoot, health in ((11, 10, "transition"), (15, 10, "transition"),
                                   (16, 11, "non_lv"), (60, 11, "non_lv")):
            snap = at(t, sec, shoot)
            self.assertEqual((snap["preview_health"], snap["rec_fault"]), (health, ""))
            self.assertFalse(snap["input_ready"])
        # Back in live view the same still picture is a freeze.
        at(t, 61, 8)
        self.assertEqual(at(t, 65, 8)["rec_fault"], "preview_frozen")
        # Live view that never finishes stopping is still reported.
        t = rec_health.RecHealthTracker()
        at(t, 10, 8)
        at(t, 11, 10)
        self.assertEqual(at(t, 22, 10)["rec_fault"], "shoot_transition_stuck")

    def test_a_starting_camera_is_not_a_freeze(self):
        def at(t, sec, shoot):
            return t.update(running=True, telemetry_valid=True, shoot=shoot, btn=0, active=0, flags=2,
                            virtual_ns=int(sec * 1e9), raw_frames=0)
        t = rec_health.RecHealthTracker()
        for sec, shoot in ((1, 0), (5, 0), (6, 2), (10, 6), (14, 6)):
            snap = at(t, sec, shoot)
            self.assertEqual((snap["rec"], snap["rec_fault"]), ("wait", ""))
        # A camera that never gets to live view is reported.
        t = rec_health.RecHealthTracker()
        at(t, 1, 0)
        self.assertEqual(at(t, 32, 0)["rec_fault"], "shoot_transition_stuck")

    def test_wave5_h265_producer_monitoring(self):
        t = rec_health.RecHealthTracker()
        t.update(running=True, telemetry_valid=True, shoot=8, btn=6, active=1, flags=18,
                 virtual_ns=10_000_000_000, wave5_enc_frames=10, wave5_enc_active=True)
        s_ok = t.update(running=True, telemetry_valid=True, shoot=8, btn=6, active=1, flags=18,
                        virtual_ns=12_000_000_000, wave5_enc_frames=70, wave5_enc_active=True)
        self.assertEqual(s_ok["preview_health"], "ok")
        self.assertEqual(s_ok["producer_source"], "wave5")
        s_stuck = t.update(running=True, telemetry_valid=True, shoot=8, btn=6, active=1, flags=18,
                           virtual_ns=16_000_000_000, wave5_enc_frames=70, wave5_enc_active=True)
        self.assertEqual(s_stuck["preview_health"], "frozen")
        self.assertEqual(s_stuck["rec_fault"], "preview_frozen")
        # Stopping real H.265 recording must remain allowed even when frozen!
        self.assertTrue(s_stuck["rec_stop_allowed"])

    def test_saving_a_clip_without_live_picture_is_not_a_freeze(self):
        def at(t, sec, shoot, btn, active, flags):
            return t.update(running=True, telemetry_valid=True, shoot=shoot, btn=btn, active=active,
                            flags=flags, virtual_ns=int(sec * 1e9), raw_frames=300)
        t = rec_health.RecHealthTracker()
        at(t, 10, 8, 6, 1, 18)
        for sec in (11, 13, 15.5):
            saving = at(t, sec, 13, 7, 2, 18)
            self.assertEqual((saving["rec"], saving["rec_fault"]), ("stopping", ""))
            self.assertFalse(saving["input_ready"])
        # A picture that stays still after the save is a freeze again.
        at(t, 16, 8, 0, 0, 2)
        self.assertEqual(at(t, 20, 8, 0, 0, 2)["rec_fault"], "preview_frozen")
        # A save that never ends is still reported.
        t = rec_health.RecHealthTracker()
        at(t, 10, 8, 6, 1, 18)
        at(t, 11, 13, 7, 2, 18)
        self.assertEqual(at(t, 27, 13, 7, 2, 18)["rec_fault"], "rec_stop_stuck")


class MachineAndAIControlIntegrationTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        with patch.dict("os.environ", ZRUI_NOR_SEED="", ZRUI_SD_CARD="0"):
            self.m = server.ZRNativeMachine("qemu", self.root, card_inserted=False)
        self.m.run_id, self.m.state = "run-health", "running"
        self.m.c200 = True
        self.q = self.m.qmp = QMPClient(self.root / "qmp.sock")
        self.seq = 0
        self.words = {
            server.AIControl.SHOOT_STATE_ADDR: 8,
            server.REC_BTN_ADDR: 0,
            server.REC_ACTIVE_ADDR: 0,
            server.REC_FLAGS_ADDR: 2,
        }
        self.vns = 10_000_000_000
        self.raw = 100
        self.q.read = Mock(side_effect=self._sample)

    def _sample(self, props, ranges=(), **kw):
        self.seq += 1
        tick = time.monotonic()
        qom = {prop: {"generation": self.seq} for prop in props}
        if "raw-pipeline-state" in qom:
            qom["raw-pipeline-state"]["frames"] = self.raw
        if "engine1548-scanout-state" in qom:
            qom["engine1548-scanout-state"]["video_frames"] = self.raw
        if "zr-timer-state" in qom:
            qom["zr-timer-state"]["virtual_ns"] = self.vns
        memory = {(addr, n): self.words.get(addr, 0).to_bytes(n, "little") for addr, n in ranges}
        return Observation(self.seq, qom, memory, {}, tick, tick)

    def test_atomic_4word_telemetry_and_status_fields(self):
        st = self.m.status_dict(fresh=True)
        self.assertTrue(st["telemetry"]["valid"])
        self.assertEqual(st["rec_phase"], "idle")
        self.assertEqual(st["preview_health"], "ok")
        self.assertTrue(st["input_ready"])
        self.assertEqual(st["rec"], "ready")
        self.assertEqual(st["rec_words"], {"shoot": 8, "btn": 0, "active": 0, "flags": 2})

        # Verify all 4 addresses were requested in one atomic QMP read.
        called_ranges = set(self.q.read.call_args.args[1])
        for addr in (server.AIControl.SHOOT_STATE_ADDR, server.REC_BTN_ADDR,
                     server.REC_ACTIVE_ADDR, server.REC_FLAGS_ADDR):
            self.assertIn((addr, 4), called_ranges)

        # Stuck state 5 for 12 guest seconds -> fault, never "recording".
        self.words.update({server.REC_BTN_ADDR: 5, server.REC_ACTIVE_ADDR: 0, server.REC_FLAGS_ADDR: 18})
        self.vns += 1_000_000_000
        self.raw += 30
        st1 = self.m.status_dict(fresh=True)
        self.assertEqual(st1["rec_phase"], "starting")
        self.assertNotEqual(st1["rec"], "recording")
        self.assertTrue(st1["rec_stop_allowed"])

        self.vns += 12_000_000_000
        self.raw += 360
        st2 = self.m.status_dict(fresh=True)
        self.assertEqual(st2["rec_phase"], "fault")
        self.assertEqual(st2["rec_fault"], "rec_start_stuck_state5")
        self.assertEqual(st2["rec"], "fault")
        self.assertTrue(st2["rec_stop_allowed"])

    def test_a_camera_that_switches_itself_off(self):
        stopped = []
        def stop():
            stopped.append(1)
            self.m.state, self.m.qmp, self.m.detail = "off", None, ""
        with patch.object(self.m, "stop", stop):
            for state, steps, flags in ((4, 0xe, 1), (5, 0x1f, 1), (5, 6, 0x10100)):
                # still writing, last step running, cancelled
                self.words[server.SHUTDOWN_STATE_ADDR] = state | steps << 32 | flags << 64
                self.m.status_dict(fresh=True)
                self.assertIsNone(self.m._going_off)
            self.words[server.SHUTDOWN_STATE_ADDR] = 5 | 0x1f << 32 | 0x10101 << 64
            self.m._save_thread = Mock(is_alive=lambda: True)   # a settings save handles it itself
            self.m.status_dict(fresh=True)
            self.assertIsNone(self.m._going_off)
            self.m._save_thread = None
            self.m.status_dict(fresh=True)
            self.m._going_off.join(5)
        self.assertEqual((stopped, self.m.state, self.m.detail), ([1], "off", "The camera switched itself off."))

    def test_clean_stop_from_fault_state_via_ai_control(self):
        # Put machine in stuck state 5 fault (btn=5, active=0, flags=18).
        self.m.rec_phase = "fault"
        self.m.rec_state = "fault"
        ctrl = self.m.ai
        ctrl.ready = Mock()
        stopped = {"done": False}
        taps = []

        def fake_read_group(*spans):
            if stopped["done"]:
                return (0, 0, 2, 8), {"seq": 2, "valid": True, "start_frame": 1, "end_frame": 1}
            return (5, 0, 18, 8), {"seq": 1, "valid": True, "start_frame": 1, "end_frame": 1}

        def fake_tap(key):
            taps.append(key)
            if key == "movie":
                stopped["done"] = True
            return [{"key": key}]

        ctrl._read_group = Mock(side_effect=fake_read_group)
        ctrl._tap = Mock(side_effect=fake_tap)
        ctrl.state = Mock(side_effect=lambda: {"recording": not stopped["done"], "frame_seq": 1})
        ctrl._visible = Mock(return_value=True)

        result = ctrl.record("stop", timeout=2.0)
        self.assertEqual(taps, ["movie"])
        self.assertFalse(result["recording"])


if __name__ == "__main__":
    unittest.main()
