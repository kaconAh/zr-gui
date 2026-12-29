# SPDX-License-Identifier: GPL-2.0-or-later
"""Atomic recording-phase and preview-health evaluation for zrui.

Separates:
  - rec_phase: idle | starting | recording | stopping | fault | unknown
  - preview_health: ok | transition | non_lv | degraded | frozen | unknown
  - input_ready: True only in healthy standby with valid, consistent telemetry
  - rec_stop_allowed: True whenever a recording or start/stop transition may be active
  - rec: backward-compatible short status for legacy callers
"""
from collections import deque
import threading

SHOOT_STATE_ADDR = 0xa03f0a4d4
# Live view states of C2.00: 6 starts it, 8 runs, 10 stops it for the menu or playback, 11 is off for them
SHOOT_LEAVING, SHOOT_OFF = 10, 11
REC_BTN_ADDR = 0xa02830f88
REC_ACTIVE_ADDR = 0xa0544ea6c
REC_FLAGS_ADDR = 0xa03ee2718

START_STUCK_S = 10.0
STOP_STUCK_S = 15.0
SHOOT6_STUCK_S = 10.0
FIRST_LIVE_VIEW_S = 30.0     # from power-on
PREVIEW_FREEZE_S = 3.0
PREVIEW_FREEZE_PHOTO_S = 35.0
RATE_WINDOW_MIN_S = 5.0
RECOVERY_WINDOW_S = 2.0
FROZEN_FPS = 0.1
DEGRADED_FPS = 0.5


def rec_stop_allowed_from_words(btn: int | None, active: int | None,
                                flags: int | None, rec_phase: str = "") -> bool:
    """Stopping a real recording must never be blocked by a fault or transition state."""
    if rec_phase in ("recording", "starting", "stopping", "fault"):
        return True
    if btn is not None and btn != 0:
        return True
    if active is not None and active != 0:
        return True
    if flags is not None and (flags & 0x10):
        return True
    return False


def _select_producer(raw_frames: int | None, video_frames: int | None,
                     wave5_enc_frames: int | None, wave5_enc_active: bool,
                     rec_phase: str) -> tuple[str | None, int | None]:
    if wave5_enc_active and rec_phase == "recording" and wave5_enc_frames is not None:
        return "wave5", wave5_enc_frames
    if raw_frames is not None:
        return "raw", raw_frames
    if video_frames is not None:
        return "video", video_frames
    if wave5_enc_frames is not None:
        return "wave5", wave5_enc_frames
    return None, None


