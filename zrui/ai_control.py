# SPDX-License-Identifier: GPL-2.0-or-later
"""Deterministic AI-facing control layer for zrui.

Every action is: apply input -> wait until the scanout reflects it -> wait
until the scanout is stable -> report what is now on screen. This is what a
model needs to click through native menus reliably instead of firing taps
blindly. Menu focus/tab detection reads the same pixel bands as the probe
harness (tools/zr/zr_key_sequence.py menu_focus_matches / menu_tab_matches).
"""
from __future__ import annotations

import json
import os
from contextlib import contextmanager, nullcontext
from contextvars import Context, ContextVar
from math import isfinite
import re
import struct
import sys
import threading
import time
import zlib

W, H = 1280, 800
KEY_HOLD_S = 0.15          # navigate() compatibility; press() is adaptive
PRESS_MAX_S = 1.2          # adaptive press: hold until the LCD reacts, at most this long
# Arrow keys auto-repeat in the firmware: measured on c200 (WB Choose color temperature,
# load ~19) a 0.3/0.45 s hold steps once, 0.6 s twice, 1.0 s nine times. Arrows are held
# at least ARROW_MIN_S (sampled reliably) and at most ARROW_MAX_S (below the repeat).
REPEAT_KEYS = {"up", "down", "left", "right"}
ARROW_MIN_S = 0.15
ARROW_MAX_S = 0.35
# The repeat runs on guest time. An idle menu can run faster than real time (1.4x measured),
# then 0.35 host seconds are half a guest second and the row steps twice.
ARROW_GUEST_MAX_S = 0.25
FINE_QUIET = 0.0003        # "anything changed at all" (a single digit / small cursor), for `changed`
SETTLE_S = 0.35            # screen unchanged for this long => settled
CHANGE_TIMEOUT_S = 2.0     # max wait for the first visible reaction
SETTLE_TIMEOUT_S = 6.0     # max wait for the screen to stop changing
# A minimum frame count protects a slow guest from premature retries. Neither
# a late reaction nor a lack of composed frames extends the operation deadline.
REACT_FRAMES = 12
SETTLE_FRAMES = 4
MENU_OPEN_WAIT_S = 6.0     # MENU press: wait this long (and >= 3*REACT_FRAMES frames) before pressing again
# Stock C2.00 stops the live view first: measured 35 composed frames and 23 to 41 s on a
# busy Mac. An earlier second press closes the menu that is just opening.
MENU_OPEN_FRAMES = 72
MENU_OPEN_LIMIT_S = 120.0


# 19 is coprime to both the channel count and the row stride. Even a 12x12
# outline two pixels thick changes at least three samples of a single channel.
STEP = 19
QUIET = 0.005              # <0.5 % of samples changed => "same screen" (live LV readouts tolerated)

_deadline = ContextVar("ai_deadline", default=None)
_strict = ContextVar("ai_strict", default=False)
_generation = ContextVar("ai_generation", default=None)


def _end(seconds: float) -> float:
    seconds = float(seconds)
    if not isfinite(seconds) or not 0 <= seconds <= threading.TIMEOUT_MAX:
        raise ValueError("timeout must be a non-negative finite duration")
    end = time.monotonic() + seconds
    parent = _deadline.get()
    return min(end, parent) if parent is not None else end


def _check_time(phase: str) -> None:
    end = _deadline.get()
    if end is not None and time.monotonic() >= end:
        raise TimeoutError(f"AI deadline expired during {phase}")


def _hold(seconds: float) -> None:
    """Only for requested durations and physical contact timing."""
    end = _deadline.get()
    if end is not None and (left := end - time.monotonic()) < seconds:
        if left > 0:
            time.sleep(left)
        raise TimeoutError("AI deadline expired during hold")
    time.sleep(seconds)


def _signature(rgb: bytes) -> bytes:
    return rgb[::STEP]