class RecHealthTracker:
    """Stateful, guest-clock-driven tracker for recording phase and preview health."""

    def __init__(self, *,
                 start_stuck_s: float = START_STUCK_S,
                 stop_stuck_s: float = STOP_STUCK_S,
                 shoot6_stuck_s: float = SHOOT6_STUCK_S,
                 preview_freeze_s: float = PREVIEW_FREEZE_S,
                 preview_freeze_photo_s: float = PREVIEW_FREEZE_PHOTO_S):
        self._lock = threading.Lock()
        self.start_stuck_s = start_stuck_s
        self.stop_stuck_s = stop_stuck_s
        self.shoot6_stuck_s = shoot6_stuck_s
        self.preview_freeze_s = preview_freeze_s
        self.preview_freeze_photo_s = preview_freeze_photo_s
        self.reset()

    def reset(self) -> None:
        with self._lock:
            self._live_seen = False
            self._prev_phase = "unknown"
            self._phase_since_ns: int | None = None
            self._shoot6_since_ns: int | None = None
            self._last_ns: int | None = None
            self._producer_name: str | None = None
            self._last_producer: int | None = None
            self._last_advance_ns: int | None = None
            self._samples: deque[tuple[int, int]] = deque(maxlen=256)
            self._snapshot = self._unknown_snapshot(running=False, error="")

    @property
    def live_seen(self) -> bool:
        with self._lock:
            return self._live_seen

    @live_seen.setter
    def live_seen(self, value: bool) -> None:
        with self._lock:
            self._live_seen = bool(value)

    def snapshot(self) -> dict:
        with self._lock:
            return dict(self._snapshot, rec_words=dict(self._snapshot["rec_words"]))

    @staticmethod
    def _unknown_snapshot(*, running: bool, error: str) -> dict:
        fault = "telemetry_unavailable" if (running and error) else ""
        return {
            "rec_phase": "unknown",
            "preview_health": "unknown",
            "rec_fault": fault,
            "input_ready": False,
            "rec_stop_allowed": False,
            "rec": "",
            "rec_words": {},
            "preview_fps": None,
            "producer_frames": None,
            "producer_source": None,
        }

    def _reset_preview_baseline(self, producer_name: str | None,
                                count: int | None, vns: int | None) -> None:
        self._producer_name = producer_name
        self._last_producer = count
        self._last_advance_ns = vns
        self._samples.clear()
        if vns is not None and count is not None:
            self._samples.append((vns, count))

    def _classify_raw_phase(self, shoot: int, btn: int, active: int, flags: int) -> tuple[str, str]:
        """Classify instantaneous recording phase from the 4 guest words."""
        flag_rec = bool(flags & 0x10)
        if btn == 6 and active == 1 and flag_rec:
            return "recording", ""
        if btn == 0 and active == 0 and not flag_rec:
            self._live_seen = self._live_seen or (shoot == 8)
            return "idle", ""
        if btn >= 7 or (active == 1 and not flag_rec):
            return "stopping", ""
        if self._prev_phase == "recording":
            return "stopping", ""
        if btn in (1, 2, 3, 4, 5) or (flag_rec and active == 0):
            return "starting", ""
        return "starting", "rec_state_inconsistent"

    def _evaluate_preview(self, *, shoot: int, rec_phase: str, vns: int | None,
                          producer_name: str | None, count: int | None,
                          playback_active: bool, menu_open: bool,
                          mode_selector: str, photo_shutter_active: bool) -> tuple[str, str, float | None]:
        if playback_active or menu_open or (shoot == SHOOT_OFF and rec_phase == "idle"):
            self._reset_preview_baseline(producer_name, count, vns)
            return "non_lv", "", None
        if (shoot == SHOOT_LEAVING or not self._live_seen) and rec_phase == "idle":
            self._reset_preview_baseline(producer_name, count, vns)
            return "transition", "", None

        # The camera stops its live picture for several seconds while it finishes a clip.
        # A save that never ends is reported by the stop timeout, not as a frozen picture.
        if rec_phase == "stopping":
            self._reset_preview_baseline(producer_name, count, vns)
            return "transition", "", None

        if mode_selector == "photo" and photo_shutter_active:
            self._reset_preview_baseline(producer_name, count, vns)
            return "transition", "", None

        if producer_name is None or count is None:
            return ("transition" if shoot == 6 else "unknown"), "", None

        if vns is None:
            # Producer count exists without guest clock: detect counter reset, cannot measure stall time.
            self._producer_name = producer_name
            self._last_producer = count
            return ("transition" if shoot == 6 else "ok"), "", None

        # Producer switched (e.g. raw -> wave5) or legitimate counter reset on LV rebuild.
        if (producer_name != self._producer_name
                or self._last_producer is None
                or count < self._last_producer):
            self._reset_preview_baseline(producer_name, count, vns)
            return ("transition" if shoot == 6 else "ok"), "", None

        if count > self._last_producer:
            self._last_advance_ns = vns
        self._last_producer = count
        self._samples.append((vns, count))

        freeze_s = self.preview_freeze_photo_s if mode_selector == "photo" else self.preview_freeze_s
        rate_min_s = self.preview_freeze_photo_s if mode_selector == "photo" else RATE_WINDOW_MIN_S
        stall_s = (vns - self._last_advance_ns) / 1e9 if self._last_advance_ns is not None else 0.0

        # Compute rate over a >= rate_min_s window, plus recent recovery check.
        fps = None
        base = None
        for sample in reversed(self._samples):
            if (vns - sample[0]) / 1e9 >= rate_min_s:
                base = sample
                break
        if base is not None:
            dt = (vns - base[0]) / 1e9
            if dt > 0:
                fps = (count - base[1]) / dt

        recent_fps = None
        for sample in reversed(self._samples):
            if (vns - sample[0]) / 1e9 >= RECOVERY_WINDOW_S:
                dt_r = (vns - sample[0]) / 1e9
                if dt_r > 0:
                    recent_fps = (count - sample[1]) / dt_r
                break

        if fps is None and len(self._samples) >= 2:
            dt_all = (vns - self._samples[0][0]) / 1e9
            if dt_all > 0:
                fps = (count - self._samples[0][1]) / dt_all

        if stall_s >= freeze_s:
            return "frozen", "preview_frozen", round(fps, 3) if fps is not None else 0.0

        if base is not None and fps is not None:
            effective_fps = max(fps, recent_fps) if recent_fps is not None else fps
            if effective_fps < FROZEN_FPS:
                return "frozen", "preview_stalled", round(effective_fps, 3)
            if effective_fps < DEGRADED_FPS:
                return "degraded", "preview_degraded", round(effective_fps, 3)

        if shoot == 6 and rec_phase == "idle":
            return "transition", "", round(fps, 3) if fps is not None else None
        return "ok", "", round(fps, 3) if fps is not None else None

    def update(self, *,
               running: bool,
               telemetry_valid: bool,
               telemetry_error: str = "",
               shoot: int | None = None,
               btn: int | None = None,
               active: int | None = None,
               flags: int | None = None,
               virtual_ns: int | None = None,
               raw_frames: int | None = None,
               video_frames: int | None = None,
               wave5_enc_frames: int | None = None,
               wave5_enc_active: bool = False,
               playback_active: bool = False,
               menu_open: bool = False,
               mode_selector: str = "video",
               photo_shutter_active: bool = False,
               firmware_fault: str = "",
               encoder_fault: str = "",
               graphics_fault: str = "") -> dict:
        with self._lock:
            if not running or not telemetry_valid or None in (shoot, btn, active, flags):
                # Do not carry stale stall timers across a QMP outage or stop.
                self._last_ns = None
                self._phase_since_ns = None
                self._shoot6_since_ns = None
                self._reset_preview_baseline(None, None, None)
                snap = self._unknown_snapshot(
                    running=running,
                    error=telemetry_error or ("incomplete REC words" if running else ""),
                )
                self._snapshot = snap
                return dict(snap, rec_words=dict(snap["rec_words"]))

            # Handle guest clock rewind (e.g. snapshot restore).
            if virtual_ns is not None and self._last_ns is not None and virtual_ns < self._last_ns:
                self._phase_since_ns = None
                self._shoot6_since_ns = None
                self._reset_preview_baseline(None, None, None)
            if virtual_ns is not None:
                self._last_ns = virtual_ns

            raw_phase, phase_fault = self._classify_raw_phase(shoot, btn, active, flags)
            if raw_phase != self._prev_phase:
                self._phase_since_ns = virtual_ns
            elif self._phase_since_ns is None and virtual_ns is not None:
                self._phase_since_ns = virtual_ns

            phase_elapsed_s = (
                (virtual_ns - self._phase_since_ns) / 1e9
                if virtual_ns is not None and self._phase_since_ns is not None
                else 0.0
            )

            rec_phase = raw_phase
            rec_fault = phase_fault
            if raw_phase == "starting" and phase_elapsed_s >= self.start_stuck_s:
                rec_phase = "fault"
                rec_fault = "rec_start_stuck_state5" if btn == 5 else (phase_fault or "rec_start_stuck")
            elif raw_phase == "stopping" and phase_elapsed_s >= self.stop_stuck_s:
                rec_phase = "fault"
                rec_fault = "rec_stop_stuck"

            # Track a stuck live view transition (SHOOT==6 is LV transition, NOT REC_BTN==6).
            if raw_phase == "idle" and (shoot in (6, SHOOT_LEAVING) or not self._live_seen) and not playback_active and not menu_open:
                if self._shoot6_since_ns is None and virtual_ns is not None:
                    self._shoot6_since_ns = virtual_ns
                shoot6_elapsed_s = (
                    (virtual_ns - self._shoot6_since_ns) / 1e9
                    if virtual_ns is not None and self._shoot6_since_ns is not None
                    else 0.0
                )
            else:
                self._shoot6_since_ns = None
                shoot6_elapsed_s = 0.0

            producer_name, producer_count = _select_producer(
                raw_frames, video_frames, wave5_enc_frames, wave5_enc_active, rec_phase
            )
            preview_health, preview_fault, preview_fps = self._evaluate_preview(
                shoot=shoot,
                rec_phase=rec_phase,
                vns=virtual_ns,
                producer_name=producer_name,
                count=producer_count,
                playback_active=playback_active,
                menu_open=menu_open,
                mode_selector=mode_selector,
                photo_shutter_active=photo_shutter_active,
            )

            stuck_s = self.shoot6_stuck_s if self._live_seen else FIRST_LIVE_VIEW_S
            if shoot6_elapsed_s >= stuck_s and preview_health in ("frozen", "transition"):
                rec_phase = "fault"
                preview_health = "frozen"
                rec_fault = "shoot_transition_stuck"

            if not rec_fault and preview_fault:
                rec_fault = preview_fault

            self._prev_phase = raw_phase

            # Backward-compatible `rec` field:
            # Never report "recording" unless rec_phase == "recording" (btn==6 & active==1 & flags&0x10).
            # Never report "ready" when preview is frozen/degraded or rec_phase is fault.
            if rec_phase == "fault" or preview_health in ("frozen", "degraded"):
                compat_rec = "fault"
            elif rec_phase in ("starting", "recording", "stopping"):
                compat_rec = rec_phase
            elif rec_phase == "idle":
                if not self._live_seen or shoot == 6 or preview_health == "transition":
                    compat_rec = "wait"
                else:
                    compat_rec = "ready"
            else:
                compat_rec = ""

            any_hw_fault = bool(firmware_fault or encoder_fault or graphics_fault)
            input_ready = (
                running
                and telemetry_valid
                and not any_hw_fault
                and not rec_fault
                and rec_phase == "idle"
                and self._live_seen
                and shoot == 8
                and preview_health == "ok"
            )

            stop_allowed = rec_stop_allowed_from_words(btn, active, flags, rec_phase)

            snap = {
                "rec_phase": rec_phase,
                "preview_health": preview_health,
                "rec_fault": rec_fault,
                "input_ready": input_ready,
                "rec_stop_allowed": stop_allowed,
                "rec": compat_rec,
                "rec_words": {"shoot": shoot, "btn": btn, "active": active, "flags": flags},
                "preview_fps": preview_fps,
                "producer_frames": producer_count,
                "producer_source": producer_name,
            }
            self._snapshot = snap
            return dict(snap, rec_words=dict(snap["rec_words"]))