# Compare whole blocks in the standard-library-only launcher. Two bytes
# per lane leave room for a signed difference without borrowing from the
# next lane. For any byte delta, 512 - 25 +/- delta is in [232, 742].
# Bit 9 is set in either sum exactly when |delta| >= 25.
_BLOCK = 1024
_BYTES = int.from_bytes(b"\xff\0" * (_BLOCK // 2), "little")
_BIAS = int.from_bytes(b"\xe7\x01" * (_BLOCK // 2), "little")
_BIT9 = int.from_bytes(b"\0\x02" * (_BLOCK // 2), "little")


def _changed_lanes(x, y):
    a = int.from_bytes(x, "little")
    b = int.from_bytes(y, "little")
    even = (a & _BYTES) - (b & _BYTES)
    odd = ((a >> 8) & _BYTES) - ((b >> 8) & _BYTES)
    return (((_BIAS + even) | (_BIAS - even)) & _BIT9,
            ((_BIAS + odd) | (_BIAS - odd)) & _BIT9)


def _differs(a: bytes | None, b: bytes | None, quiet: float = QUIET) -> bool:
    if a is None or b is None or len(a) != len(b):
        return True
    if a == b:
        return False
    # Skip unchanged blocks in C. Stop counting as soon as the answer is
    # known. A few neighbouring points can be a small AF frame even if only
    # one colour channel changed. Keep this fine test separate from settling
    # so a live readout cannot keep a stationary menu awake.
    fine = quiet == FINE_QUIET and len(a) == (3 * W * H + STEP - 1) // STEP
    limit = quiet * len(a)
    recent = []
    changed = 0
    for offset in range(0, len(a), _BLOCK):
        x, y = a[offset:offset+_BLOCK], b[offset:offset+_BLOCK]
        if x == y:
            continue
        even, odd = _changed_lanes(x, y)
        changed += even.bit_count() + odd.bit_count()
        if changed > limit:
            return True
        if fine and (even or odd):
            # Inspect locations only on sparse differences.
            for i, (left, right) in enumerate(zip(x, y), offset):
                if abs(left - right) <= 24:
                    continue
                row, col = divmod(i * STEP // 3, W)
                recent = [(r, c) for r, c in recent if row - r <= 24]
                if sum(abs(col - c) <= 24 for _, c in recent) >= 2:
                    return True
                recent.append((row, col))
    return False


def _menu_like(c) -> bool:
    r, g, b = c
    return r > 100 and g > 90 and b < 120 and r > g and g > 2 * b


def _px(rgb: bytes, x: int, y: int):
    o = (y * W + x) * 3
    return rgb[o], rgb[o + 1], rgb[o + 2]


def _tab_colored(c) -> bool:
    """Active-tab fill (green, blue, brown My Menu, ...): clearly not the grey (43,43,43) strip, not white."""
    return max(abs(v - 43) for v in c) > 30 and min(c) < 200 and not _menu_like(c)


def _row_highlight(rgb: bytes, row: int, *, bright: bool = False) -> bool:
    # The caption can cross x=600 (Count-up method). Use the same fill
    # samples and quorum for locating the bar and checking its brightness.
    pixels = (_px(rgb, x, 144 + 96 * row) for x in range(1170, 1190, 2))
    if sum(_menu_like(c) and (not bright or c[0] > 220) for c in pixels) < 8:
        return False
    if bright:
        # A bright right edge alone can survive a partial redraw. Sample
        # along the row in each third, leaving room for icons and text.
        gap = 0
        for left in (200, 520, 840):
            hits = 0
            for x in range(left, left + 320, 16):
                c = _px(rgb, x, 144 + 96 * row)
                if _menu_like(c) and c[0] > 220:
                    hits += 1
                    gap = 0
                else:
                    # Two separate FOCUS buttons can pass all three counts.
                    # Reject a whole blank third even across sample boundaries.
                    gap += 1
                    if gap == 20:
                        return False
            if hits < 5:
                return False
    return True


def menu_state(rgb: bytes) -> dict:
    """Native menu state from LCD pixels.

    Left tab strip: the active tab is yellow while the cursor is on the strip
    (focus 'tabs') and filled with the tab's own colour (green, blue, ...)
    while the cursor is in the item list (focus 'list'). The list highlight is yellow on visible row 0..6 (y = 144 + 96*row).
    """
    none = {"menu_open": False, "focus": None, "tab": None, "row": None}
    if len(rgb) != W * H * 3:
        return none
    yellow = [t for t in range(7)
              if all(_menu_like(_px(rgb, x, 60 + 112 * t)) for x in range(52, 68, 2))]
    green = [t for t in range(7)
             if all(_tab_colored(_px(rgb, x, 60 + 112 * t)) for x in range(52, 68, 2))]
    rows = [r for r in range(7) if _row_highlight(rgb, r)]
    if len(yellow) == 1 and not green:
        # full-width option lists (e.g. g2 Zoom control) have their highlight across
        # the tab strip: report the row too so list_top() can see wrapping
        return {"menu_open": True, "focus": "tabs", "tab": yellow[0],
                "row": rows[0] if len(rows) == 1 else None}
    if len(green) == 1 and not yellow:
        # Dark mountain ridges can leave just the sky looking like a
        # VIDEO tab. Audio can likewise mimic My Menu. Without a row
        # highlight, require the neutral background of inactive tabs.
        if not rows:
            inactive = [_px(rgb, 56, 60 + 112*t) for t in range(7) if t != green[0]]
            if sum(all(abs(c - 43) <= 5 for c in pixel) for pixel in inactive) < 4:
                return none
        return {"menu_open": True, "focus": "list", "tab": green[0],
                "row": rows[0] if len(rows) == 1 else None}
    return {**none, "row": rows[0] if len(rows) == 1 else None}


def png(rgb: bytes, w: int = W, h: int = H, scale: int = 1) -> bytes:
    """Stdlib PNG encoder (zrui runs under -I without Pillow); integer downscale."""
    if scale > 1:
        rows = []
        for y in range(0, h, scale):
            line = rgb[y * w * 3:(y + 1) * w * 3]
            rows.append(b"".join(line[x * 3:x * 3 + 3] for x in range(0, w, scale)))
        w, h = (w + scale - 1) // scale, (h + scale - 1) // scale
        raw = b"".join(b"\x00" + r for r in rows)
    else:
        raw = b"".join(b"\x00" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 3)) + chunk(b"IEND", b""))


def _red_count(rgb: bytes, x0: int, x1: int, y0: int, y1: int, rmin: int = 180, gmax: int = 110) -> int:
    n = 0
    for y in range(y0, y1, 2):
        row = y * W * 3
        for x in range(x0, x1, 2):
            r, g, b = rgb[row + x * 3], rgb[row + x * 3 + 1], rgb[row + x * 3 + 2]
            if r > rmin and g < gmax and b < gmax:
                n += 1
    return n


def is_recording(rgb: bytes | None) -> bool:
    """VIDEO live view: red REC dot left of the "REC" label (top left)."""
    return bool(rgb) and len(rgb) >= W * 110 * 3 and _red_count(rgb, 100, 160, 10, 55, 200, 90) > 40


TC_BOX = (180, 390, 755, 795)  # alternate display bottom strip: the "TC ..." field (record time "00m00s" when TC is off)
STOCK_TC_LABEL = (344, 392, 14, 48)  # stock C2.00: "TC" before the timecode, top centre


def lv_tc_state(rgb: bytes | None) -> str:
    """Alternate display TC field: 'dashes' = red box "TC --:--:--:--" (timecode on, no time source; it blinks,
    so the OFF phase reads 'blank'), 'valid' = white text (a timecode or the record time), 'blank'."""
    if not rgb or len(rgb) < W * H * 3:
        return "blank"
    # Stock draws the field at the top; its label turns into a red box (177, 68, 63) without a source.
    if _red_count(rgb, *STOCK_TC_LABEL, 150, 90) >= 150:
        return "dashes"
    x0, x1, y0, y1 = TC_BOX
    red = _red_count(rgb, x0, x1, y0, y1, 150, 90)
    white = 0
    for y in range(y0, y1, 2):
        row = y * W * 3
        for x in range(x0, x1, 2):
            if rgb[row + x * 3] > 150 and rgb[row + x * 3 + 1] > 150 and rgb[row + x * 3 + 2] > 150:
                white += 1
    return "dashes" if red > 300 else "valid" if white > 60 else "blank"


def toggle_on(rgb: bytes | None, row: int | None):
    """ON/OFF switch of a menu row (knob x 1030..1044, black body at x 1050): yellow = ON, grey = OFF, None = no switch."""
    if not rgb or row is None or len(rgb) < W * H * 3:
        return None
    y = 144 + 96 * row
    knob = [_px(rgb, x, y) for x in (1030, 1037, 1044)]
    if max(_px(rgb, 1050, y)) > 30:        # the switch body right of the knob is black
        return None
    if all(_menu_like(c) for c in knob):
        return True
    if all(60 <= v <= 95 for c in knob for v in c):
        return False
    return None


@contextmanager
def _selector_pdaf(machine, mode):
    """Diagnostic only. Suspend synthetic AF stats during the PHOTO transition."""
    if mode != "photo" or os.getenv("ZRUI_PAUSE_SELECTOR_PDAF") != "1":
        yield False
        return
    qmp = machine.qmp
    prop = {"path": "/machine", "property": "zr-pdaf-model"}
    if not qmp.cmd("qom-get", prop):
        yield False
        return
    proc = getattr(machine, "proc", None)

    def restore():
        if machine.qmp is not qmp or getattr(machine, "proc", None) is not proc:
            return
        qmp.cmd("qom-set", {**prop, "value": True})
        if not qmp.cmd("qom-get", prop):
            raise RuntimeError("Could not restore the PDAF model")

    def cleanup():
        try:
            restore()
        except (RuntimeError, OSError, EOFError) as exc:
            print(f"zrui: PDAF restoration failed: {exc}", file=sys.stderr, flush=True)

    try:
        qmp.cmd("qom-set", {**prop, "value": False})
        yield True
    finally:
        try:
            restore()
        except TimeoutError:
            # The input request has expired. Restore only the original
            # monitor's diagnostic flag outside the expired QMP context.
            threading.Thread(target=Context().run, args=(cleanup,), name="pdaf-restore", daemon=True).start()
            raise


class Unsupported(RuntimeError):
    """The loaded firmware has no GUI path for this action. Raised before any input is sent."""


# C2.00 settings and playback state.
CODEC_WORD = 0xa04097460        # Video file type: 2 H.265 8-bit, 3 H.265 10-bit, 6 N-RAW, 7 R3D NE
RECORD_TC_WORD = 0xa04097518    # Record timecodes: 0 On, 2 Off
UI_OBJECT_WORD = 0xa0350dcd8    # active UI object, PLAYBACK_OBJECT while PLAY is open
PLAYBACK_OBJECT = 0xa02854000
PLAYBACK_STATE = 0xa028540d0
class AIControl:
    RECIPE_WAIT_S = 900.0  # default total budget, including the queue

    def __init__(self, machine):
        self.m = machine
        # Interleaved boot presets, settings saves and recipes break one another.
        self.recipe_lock = threading.RLock()
        self.recipe_owner = ""
        self._cache_lock = threading.Lock()
        self._sig_entry = self._diff_entry = None
        self._counts = dict(signature_hits=0, signature_misses=0, diff_hits=0, diff_misses=0,
                            photo_catalog_reads=0, photo_idle_skips=0)

    @property
    def deadline(self) -> float | None:
        return _deadline.get()

    hold = staticmethod(_hold)

    @classmethod
    def request_budget(cls, op: str, body: dict):
        """A caller's explicit timeout always wins. Preserve long requested holds."""
        if body.get("timeout") is not None:
            return float(body["timeout"])
        if op == "record":
            return 90.0 + min(3600.0, max(0.0, float(body.get("seconds") or 0)))
        if op in ("photo_series", "photo-series"):
            count = max(1, min(int(body.get("count", 5)), 50))
            return cls.RECIPE_WAIT_S + count * (min(300.0, float(body.get("wait_file", 90.0))) +
                                                max(0.0, float(body.get("gap", 1.5))))
        return {"wait": SETTLE_TIMEOUT_S, "press": 60.0, "playback": 90.0,
                "touch": 90.0, "dial": 90.0, "mode": MENU_OPEN_LIMIT_S}.get(op, cls.RECIPE_WAIT_S)

    def _epoch(self):
        # The same port, run name and frame sequence can all recur on restart.
        return (getattr(self.m, "boot_id", None), getattr(self.m, "run_id", None),
                getattr(self.m, "generation", None), getattr(self.m, "proc", None),
                getattr(self.m, "media_generation", 0))

    def _check_epoch(self, *, releasing=False):
        epoch = _generation.get()
        if epoch is not None:
            current = self._epoch()
            if epoch[:-1] != current[:-1]:
                raise RuntimeError("camera restarted during AI operation")
            # A card swap invalidates the observation. The same QEMU still
            # owns the physical contact, so release it before raising.
            if not releasing and epoch[-1] != current[-1]:
                raise RuntimeError("card changed during AI operation")

    @contextmanager
    def operation(self, timeout=None, strict=None):
        """One absolute budget for queueing, readiness, inputs and observation.

        Nested calls may shorten their local wait, never extend the parent.
        QMP and the LCD watcher use the same monotonic clock. Strict commands
        disable automatic repair, repeated input and guest RAM workarounds.
        """
        if strict is not None and not isinstance(strict, bool):
            raise ValueError("strict must be a boolean")
        self._check_epoch()
        end = _deadline.get() if timeout is None else _end(timeout)
        strict = _strict.get() or strict or os.environ.get("ZRUI_AI_STRICT") == "1"
        qmp = getattr(self.m, "qmp", None)
        deadline = getattr(type(qmp), "deadline", None)
        clock = qmp.deadline(end) if end is not None and deadline else nullcontext()
        tick = _deadline.set(end)
        policy = _strict.set(strict)
        generation = _generation.set(self._epoch())
        try:
            with clock:
                yield
        finally:
            _generation.reset(generation)
            _strict.reset(policy)
            _deadline.reset(tick)

    def cache_stats(self) -> dict:
        with self._cache_lock:
            return dict(self._counts, enabled=os.environ.get("ZR_PERF_CACHE") != "0")

    def _signature(self, seq, rgb):
        if not rgb:
            return None
        # At most one immutable LCD buffer plus the latest signatures.
        key = self._epoch(), seq
        enabled = os.environ.get("ZR_PERF_CACHE") != "0" and isinstance(rgb, bytes)
        with self._cache_lock:
            cached = self._sig_entry
            if enabled and cached and cached[0] == key and cached[1] is rgb:
                self._counts["signature_hits"] += 1
                return cached[2]
            self._counts["signature_misses"] += 1
            if not enabled or (cached and cached[0][0] != key[0]):
                self._diff_entry = None
            sig = _signature(rgb)
            self._sig_entry = (key, rgb, sig) if enabled else None
            return sig

    def _differs(self, a, b, quiet=QUIET):
        epoch = self._epoch()
        enabled = os.environ.get("ZR_PERF_CACHE") != "0" and isinstance(a, bytes) and isinstance(b, bytes)
        with self._cache_lock:
            cached = self._diff_entry
            if enabled and cached and cached[0] == epoch and cached[1] is a and cached[2] is b:
                if quiet in cached[3]:
                    self._counts["diff_hits"] += 1
                    return cached[3][quiet]
            else:
                cached = (epoch, a, b, {})
            self._counts["diff_misses"] += 1
            differs = _differs(a, b, quiet)
            if quiet in (QUIET, FINE_QUIET):
                cached[3][quiet] = differs
            self._diff_entry = cached if enabled else None
            return differs

    # ---- frames -------------------------------------------------------
    def _frame(self):
        with self.m.frame_cond:
            self._check_epoch()
            return self.m.frame_seq, self.m.frame_rgb

    def _composed(self) -> int:
        """Composed LCD frames (also the identical ones frame_seq skips)."""
        total = getattr(self.m, "composed_frames", 0)
        return total if isinstance(total, int) else 0

    def _visible(self, seq=None):
        """A uniform transition screen is not evidence of live view or PLAY."""
        now, rgb = self._frame()
        if (seq is not None and now != seq) or not rgb or len(rgb) != 3 * W * H:
            return False
        # Sample each component separately to exclude solid coloured fills.
        return any(max(channel) - min(channel) > 24 for channel in (rgb[i::3*449] for i in range(3)))

    def _progress(self, after, end, *, changed_only=False):
        """Wait for LCD progress without missing an event between test and wait."""
        epoch = self._epoch()
        with self.m.frame_cond:
            def progressed():
                self._check_epoch()
                if epoch != self._epoch():
                    raise RuntimeError("camera restarted during LCD wait")
                return (self.m.frame_seq if changed_only else self._composed()) != after
            self.m.frame_cond.wait_for(progressed, max(0.0, end - time.monotonic()))
            return self.m.frame_seq, self.m.frame_rgb, self._composed()

    def _clock_sample(self):
        clock = getattr(self.m, "ai_clock", None)
        if isinstance(clock, tuple) and clock[0] == getattr(self.m, "run_id", None):
            return clock
        return None

    def _wait_info(self, clock, frames, changes):
        # Reuse the background clock samples only for diagnostics, never to
        # establish an assertion. A stale sample cannot prove an idle guest.
        latest = self._clock_sample()
        info = {"composed_delta": frames, "image_changes": changes}
        speed = None
        if clock and latest and latest[1] > clock[1] and latest[2] >= clock[2]:
            guest = (latest[2] - clock[2]) / 1e9
            speed = guest / (latest[1] - clock[1])
            info.update(guest_delta_s=round(guest, 4), speed_ratio=round(speed, 4))
        if getattr(self.m, "state", None) == "paused" or speed == 0:
            progress = "guest_idle"
        elif speed is not None and 0 < speed < 0.5 and frames < REACT_FRAMES:
            progress = "slow_host"
        elif not frames:
            progress = "no_scanout" if speed is not None else "unknown"
        else:
            progress = "lcd_changing" if changes else "lcd_static"
        return dict(info, progress=progress)

    def wait_stable(self, change_from: bytes | None = None,
                    change_timeout: float = CHANGE_TIMEOUT_S,
                    settle: float = SETTLE_S, timeout: float = SETTLE_TIMEOUT_S,
                    *, fine=False, require=None, allow_live=False) -> dict:
        """Observe the reaction, a guest predicate and LCD stability concurrently.

        Four composed frames AND the quiet interval are required. No number
        of notifications or lack of guest progress increases the deadline.
        """
        t0 = time.monotonic()
        end = _end(timeout)
        react_end = min(end, _end(change_timeout))
        epoch, clock = self._epoch(), self._clock_sample()
        with self.m.frame_cond:
            self._check_epoch()
            seq, rgb, start = self.m.frame_seq, self.m.frame_rgb, self._composed()
        if not rgb:
            raise RuntimeError("no scanout frame yet (is the camera running?)")
        total = quiet_at = start
        stable_since = t0
        changes = 0
        seen = stable_sig = None
        changed = change_from is None
        small = False
        confirmed = require is None
        next_check = first_confirmed = t0
        confirmed_changes = 0
        while True:
            if epoch != self._epoch():
                raise RuntimeError("camera restarted during LCD wait")
            if seen != seq:
                seen = seq
                sig = self._signature(seq, rgb)
                if stable_sig is None or self._differs(sig, stable_sig):
                    if stable_sig is not None:
                        changes += 1
                        stable_since, quiet_at = time.monotonic(), total
                    stable_sig = sig
                if not changed:
                    changed = self._differs(sig, change_from)
                    if fine and not changed and self._differs(sig, change_from, FINE_QUIET):
                        changed = small = True
                        stable_since, quiet_at = time.monotonic(), total
            now = time.monotonic()
            quiet = total - quiet_at >= SETTLE_FRAMES and now - stable_since >= settle
            reacted = changed or (now >= react_end and total - start >= REACT_FRAMES)
            live = (allow_live and changed and confirmed and changes - confirmed_changes >= SETTLE_FRAMES
                    and now - first_confirmed >= settle)
            if require is not None and now < end and (now >= next_check or (confirmed and (quiet or live))):
                matched = require()
                now = time.monotonic()
                if matched and not confirmed:
                    first_confirmed, confirmed_changes = now, changes
                confirmed = matched
                next_check = now + 0.2
            if (quiet or live) and reacted and confirmed and now < end:
                # The guest predicate may have waited on QMP while another
                # frame arrived. Verify the newest LCD before returning.
                if require is not None and self._frame()[0] != seq:
                    seq, rgb, total = self._progress(total, now)
                    continue
                reason = "lcd_active" if not quiet else "stable" if changed else "no_reaction"
                break
            if now >= end:
                reason = "guest_unconfirmed" if not confirmed else "timeout"
                break
            wake = end
            if not changed and now < react_end:
                wake = min(wake, react_end)
            if total - quiet_at >= SETTLE_FRAMES and now < stable_since + settle:
                wake = min(wake, stable_since + settle)
            if require is not None:
                # The guest can change its UI object without repainting.
                wake = min(wake, next_check)
            seq, rgb, total = self._progress(total, wake)
        self._check_epoch()
        return {"changed": changed, "stable": quiet, "wait_reason": reason,
                "waited_s": round(time.monotonic() - t0, 3), "frame_seq": seq,
                "composed_frames": total, "boot_id": epoch[0], "run_id": epoch[1], "media_generation": epoch[-1],
                **({"small_change": True} if small else {}),
                **({"guest_confirmed": confirmed and reason not in ("timeout", "guest_unconfirmed")}
                   if require is not None else {}),
                **self._wait_info(clock, total - start, changes), **menu_state(rgb)}

    def await_state(self, pred, timeout: float = MENU_OPEN_WAIT_S, frames: int = 3 * REACT_FRAMES,
                    limit: float | None = None) -> dict:
        """Observe the current LCD. Only an explicit limit permits a longer frame window."""
        end = _end(timeout if limit is None else limit)
        reaction, c0 = min(end, _end(timeout)), self._composed()
        while True:
            total = self._composed()
            r = self.state()
            now = time.monotonic()
            if pred(r) or now >= end or (now >= reaction and total - c0 >= frames):
                return r
            if isinstance(getattr(self.m, "frame_cond", None), threading.Condition):
                if now < reaction:
                    self._progress(r["frame_seq"], reaction, changed_only=True)
                else:
                    self._progress(total, end)
            else:  # Frame providers without notifications.
                self.wait_stable(change_timeout=0.3, timeout=min(1.0, end - now))

    # ---- actions ------------------------------------------------------
    BOOT_S = 12.0           # native UI accepts keys reliably only after the boot LV settles

    def ready(self, timeout: float = 60.0) -> None:
        """Wait for a live LCD after boot, including identical composed frames."""
        end, epoch = _end(timeout), self._epoch()
        while time.monotonic() < end:
            self._check_epoch()
            if epoch != self._epoch():
                raise RuntimeError("camera restarted during readiness check")
            # The launch path holds machine.lock while preparing a card.
            # Read just the boot clock here, without queueing on status_dict.
            state = self.m.state
            if state in ("off", "stopped"):
                detail = getattr(self.m, "detail", "")
                raise RuntimeError("camera is off (use zr_power start)" +
                                   (f": {detail}" if detail else ""))
            age = 0
            if state == "running":
                started = getattr(self.m, "started_at", None)
                if started is None:
                    st = self.m.status_dict()
                    age = st.get("settled_s", st.get("uptime_s")) or 0
                elif started:
                    age = time.monotonic() - started + self.m.snapshot.get("ran_s", 0)
            c0 = self._composed()
            if state == "running" and age >= self.BOOT_S:
                _, rgb, total = self._progress(c0, min(end, time.monotonic() + 0.5))
                if (total > c0 and rgb and self._epoch() == epoch and
                        self.m.state == "running" and time.monotonic() < end):
                    return
            else:
                # Power changes need not coincide with a rendered LCD.
                with self.m.frame_cond:
                    delay = max(0.0, min(0.5, end - time.monotonic(), self.BOOT_S - age))
                    self.m.frame_cond.wait_for(lambda: self.m.state != state or self._epoch() != epoch, delay)
        raise TimeoutError(f"camera not ready within operation budget (state {self.m.state})")

    def _guest_s(self) -> float | None:
        """Guest time in seconds, None when the machine does not report it."""
        try:
            raw = self.m.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-timer-state"})
            return json.loads(raw)["virtual_ns"] / 1e9
        except TimeoutError:
            raise
        except (AttributeError, KeyError, OSError, RuntimeError, TypeError, ValueError):
            return None

    def _delivered(self):
        """A queue insertion alone does not mean that QEMU saw the contact."""
        wait = getattr(type(self.m), "wait_keys", None)
        if wait:
            return self.m.wait_keys(_end(30.0))
        return None

    def _report_start(self, key=None):
        if _strict.get():
            held = getattr(self.m, "held_keys", None)
            if held and (key is None or key in held):
                raise RuntimeError("requested contact already held, no key sent")
            return getattr(self.m, "key_reports_sent", None)
        return None

    @staticmethod
    def _reports(initial, reports):
        if isinstance(initial, int) and reports != list(range(initial + 1, initial + len(reports) + 1)):
            raise RuntimeError(f"unconfirmed input reports: started at {initial}, received {reports}")
        return reports

    def _key_up(self, key):
        self._check_epoch(releasing=True)
        # Always enqueue the release, even if the operation timed out.
        self.m.handle_key(key, "up")
        self._check_epoch()
        _check_time("key release")
        return self._delivered()

    def press(self, key: str, hold: float | None = None, *, timeout=None, strict=None) -> dict:
        """A single down/up pair. Hold the delivered key until the LCD reacts."""
        with self.operation(timeout=60.0 if timeout is None else timeout, strict=strict):
            self.ready()
            seq, rgb = self._frame()
            before = self._signature(seq, rgb)
            arrow = key in REPEAT_KEYS and hold is None
            initial = self._report_start(key)
            _check_time("key press")
            self.m.handle_key(key, "down")
            try:
                down_report = self._delivered()
                g0 = self._guest_s() if arrow else None
                t0 = time.monotonic()
                if hold is not None and hold > PRESS_MAX_S:
                    _hold(min(hold, 10.0))
                else:
                    minimum = hold if hold else (ARROW_MIN_S if arrow else 0.08)
                    limit = _end(ARROW_MAX_S if arrow else PRESS_MAX_S)
                    while (now := time.monotonic()) < limit:
                        # Idle menus can be faster than wall time. Do not let
                        # a late redraw turn an intended step into auto-repeat.
                        if g0 is not None:
                            guest = self._guest_s()
                            if guest is not None and guest - g0 >= ARROW_GUEST_MAX_S:
                                break
                        if now - t0 >= minimum and rgb and self._differs(self._signature(seq, rgb), before):
                            break
                        wake = min(limit, now + 0.05) if arrow else limit
                        if now < t0 + minimum:
                            wake = min(wake, t0 + minimum)
                        seq, rgb, _ = self._progress(seq, wake, changed_only=True)
                held = time.monotonic() - t0
            finally:
                up_report = self._key_up(key)
            reports = self._reports(initial, [down_report, up_report])
            res = self.wait_stable(change_from=before, change_timeout=0.8, fine=True)
            res.update(key=key, held_s=round(held, 3), key_reports=reports)
            return res

    def navigate(self, keys: list[str], hold: float | None = None) -> dict:
        steps = []
        for k in keys:
            r = self.press(k, hold)
            steps.append({k2: r[k2] for k2 in ("key", "changed", "stable", "menu_open", "focus", "tab", "row",
                                               "wait_reason", "key_reports", "frame_seq") if k2 in r})
        final = self.state()
        return {"steps": steps, **final}

    def mode(self, mode: str) -> dict:
        """Use the native menu for selector changes unless strict mode is requested."""
        self.ready()
        if mode not in ("photo", "video"):
            raise ValueError("mode must be 'photo' or 'video'")
        def direct(**kw):
            r = self.wait_stable(**kw)
            if _strict.get():
                r["guest_confirmed"] = False
            return {**r, "mode_selector": mode, "via_menu": False}

        if self.m.status_dict().get("mode_selector") == mode:
            return direct()
        if _strict.get():
            before = self._signature(*self._frame())
            self.m.set_selector_mode(mode)
            return direct(change_from=before, change_timeout=3.0, timeout=20.0)
        self.menu_open()
        before = self._signature(*self._frame())
        with _selector_pdaf(self.m, mode) as paused:
            self.m.set_selector_mode(mode)
            # Allow the new menu to be rendered before sending a key. The
            # selector value itself changes before the guest has seen it.
            state = self.wait_stable(change_from=before, change_timeout=1.5)
            if state["menu_open"]:
                self.menu_close()
            r = self.wait_stable(change_timeout=0.5, timeout=10.0)
        if paused:
            r["selector_pdaf_paused"] = True
        r.update(mode_selector=mode, via_menu=True)
        return r

    # P11: C2.00 PHOTO shooting state machine (CAPSVC, 0x41169288) state word.
    # 8 = live view ready; 0xa/0xb = menu/AF transition, 0xd/0xe/0xf = capture.
    # A full press outside state 8 can crash CAPSVC (data abort 0x4116553c).
    SHOOT_STATE_ADDR = 0xa03f0a4d4

    def shoot_state(self) -> int | None:
        if getattr(self.m, "c200", False) is True:
            return self._read(self.SHOOT_STATE_ADDR)
        try:
            out = self.m.hmp(f"xp /1wx {self.SHOOT_STATE_ADDR:#x}")
            m = re.search(r":\s+0x([0-9a-f]+)", out)
            return int(m.group(1), 16) if m else None
        except Exception:  # noqa: BLE001
            return None

    def wait_shoot_ready(self, timeout: float) -> int | None:
        with self.operation(timeout=timeout):
            while True:
                total = self._composed()
                state = self.shoot_state()
                now = time.monotonic()
                if state in (8, None) or now >= self.deadline:
                    return state
                self._progress(total, min(self.deadline, now + 0.25))

    # P11: [0xa03f0cf48] = current still-capture object, set at 0x41182084 on a full
    # press and never cleared. On the next press the UI request (0x411bdd34 ->
    # 0x411653bc -> handler 0x41165468) can run before the new object is set; it
    # then reads +0xa58 of the previous, already released object (NULL -> CAPSVC
    # data abort 0x4116553c). C1.11 has the same code but the set wins the race.
    # Test-tool workaround (host write to guest RAM, ZRUI_PHOTO_CLEAR_STALE=1 opt-in):
    # drop the stale pointer before a press in state 8.
    CAPTURE_OBJ_PTR = 0xa03f0cf48

    def _clear_stale_capture(self) -> None:
        try:
            ptr = int.from_bytes(self.m.mem_read(self.CAPTURE_OBJ_PTR, 8), "little")
            if not ptr or not (0xa00000000 <= ptr < 0xa40000000):
                return
            # Called only in shooting state 8 (no capture in flight): the object is
            # the previous, finished capture and is released around the next press
            # (+0xa58 may still look valid here), so drop the pointer unconditionally.
            self.m.mem_write(self.CAPTURE_OBJ_PTR, bytes(8))
            self.stale_capture_clears = getattr(self, "stale_capture_clears", 0) + 1
        except Exception:  # noqa: BLE001
            pass

    def shutter(self, full: bool = True, hold: float = 0.6, *, half_first=None,
                timeout=None, strict=None) -> dict:
        """One exposure. Full always includes the physical half contact."""
        with self.operation(timeout=timeout, strict=strict):
            return self._shutter(full, hold, half_first)

    def _shutter(self, full, hold, half_first):
        if half_first is not None and not isinstance(half_first, bool):
            raise ValueError("half_first must be a boolean")
        self.ready()
        state_before = None
        if full and self.m.status_dict().get("mode_selector") == "photo":
            state_before = self.wait_shoot_ready(float(os.environ.get("ZRUI_SHUTTER_WAIT", "90")))
            if (state_before is not None or _strict.get() or getattr(self.m, "c200", False) is True) and state_before != 8:
                raise RuntimeError(f"PHOTO busy (state {state_before}), shutter not pressed")
            if not _strict.get() and state_before == 8 and os.environ.get("ZRUI_PHOTO_CLEAR_STALE") == "1":
                self._clear_stale_capture()
        before = self._signature(*self._frame())
        # Older lens models can stall in AF after a separate half press.
        # Preserve direct full as the default. Neither sequence guarantees
        # an exposure, e.g. with focus priority on an AF lens.
        settle = os.environ.get("ZRUI_HALF_SETTLE")
        if half_first is None:
            half_first = bool(settle)
        stages = []
        initial = self._report_start()

        def contacts(keys, duration):
            self._check_epoch()
            _check_time("shutter")
            self.m.set_keys(keys)
            stages.append(self._delivered())
            _hold(duration)

        try:
            if not full or half_first:
                contacts(["half"], float(settle) if (full and settle) else 0.4)
            if full:
                contacts(["half", "full"], max(0.1, min(hold, 30.0)))
                contacts(["half"], 0.2)
        finally:
            self._check_epoch(releasing=True)
            self.m.set_keys([])
            self._check_epoch()
        stages.append(self._delivered())
        self._reports(initial, stages)
        return {**self.wait_stable(change_from=before, fine=True), "full": full,
                "half_first": bool(half_first or not full), "key_reports": stages,
                **({"shoot_state_before": state_before} if state_before is not None else {})}

    def _all_photos(self, card_path) -> list[dict]:
        """Photos on the CFexpress card plus, with ZRUI_SD_CARD=1, the microSD card
        (those paths are prefixed "microsd/", as accepted by GET /api/photo/...)."""
        from card_clips import list_photos
        self._check_epoch()
        _check_time("photo catalog")
        sync = getattr(self.m, "card_sync", None)
        if sync:
            state = sync(timeout=max(0.0, _end(120.0) - time.monotonic()))
            if isinstance(state, dict) and (state.get("error") or state.get("unwritten")):
                raise RuntimeError("card data not fully written")
        self._check_epoch()
        with self._cache_lock:
            self._counts["photo_catalog_reads"] += 1
        rows = list_photos(card_path)
        sd = getattr(self.m, "sd_path", None)
        if getattr(self.m, "sd_inserted", False):
            # A partial baseline can make an old microSD file look like a new shot.
            rows += [dict(r, path="microsd/" + r["path"]) for r in list_photos(sd)]
        self._check_epoch()
        _check_time("photo catalog")
        return rows

    def shutter_and_wait(self, full: bool = True, hold: float = 0.6, wait_file: float = 0.0,
                         *, half_first=None) -> dict:
        """Press shutter and optionally wait for new complete photo file(s) on the card."""
        if not wait_file:
            return self.shutter(full, hold, half_first=half_first)
        if not isfinite(wait_file) or wait_file < 0:
            raise ValueError("wait_file must be a non-negative finite duration")
        with self.operation():
            # A failed baseline must not turn old files into a successful shot.
            media_identity = getattr(type(self.m), "_media_identity", None)
            media = self.m._media_identity() if media_identity else None
            with self.operation(timeout=min(wait_file, 300.0)):
                before = {r["path"] for r in self._all_photos(self.m.card_path)}
            if media_identity and self.m._media_identity() != media:
                raise RuntimeError("card replaced while establishing photo baseline")
            result = self.shutter(full, hold, half_first=half_first)
            evidence = {}
            with self.operation(timeout=min(wait_file, 300.0)):
                files, detail = self._confirm_photos(before, min(wait_file, 300.0), evidence)
            if media_identity and self.m._media_identity() != media:
                raise RuntimeError("card replaced during photo capture")
            if not files and _strict.get():
                raise TimeoutError(f"{detail}, key_reports={result.get('key_reports')}, last_sample={evidence}")
            return {**result, "new_files": files, "photo_state": evidence,
                    **({} if files else {"file_error": detail})}

    def _confirm_photos(self, before, seconds, evidence):
        # FAT directory entries on the emulated card do not generate host
        # file events. Require two complete, consistent reads including any
        # companion .NEF and cap both the scan count and the combined time.
        detail = "no new complete photo"
        native = getattr(self.m, "c200", False) is True and hasattr(type(self.m), "diag_read")

        def capture():
            # Read the native image quality settings.
            if not native:
                return True
            (shoot, af, result, kind, pair), meta = self._read_group(
                (self.SHOOT_STATE_ADDR, 4), (0xa03ab828c, 4), (0xa03aa7928, 4),
                (0xa04090f90, 4), (0xa04090f94, 4))
            evidence.update(shoot=shoot, af=af, af_result=result, seq=meta["seq"],
                            paired=(kind == 0 and pair == 1))
            evidence.update((k, meta[k]) for k in ("boot_id", "run_id", "media_generation") if k in meta)
            return shoot == 8

        def stamp(*, pending_ok=False):
            if not native:
                return ()
            cache = self.m.card_cache(deadline=self.deadline)
            if cache.get("error"):
                raise RuntimeError(f"card write error {cache['error']}")
            if cache.get("unwritten"):
                if pending_ok:
                    return None  # The catalog read below will request a drain.
                raise RuntimeError("card write in progress")
            paths = [self.m.card_path] + ([self.m.sd_path] if self.m.sd_inserted else [])
            tracked = (os.environ.get("ZR_PERF_CACHE") != "0" and cache.get("enabled") and len(paths) == 1 and
                       all(k in cache for k in ("guest_bytes", "host_writes")))
            return (tracked, cache.get("guest_bytes"), cache.get("host_writes"),
                    *(os.stat(p).st_mtime_ns for p in paths))

        def advance(maximum, early):
            # A stopped LCD cannot extend the operation. On native cameras
            # a group of new scanouts can prompt the next read sooner.
            end = _end(maximum)
            if not isinstance(self.m.frame_cond, threading.Condition):
                time.sleep(max(0.0, end - time.monotonic()))
                return
            total = self._composed()
            target, earliest = total + SETTLE_FRAMES, time.monotonic() + 0.25
            while time.monotonic() < end:
                if early and total >= target and time.monotonic() >= earliest:
                    return
                _, _, total = self._progress(total, end)

        def candidate():
            self._check_epoch()
            rows = [r for r in self._all_photos(self.m.card_path) if r["path"] not in before]
            self._check_epoch()
            _check_time("photo confirmation")
            if evidence.get("paired"):
                # Directory entries for the .JPG and .NEF can appear in
                # separate writes, including when split over two slots.
                names = {r["path"].split("/")[-1].upper() for r in rows}
                stems = {os.path.splitext(p)[0] for p in names}
                if any(stem + ext not in names for stem in stems for ext in (".JPG", ".NEF")):
                    return []
            return rows if rows and all(r["complete"] and r["bytes"] > 0 for r in rows) else []

        scans = int(seconds / 0.25) + 2 if native else int(seconds / 1.5) + 1
        last_empty = None
        for attempt in range(scans):
            if attempt:
                advance(1.5, native)
            if time.monotonic() >= self.deadline:
                break
            try:
                if not capture():
                    continue
                initial = stamp(pending_ok=True)
                if initial and initial[0] and initial == last_empty:
                    # The cache counts every guest write, including writes
                    # to the same block. Skip only a known-empty CFexpress
                    # directory while that counter and the file are unchanged.
                    with self._cache_lock:
                        self._counts["photo_idle_skips"] += 1
                    continue
                files = candidate()
                if not files:
                    if initial and initial[0] and initial == stamp(pending_ok=True):
                        last_empty = initial
                    continue
                first = stamp()
                if initial is not None and initial != first:
                    continue
                advance(2.0, evidence.get("paired"))
                _check_time("photo confirmation")
                confirmed = candidate()
                if (sorted((f["path"], f["bytes"]) for f in files) ==
                        sorted((f["path"], f["bytes"]) for f in confirmed)
                        and first == stamp() and capture()):
                    _check_time("photo confirmation")
                    return confirmed, ""
                detail = "photo files or capture state changed during confirmation"
            except (OSError, RuntimeError, ValueError) as exc:
                self._check_epoch()
                detail = f"photo confirmation failed: {exc}"
        return [], detail

    def photo_series(self, count: int = 5, hold: float = 0.3, wait_file: float = 90.0,
                     gap: float = 1.5) -> dict:
        """Capture `count` photos in sequence in PHOTO mode, waiting for LV + file(s) each shot."""
        count = max(1, min(int(count), 50))
        self.ready()
        if self.m.status_dict().get("mode_selector") != "photo":
            self.mode("photo")
        if self.state().get("menu_open"):
            self.menu_close()
        shots = []
        all_files = []
        for idx in range(1, count + 1):
            t0 = time.monotonic()
            r = self.shutter_and_wait(True, hold, wait_file)
            nf = r.get("new_files", [])
            all_files.extend(nf)
            shots.append({
                "index": idx,
                "shoot_state_before": r.get("shoot_state_before"),
                "new_files": nf,
                "elapsed_s": round(time.monotonic() - t0, 2),
            })
            if wait_file and not nf:
                raise RuntimeError(f"photo_series shot {idx}/{count} produced no new file "
                                   f"(shoot_state_before={r.get('shoot_state_before')})")
            if idx < count and gap > 0:
                _hold(gap)
        state_after = self.wait_shoot_ready(float(os.environ.get("ZRUI_SHUTTER_WAIT", "90")))
        return {
            "count": count,
            "shots": shots,
            "files": all_files,
            "shoot_state_after": state_after,
            **self.state(),
        }

    # ---- VIDEO recording -------------------------------------------------
    def _tap(self, key: str, hold: float = 0.3) -> list:
        self._check_epoch()
        initial = self._report_start(key)
        _check_time("key press")
        self.m.handle_key(key, "down")
        try:
            down = self._delivered()
            _hold(hold)
        finally:
            up = self._key_up(key)
        return self._reports(initial, [down, up])

    def recording(self) -> bool:
        _, rgb = self._frame()
        return is_recording(rgb)

    def _read_group(self, *spans):
        """One generation-checked QMP batch. Never reuse a previous observation."""
        self._check_epoch()
        if not hasattr(type(self.m), "diag_read"):
            return tuple(self._read(addr, n) for addr, n in spans), {}
        epoch = self._epoch()
        result = self.m.diag_read({"mem": [{"addr": addr, "len": n} for addr, n in spans],
                                  "boot_id": epoch[0], "run_id": epoch[1], "media_generation": epoch[-1]})
        meta = result["telemetry"]
        self._check_epoch()
        if not meta.get("valid") or not meta.get("seq"):
            _check_time("guest observation")
            raise RuntimeError(f"unconfirmed guest observation: {meta.get('error')}")
        values = [bytes.fromhex(data) for data in result["mem"]]
        if [len(v) for v in values] != [n for _, n in spans]:
            raise RuntimeError("short guest observation")
        return tuple(int.from_bytes(v, "little") for v in values), meta

    def _rec_state(self):
        # A cleared movie flag alone can still mean the recorder is closing
        # its files. Return None while either transition is pending.
        if getattr(self.m, "c200", False) is not True:
            if _strict.get():
                raise Unsupported("strict REC requires the C2.00 state words")
            return self.recording(), {}
        (button, recorder, flags, shoot), meta = self._read_group(
            (0xa02830f88, 4), (0xa0544ea6c, 4), (0xa03ee2718, 4), (self.SHOOT_STATE_ADDR, 4))
        if button == 6 and recorder == 1 and flags & 16:
            return True, meta
        if button == recorder == 0 and not flags & 16 and shoot == 8:
            return False, meta
        return None, meta

    def _rec_stop_needed(self, rec_val) -> bool:
        """Never block stopping a real or faulted recording, while avoiding double-press during clean finalization."""
        if rec_val is True:
            return True
        rec_phase = getattr(self.m, "rec_phase", "")
        rec_state = getattr(self.m, "rec_state", "")
        if rec_phase == "fault" or rec_state == "fault":
            return True
        if getattr(self.m, "c200", False) is True:
            try:
                (button, recorder, flags, _shoot), _ = self._read_group(
                    (0xa02830f88, 4), (0xa0544ea6c, 4), (0xa03ee2718, 4), (self.SHOOT_STATE_ADDR, 4))
                # Active recording or stuck start (flags & 0x10 or btn in 1..6): always allow STOP.
                if (flags & 0x10) or button in (1, 2, 3, 4, 5, 6):
                    return True
                # Already finalizing (flags cleared, btn==7 or recorder==1): wait for close in strict mode.
                if (button != 0 or recorder != 0) and not _strict.get():
                    return True
            except Exception:
                pass
        if rec_phase in ("recording", "starting") or rec_state in ("recording", "starting"):
            return True
        return False

    def _read(self, addr: int, n: int = 4) -> int:
        data = self.m.mem_read(addr, n)
        if len(data) != n:
            raise RuntimeError(f"short guest read at {addr:#x}")
        return int.from_bytes(data, "little")

    def _until(self, pred, timeout: float) -> bool:
        """Check guest state on LCD events, also when the LCD stops scanning."""
        with self.operation(timeout=timeout):
            while time.monotonic() < self.deadline:
                total = self._composed()
                self._check_epoch()
                if pred():
                    self._check_epoch()
                    return time.monotonic() <= self.deadline
                self._progress(total, min(self.deadline, time.monotonic() + 0.2))
            return False

    def record(self, action: str = "toggle", seconds: float | None = None,
               *, timeout=None, strict=None) -> dict:
        """Observe the native REC flag and the LCD after every requested change."""
        if action not in ("toggle", "start", "stop"):
            raise ValueError("record action must be toggle, start or stop")
        duration = max(0.0, min(float(seconds or 0), 3600.0))
        with self.operation(timeout=timeout if timeout is not None else 90.0 + duration, strict=strict):
            self.ready()
            rec, _ = self._rec_state()
            if rec is None:
                if action == "stop" and self._rec_stop_needed(rec):
                    # Fault or stuck start/stop state must never prevent stopping a recording.
                    rec = True
                else:
                    if not self._until(lambda: self._rec_state()[0] is not None, 15.0):
                        raise TimeoutError("REC still transitioning, no MOVIE input sent")
                    rec, _ = self._rec_state()
                    if rec is None:
                        raise RuntimeError("REC readiness changed before input")
            if action == "toggle":
                action = "stop" if rec else "start"

            final = {}
            reports = []

            def matches(want):
                state, meta = self._rec_state()
                if state != want:
                    return False
                result = self.state()
                if result["recording"] != want or (meta and not (
                        meta["start_frame"] == meta["end_frame"] == result["frame_seq"])):
                    return False
                if _strict.get() and not want and not self._visible(result["frame_seq"]):
                    return False
                final.update(result, telemetry=meta)
                return True

            attempts = 0
            if action == "start" and not rec:
                # The optional live-view restart frees the R3D header pool on
                # older models. A strict measurement must see the real start.
                restart = not _strict.get() and os.environ.get("ZRUI_REC_LV_RESTART", "1") != "0"
                if restart:
                    def menu():
                        return self.state()["menu_open"]

                    if not menu():
                        reports.extend(self._tap("menu"))
                        if not self._until(menu, 15.0):
                            raise RuntimeError("REC preparation: MENU did not open")
                    reports.extend(self._tap("half"))
                    if not self._until(lambda: not menu() and self.shoot_state() in (8, None), 15.0):
                        raise RuntimeError("REC preparation: live view did not return")
                if self._rec_state()[0] is not False:
                    raise RuntimeError("REC state changed before start")
                reports.extend(self._tap("movie"))
                attempts = 1
                if duration:
                    if not self._until(lambda: matches(True), 15.0):
                        raise RuntimeError("REC start not confirmed after one MOVIE input")
                    _hold(duration)
                    action = "stop"
            if action == "stop" and self._rec_stop_needed(self._rec_state()[0]):
                reports.extend(self._tap("movie"))
            if not self._until(lambda: matches(action == "start"), 15.0 if action == "start" else 20.0):
                raise RuntimeError(f"REC {action} not confirmed" + (" after one MOVIE input" if reports else ""))
            return {**final, "start_attempts": attempts, "key_reports": reports}

    # ---- playback ------------------------------------------------------
    # Firmware key ID_SW1_PLAY (MCU body 0x44, zrui key "play"). Entering and
    # leaving playback restarts the image pipeline: at night load it takes
    # 10-60 s of wall time before the LCD changes, far beyond PRESS_MAX_S.
    PLAYBACK_KEYS = {"next": "right", "prev": "left", "info_next": "down", "info_prev": "up",
                     "play": "ok", "pause": "down", "stop": "up",
                     "seek_fwd": "right", "seek_back": "left",
                     "step_fwd": "right", "step_back": "left",
                     "disp": "disp", "zoom_in": "zoom-in",
                     "thumbnail": "thumbnail", "info": "info"}

    def playback(self, action: str = "open", timeout: float = 90.0, count: int = 1,
                 *, strict=None) -> dict:
        with self.operation(timeout=timeout, strict=strict):
            return self._playback(action, timeout, count)

    def _playback(self, action, timeout, count):
        """open | close | next | prev | info_next | info_prev | play | pause | stop |
        seek_fwd | seek_back | step_fwd | step_back | disp | zoom_in | thumbnail | info.
        open/close press the playback button (close: half-press)
        and wait (up to `timeout` s) until the LCD changed and settled. The others
        press the mapped key `count` times. Needs c3 Power off delay > Playback
        longer than the firmware default 10 s (boot preset no-standby sets 10 min):
        when that delay runs out the camera turns the LCD off and goes to standby,
        which the emulator cannot leave."""
        action = (action or "open").strip().lower().replace("-", "_")
        known = getattr(self.m, "c200", False) is True
        if _strict.get() and not known:
            raise Unsupported("strict PLAY requires the C2.00 UI object")
        self.ready()
        if action in ("open", "close"):
            in_pb = self._playback_state()
            if in_pb is None:
                # The UI pointer, activity word and shooting mode need not
                # switch on the same scanout. Wait for a coherent observation
                # before deciding whether a key is needed.
                def settled():
                    nonlocal in_pb
                    in_pb = self._playback_state()
                    return in_pb is not None
                if not self._until(settled, timeout):
                    raise TimeoutError("PLAY state still transitioning, no key sent")
            if (action == "open") == in_pb:
                return {**self.state(), "playback": in_pb, "changed": False,
                        "key_reports": [], "note": "already " + action}
            before = self._signature(*self._frame())
            key = "play" if action == "open" else "half"
            reports = self._tap(key, hold=0.5)
            target = action == "open"

            def at_target():
                if self._playback_state() != target:
                    return False
                if not _strict.get():
                    return True
                seq, rgb = self._frame()
                return self._visible(seq) and self._differs(self._signature(seq, rgb), before)

            r = self.wait_stable(change_from=before, change_timeout=float(timeout),
                                 settle=2.0, timeout=float(timeout),
                                 allow_live=known and not target,
                                 require=at_target if known else None)
            if known and not r["guest_confirmed"]:
                raise TimeoutError(f"playback {action}: the guest did not follow ({r['progress']})")
            if not r["changed"]:
                raise RuntimeError(f"playback {action} not verified ({r['wait_reason']})")
            if not known:
                self.in_playback = target
                self._playback_epoch = self._epoch()
            r.update(playback=target, action=action, key_reports=reports)
            return r
        key = self.PLAYBACK_KEYS.get(action)
        if not key:
            raise ValueError(f"playback action must be open, close or one of {sorted(self.PLAYBACK_KEYS)}")
        r, reports = {}, []
        for _ in range(max(1, min(int(count), 50))):
            if known and not self.playback_open():
                raise RuntimeError(f"playback {action}: PLAY is not open, key {key} would act on the live view")
            if action == "play":
                # Playback is expected to keep changing. Do not first wait
                # for six seconds of stability and then wait all over again.
                before = self._signature(*self._frame())
                reports.extend(self._tap(key))
                r = self.wait_stable(change_from=before, change_timeout=2.0, timeout=3.0, allow_live=True)
            else:
                r = self.press(key)
                reports.extend(r.get("key_reports", []))
            if _strict.get() and (not r.get("changed") or not self.playback_open()):
                raise RuntimeError(f"playback {action} did not produce a verified PLAY change")
        pb_st = self.m.status_dict().get("playback")
        r.update(playback=getattr(self, "in_playback", False), action=action, key=key, key_reports=reports)
        if pb_st:
            r["decoder"] = pb_st
        return r

    def touch(self, x: int, y: int, hold: float | None = None) -> dict:
        self.ready()
        if not (0 <= x < W and 0 <= y < H):
            raise ValueError("touch needs 0<=x<1280, 0<=y<800 (LCD pixels)")
        seq, rgb = self._frame()
        before = self._signature(seq, rgb) if rgb else None
        # A fixed host sleep can amount to a single controller report
        # while encoding. Wait for 5 reports (~80 ms guest time), with
        # a wall-clock bound and a single release, never a second tap.
        # New servers already await delivery in set_touch("up"). Keep the
        # report-count fallback for controllers without delivery tracking.
        tracked = isinstance(getattr(self.m, "TOUCH_TAP_REPORTS", None), int)
        start = self.m.touch_reports() if not tracked and hold is None else None
        _check_time("touch")
        received = False
        try:
            sent = self.m.set_touch(f"{x}:{y}")
            received = True
            if isinstance(sent, dict) and sent.get("accepted") is False:
                raise RuntimeError("touch ignored: the panel is not scanning yet (boot or power save)")
            if start is None and (hold is not None or not tracked):
                _hold(.12 if hold is None else hold)
            elif start is not None:
                deadline = _end(1.2)
                while time.monotonic() < deadline:
                    _hold(.025)
                    reports = self.m.touch_reports()
                    if reports is None or reports < start or reports - start >= 5:
                        break
        finally:
            self._check_epoch(releasing=True)
            if not received and hasattr(type(self.m), "release_touch_async"):
                self.m.release_touch_async()
            else:
                try:
                    released = self.m.set_touch("up")
                except TimeoutError:
                    if hasattr(self.m, "release_touch_async"):
                        self.m.release_touch_async()
                    raise
            self._check_epoch()
        if any(isinstance(r, dict) and r.get("previous_undelivered") for r in (sent, released)):
            raise RuntimeError("touch delivery not confirmed")
        return self.wait_stable(change_from=before, fine=True)

    def dial(self, which: int, delta: int) -> dict:
        self.ready()
        before = self._signature(*self._frame())
        self.m.handle_key(dial=which, delta=delta)
        return self.wait_stable(change_from=before, fine=True)

    # ---- verified menu primitives (used by recipes) --------------------
    def _need(self, ok: bool, what: str, r: dict) -> None:
        if not ok:
            raise RuntimeError(f"menu step failed: {what} (now {self.state()})")

    def menu_open(self) -> dict:
        """Open the native menu. MENU toggles it, so a press whose effect shows up late
        (slow emulator) must not be followed by another: after each press wait until
        the menu is recognised (MENU_OPEN_WAIT_S and enough composed frames) and only
        then press again."""
        r = self.state()
        for _ in range(1 if _strict.get() else 3):
            if r["menu_open"]:
                return r
            self.press("menu")
            c0 = self._composed()
            r = self.await_state(lambda s: s["menu_open"], frames=MENU_OPEN_FRAMES, limit=MENU_OPEN_LIMIT_S)
            if not r["menu_open"] and (r.get("recording") or self._composed() - c0 < MENU_OPEN_FRAMES):
                break
        self._need(r["menu_open"], "open MENU", r)
        return r

    def menu_close(self) -> dict:
        """Half-press (also dismisses info dialogs that hide the tab strip) until no menu.
        P11: in PHOTO the half press also starts AF (shooting state 0xa), which the
        emulated lens never finishes; a later shutter press then crashes CAPSVC.
        PHOTO menus are therefore closed with MENU (ZRUI_PHOTO_CLOSE_HALF=1: old way)."""
        key = "half"
        if (self.m.status_dict().get("mode_selector") == "photo"
                and os.environ.get("ZRUI_PHOTO_CLOSE_HALF", "0") == "0"):
            key = "menu"
        r = self.press(key)
        # up to ~8 tries: right after a frame-size change (e.g. open gate) the live
        # view reconfigures for seconds and drops key presses
        for i in range(8):
            if not r["menu_open"]:
                r = self.wait_stable(change_timeout=0.3)
                if not r["menu_open"]:
                    return r
            if _strict.get():
                break
            if isinstance(getattr(self.m, "frame_cond", None), threading.Condition):
                c0 = self._composed()
                r = self.await_state(lambda s: not s["menu_open"], timeout=1.0, frames=REACT_FRAMES, limit=4.0)
                if not r["menu_open"]:
                    return self.wait_stable(change_timeout=0.3)
                if r.get("recording") or self._composed() - c0 < REACT_FRAMES:
                    break
            # Recheck after a delay so a late exit cannot reopen MENU.
            # In photo mode even the last retry must respect the AF opt-out.
            if key == "menu" and not self.state()["menu_open"]:
                return self.wait_stable(change_timeout=0.3)
            r = self.press(key)
        self._need(not r["menu_open"], "close menu", r)
        return r

    def expect_codec(self, codecs: list[int], timeout: float = 10.0) -> dict:
        if getattr(self.m, "c200", False) is not True:
            return {**self.state(), "check_mem_mismatch": "codec word known for C2.00 only: not verified"}
        if not self._until(lambda: self._read(CODEC_WORD) in codecs, timeout):
            raise RuntimeError(f"expect_codec: {self._read(CODEC_WORD)} not in {codecs}")
        return {**self.state(), "value": self._read(CODEC_WORD)}

    def expect_record_tc(self, on: bool, timeout: float = 10.0) -> dict:
        """Native Record timecodes setting."""
        if getattr(self.m, "c200", False) is not True:
            return {**self.state(), "check_mem_mismatch": "timecode word known for C2.00 only: not verified"}
        want = 0 if on else 2
        if not self._until(lambda: self._read(RECORD_TC_WORD) == want, timeout):
            text = f"Record timecodes is {self._read(RECORD_TC_WORD)}, expected {want}"
            raise RuntimeError(text)
        return {**self.state(), "value": want}

    def playback_open(self) -> bool:
        """What the guest shows now; on other firmware the last action of this session."""
        return self._playback_state() is True

    def _playback_state(self):
        if getattr(self.m, "c200", False) is True:
            if _strict.get():
                (ptr, active, shoot), _ = self._read_group(
                    (UI_OBJECT_WORD, 8), (PLAYBACK_STATE, 4), (self.SHOOT_STATE_ADDR, 4))
                if ptr == PLAYBACK_OBJECT and active == 1 and shoot == 11:
                    self.in_playback = True
                elif ptr and ptr != PLAYBACK_OBJECT and shoot == 8:
                    self.in_playback = False
                else:
                    return None
            else:
                self.in_playback = self._read(UI_OBJECT_WORD, 8) == PLAYBACK_OBJECT
        elif getattr(self, "_playback_epoch", None) != self._epoch():
            return False
        return getattr(self, "in_playback", False)

    def run_preset(self, name: str, preset: dict, wait: float | None = None, count: int | None = None) -> dict:
        steps, path = preset["steps"], "native"
        steps = [dict(st) for st in steps]
        if count is not None:
            for st in steps:
                if st.get("op") == "photo_series":
                    st["count"] = int(count)
        res = self.run_recipe(steps, f"preset {name}", wait)
        out = {**res, "path": path}
        return out

    def _move(self, key: str, prev: dict, field: str) -> dict:
        """Press `key` and wait until `field` of the menu state differs from prev
        (late reactions on a slow emulator) before the caller decides the next press."""
        r = self.press(key)
        if r.get(field) == prev.get(field):
            r = self.await_state(lambda s: s.get(field) != prev.get(field), timeout=2.5, frames=REACT_FRAMES)
        return r

    def menu_tab(self, index: int) -> dict:
        """Put the cursor on tab `index` (0 = top of the left strip)."""
        r = self.menu_open()
        reopened = False
        for _ in range(4):
            if r["focus"] == "tabs":
                break
            if not r["menu_open"]:
                # Startup can close MENU while moving left. A missing
                # strip for one scanout can also just be a transition.
                r = self.await_state(lambda s: s["menu_open"], timeout=2.0, frames=REACT_FRAMES)
                if not r["menu_open"]:
                    if _strict.get() or reopened or r.get("recording") or r.get("state") != "running":
                        break
                    reopened = True
                    r = self.menu_open()
                if r["focus"] == "tabs":
                    break
            r = self._move("left", r, "focus")
        self._need(r["focus"] == "tabs", "move to tab strip", r)
        for _ in range(10):
            if r["tab"] == index:
                return r
            if r["tab"] is None:              # mid-transition: look again before pressing
                r = self.await_state(lambda s: s["tab"] is not None, timeout=2.0, frames=REACT_FRAMES)
                continue
            r = self._move("down" if (index - r["tab"]) % 7 <= 3 else "up", r, "tab")
        self._need(r["tab"] == index, f"select tab {index}", r)
        return r

    # Tall card slot dialogs (Destination, Format memory card):
    # rows 194..380 / 390..576 px, the highlighted row is filled yellow; the list wraps.
    SLOT_ROW_Y = (230, 420)

    def slot_choice(self, slot: int, *, photo_primary=False) -> dict:
        """Open the highlighted item (a CFexpress / microSD slot dialog) and pick `slot`
        (1 = CFexpress, 2 = microSD) from whichever row the dialog opened on."""
        if slot not in (1, 2):
            raise ValueError("slot must be 1 (CFexpress) or 2 (microSD)")
        # Primary slot selection has compact rows at 193..286 and 290..383.
        # Sample inside the solid fill, clear of the current selection outline and text.
        x, rows = (960, (240, 336)) if photo_primary else (300, self.SLOT_ROW_Y)
        r = self.press("right")
        for _ in range(4):
            _, rgb = self._frame()
            hl = [_menu_like(_px(rgb, x, y)) for y in rows] if rgb else [False, False]
            if hl[slot - 1] and not hl[2 - slot]:
                return self.press("center")
            if hl[0] != hl[1]:
                r = self.press("down")
            else:
                r = self.wait_stable()
        raise RuntimeError(f"slot dialog: row {slot} not highlighted ({r.get('row')})")

    def list_top(self) -> dict:
        """Cursor to the first item of the current list; menus wrap, so a
        jump of the highlighted row downwards means we wrapped: step back."""
        r = self.state()
        for _ in range(60):
            prev = r
            r = self.press("up")
            if not r["changed"]:
                return r
            if prev.get("row") is not None and r.get("row") is not None and r["row"] > prev["row"]:
                return self.press("down")
        raise RuntimeError("list top not reached")

    def _header_sig(self) -> bytes:
        """Title band of a menu page (e.g. "g Video"): changes when the cursor of the
        continuous Custom settings list crosses into another group."""
        _, rgb = self._frame()
        if not rgb:
            return b""
        return b"".join(rgb[(y * W + 170) * 3:(y * W + 1100) * 3:21] for y in range(10, 85, 3))

    def group_top(self) -> dict:
        """Cursor to the first item of the current group of a continuous list (Custom
        settings a1..g*): the list remembers the last item, so a recipe cannot assume
        it opens at g1. Step up until the title changes (previous group), then down."""
        head = self._header_sig()
        for _ in range(40):
            self._step("up")
            if _differs(self._header_sig(), head, 0.02):
                r = self._step("down")
                if _differs(self._header_sig(), head, 0.02):
                    raise RuntimeError("group_top: title did not come back after one step down")
                return r
        raise RuntimeError("group_top: group start not found in 40 steps")

    # g2 Custom controls button grid: 2 columns, rows 100 px apart from y 290, the
    # highlighted cell is yellow; the grid remembers its last cell and wraps.
    GRID_Y0, GRID_DY, GRID_X = 300, 100, (930, 1200)

    def _grid_pos(self):
        _, rgb = self._frame()
        if not rgb:
            return None, False
        hits = [(k, c) for k in range(5) for c, x in enumerate(self.GRID_X)
                if all(_menu_like(_px(rgb, x + dx, self.GRID_Y0 + self.GRID_DY * k + dy))
                       for dx in (-6, 0) for dy in (0, 30))]
        top = max(_px(rgb, 1230, 305)) > 150          # scroll bar thumb at the top
        return (hits[0] if len(hits) == 1 else None), top

    def grid_cell(self, row: int, col: int) -> dict:
        """Highlight cell (row, col) of the g2 Custom controls grid (row 0 = Fn1/Fn2,
        row 1 = Fn3 / Zoom control), from whatever cell the grid remembered."""
        r = self.wait_stable()
        for _ in range(16):
            pos, top = self._grid_pos()
            if pos is not None and pos[0] == 0 and top:
                break
            r = self.press("up")
        else:
            raise RuntimeError(f"grid_cell: top row not reached (pos {self._grid_pos()})")
        if pos[1] != col:
            r = self.press("right" if col > pos[1] else "left")
        for _ in range(row):
            r = self.press("down")
        pos, _ = self._grid_pos()
        if pos != (row, col):
            raise RuntimeError(f"grid_cell: at {pos}, wanted {(row, col)}")
        return r

    def _step(self, key: str) -> dict:
        """One cursor step in a list: a press that shows no reaction within the
        frame-aware window is waited for once more and then repeated (a lost key)."""
        r = self.press(key)
        if r["changed"]:
            return r
        if _strict.get():
            raise RuntimeError(f"unconfirmed {key} input in strict mode")
        before = self._signature(*self._frame())
        r2 = self.wait_stable(change_from=before, change_timeout=1.5, fine=True)
        if r2["changed"]:
            return {**r2, "key": key}
        if r2.get("composed_delta", 0) < REACT_FRAMES or not r2["stable"]:
            raise RuntimeError(f"cannot retry {key}: LCD did not settle")
        return self.press(key)

    def menu_item(self, tab: int, index: int) -> dict:
        """Open tab `tab`, enter its list and put the cursor on item `index` (0 = first)."""
        r = self.menu_tab(tab)
        r = self._move("right", r, "focus")
        self._need(r["focus"] == "list", f"enter list of tab {tab}", r)
        r = self.list_top()
        for _ in range(index):
            r = self._step("down")
        return r

    def choose(self, index: int, confirm_wait: float = 8.0) -> dict:
        """Open the highlighted item, pick option `index` from the top, confirm with OK."""
        self.press("right")
        self.list_top()
        for _ in range(index):
            self._step("down")
        self.press("center")
        return self.wait_stable(change_timeout=0.5, timeout=confirm_wait)

    def toggle(self, on: bool) -> dict:
        """Set the ON/OFF switch of the highlighted row (idempotent; verified on the LCD)."""
        r = self.state()
        cur = toggle_on(self._frame()[1], r.get("row"))
        self._need(cur is not None, "highlighted row has an ON/OFF switch", r)
        if cur != on:
            r = self.press("center")
            cur = toggle_on(self._frame()[1], r.get("row"))
        self._need(cur == on, f"switch {'ON' if on else 'OFF'}", r)
        return r

    def expect_enabled(self) -> dict:
        """The highlighted menu row is selectable: bright yellow bar, not the dim one of a greyed item."""
        r = self.wait_stable()
        row = r.get("row")
        seq, rgb = self._frame()
        enabled = (r["stable"] and seq == r["frame_seq"]
                   and row is not None and menu_state(rgb)["row"] == row
                   and _row_highlight(rgb, row, bright=True))
        self._need(enabled, "highlighted row enabled (not greyed)", r)
        return r

    def expect_tc(self, want: str, timeout: float = 8.0) -> dict:
        """Wait for the requested TC field and report the same frame."""
        end = _end(timeout)
        seq, rgb = self._frame()
        seen = set()
        while True:
            st = lv_tc_state(rgb)
            seen.add(st)
            if st == want:
                state = self.state()
                if seq == state["frame_seq"]:
                    return {**state, "tc": st}
            if time.monotonic() >= end:
                raise RuntimeError(f"TC field not {want!r} within {timeout:.0f}s (seen {sorted(seen)})")
            seq, rgb, _ = self._progress(seq, end, changed_only=True)

    def mcu_rx(self, family: int, body_hex: str) -> dict:
        """Deliver one body-MCU frame to the guest (machine property zr-mcu-rx)."""
        self.ready()
        self.m.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-mcu-rx",
                                   "value": f"{int(family)}:{body_hex}"})
        return self.wait_stable()

    def run_recipe(self, steps: list, name: str = "recipe", wait: float | None = None,
                   *, timeout=None, strict=None) -> dict:
        """Execute recipe steps (see zrui/presets.json); every step is verified.
        Recipes are serialized: a second one waits (up to `wait` s, default
        RECIPE_WAIT_S) for the running one, then fails with 'busy: ...'."""
        with self.operation(timeout=self.RECIPE_WAIT_S if timeout is None else timeout, strict=strict):
            return self._queued_recipe(steps, name, wait)

    def _queued_recipe(self, steps, name, wait):
        t0 = time.monotonic()
        queue_end = self.deadline if wait is None else _end(max(0.0, wait))
        if not self.recipe_lock.acquire(timeout=max(0.0, queue_end - t0)):
            raise RuntimeError(f"busy: {self.recipe_owner or 'another recipe'} is still running "
                               f"(waited {time.monotonic() - t0:.0f}s)")
        outer = self.recipe_owner
        self.recipe_owner = outer or name
        try:
            queued = time.monotonic() - t0
            self._check_epoch()
            _check_time("recipe queue")
            res = self._run_recipe(steps)
            _check_time("recipe")
        finally:
            self.recipe_owner = outer
            self.recipe_lock.release()
        res["queued_s"] = round(queued, 4)
        res["run_s"] = round(res.pop("_run_s", 0.0), 4)
        return res

    def _run_recipe(self, steps: list) -> dict:
        t_run = time.monotonic()
        log = []
        for st in steps:
            op = st.get("op")
            self._check_epoch()
            _check_time(f"recipe step {op}")
            if op == "mode":
                r = self.mode(st["mode"])
            elif op == "menu_item":
                r = self.menu_item(int(st["tab"]), int(st["item"]))
            elif op == "choose":
                r = self.choose(int(st["option"]), float(st.get("wait", 8.0)))
            elif op == "keys":
                r = self.navigate(list(st["keys"]))
            elif op == "top":
                r = self.list_top()
            elif op == "slot":
                r = self.slot_choice(int(st["slot"]), photo_primary=st.get("photo_primary") is True)
            elif op == "group_top":
                r = self.group_top()
            elif op == "expect_row":
                # the highlighted row (0..6 from the list top) must be `row`; e.g. a role list
                # that is shorter on this firmware wraps instead of reaching the wanted entry
                r = self.wait_stable()
                if r.get("row") != int(st["row"]):
                    raise RuntimeError(f"expect_row {st['row']}: highlighted row is {r.get('row')}"
                                       + (f" ({st['why']})" if st.get("why") else ""))
            elif op == "grid_cell":
                r = self.grid_cell(int(st["row"]), int(st["col"]))
            elif op == "close":
                r = self.menu_close()
            elif op == "wait":
                _hold(float(st.get("s", 1.0)))
                r = self.wait_stable()
            elif op == "shutter":
                r = self.shutter_and_wait(bool(st.get("full", True)), float(st.get("hold", 0.6)),
                                          float(st.get("wait_file", 0.0) or 0.0), half_first=st.get("half_first"))
                if st.get("wait_file") and not r.get("new_files"):
                    raise RuntimeError(r.get("file_error", "no new complete photo"))
            elif op == "photo_series":
                r = self.photo_series(int(st.get("count", 5)), float(st.get("hold", 0.3)),
                                      float(st.get("wait_file", 90.0)), float(st.get("gap", 1.5)))
            elif op == "touch":
                r = self.touch(int(st["x"]), int(st["y"]), hold=st.get("hold"))
            elif op == "toggle":
                r = self.toggle(bool(st.get("on", True)))
            elif op == "expect_enabled":
                r = self.expect_enabled()
            elif op == "expect_codec":
                r = self.expect_codec([int(v) for v in st["codec"]])
            elif op == "expect_record_tc":
                r = self.expect_record_tc(bool(st.get("on", True)))
            elif op == "expect_tc":
                r = self.expect_tc(str(st["tc"]), float(st.get("timeout", 8.0)))
            elif op == "playback":
                r = self.playback(str(st.get("action", "open")), float(st.get("timeout", 90.0)),
                                  int(st.get("count", 1)))
            elif op == "mcu_rx":
                r = self.mcu_rx(int(st["family"]), str(st["hex"]))
            elif op == "check_mem":
                # verify a setting in guest RAM (e.g. zoom rocker role 0xa03504908)
                addr = int(str(st["addr"]), 0)
                want = int(str(st["value"]), 0)
                got = self.read_word(addr)
                if got != want and not st.get("soft"):
                    raise RuntimeError(f"check_mem {addr:#x}: {got:#x} != expected {want:#x} (now {self.state()})")
                # soft: the address is build-specific (0xa03504908 holds on v30/C2.00, not on v35);
                # a mismatch is reported in the step log instead of failing the recipe
                r = {**self.state(), "value": got, **({"check_mem_mismatch": f"{addr:#x}={got:#x}!={want:#x}"} if got != want else {})}
            else:
                raise ValueError(f"unknown recipe op {op!r}")
            log.append({"op": op, "menu_open": r.get("menu_open"), "tab": r.get("tab"), "row": r.get("row"),
                        **{k: r[k] for k in ("key_reports", "frame_seq", "guest_confirmed", "wait_reason",
                                             "photo_state", "steps") if k in r},
                        **({"new_files": r["new_files"]} if op == "shutter" and "new_files" in r else {}),
                        **({"warning": r["check_mem_mismatch"]} if r.get("check_mem_mismatch") else {}),
                        **({"shots": r["shots"], "files": r["files"], "shoot_state_after": r.get("shoot_state_after")} if op == "photo_series" else {})})
        return {"steps": log, **self.state(), "_run_s": time.monotonic() - t_run}

    def read_word(self, addr: int) -> int:
        import re
        out = self.m.hmp(f"xp /1wx {addr:#x}")
        m = re.search(r":\s*0x([0-9a-fA-F]+)", out)
        if not m:
            raise RuntimeError(f"xp {addr:#x}: {out!r}")
        return int(m.group(1), 16)

    def state(self) -> dict:
        epoch = self._epoch()
        st = self.m.status_dict()
        with self.m.frame_cond:
            if epoch != self._epoch():
                raise RuntimeError("camera restarted during state observation")
            seq, rgb, total = self.m.frame_seq, self.m.frame_rgb, self._composed()
            self._check_epoch()
        return {"state": st.get("state"), "mode_selector": st.get("mode_selector"),
                "fps": st.get("fps"), "frame_seq": seq,
                "composed_frames": total, "run_id": st.get("run_id"),
                "boot_id": st.get("boot_id"), "media_generation": epoch[-1],
                "recording": is_recording(rgb) if rgb else False,
                **(menu_state(rgb) if rgb else {"menu_open": False, "focus": None, "tab": None, "row": None})}

    def screenshot_png(self, scale: int = 1) -> bytes:
        _, rgb = self._frame()
        if not rgb:
            raise RuntimeError("no scanout frame yet")
        return png(rgb, self.m.frame_w or W, self.m.frame_h or H, max(1, min(int(scale), 4)))
