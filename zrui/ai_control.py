# SPDX-License-Identifier: GPL-2.0-or-later
"""Deterministic AI-facing control layer for zrui.

Every action is: apply input -> wait until the scanout reflects it -> wait
until the scanout is stable -> report what is now on screen. This is what a
model needs to click through native menus reliably instead of firing taps
blindly. Menu focus/tab detection reads the same pixel bands as the probe
harness.
"""
from __future__ import annotations

import os
from contextlib import contextmanager
import re
import struct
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
FINE_QUIET = 0.0003        # "anything changed at all" (a single digit / small cursor), for `changed`
SETTLE_S = 0.35            # screen unchanged for this long => settled
CHANGE_TIMEOUT_S = 2.0     # max wait for the first visible reaction
SETTLE_TIMEOUT_S = 6.0     # max wait for the screen to stop changing
# A slow emulator (host load) composes few LCD frames per second, so wall-clock
# limits alone misjudge it: "no reaction" also needs REACT_FRAMES composed frames
# (up to SLOW_FACTOR x the wall-clock limit) and "stable" needs SETTLE_FRAMES
# composed frames without a change, not just SETTLE_S of silence.
REACT_FRAMES = 12
SETTLE_FRAMES = 4
SLOW_FACTOR = 4.0
MENU_OPEN_WAIT_S = 6.0     # MENU press: wait this long (and >= 3*REACT_FRAMES frames) before pressing again


STEP = 61                  # sample every 61st byte (~50 KiB per frame)
QUIET = 0.005              # <0.5 % of samples changed => "same screen" (live LV readouts tolerated)


def _signature(rgb: bytes) -> bytes:
    return rgb[::STEP]


def _differs(a: bytes | None, b: bytes | None, quiet: float = QUIET) -> bool:
    if a is None or b is None or len(a) != len(b):
        return True
    n = sum(1 for x, y in zip(a, b) if abs(x - y) > 24)
    return n > quiet * len(a)


def _menu_like(c) -> bool:
    r, g, b = c
    return r > 100 and g > 90 and b < 120 and r > g and g > 2 * b


def _px(rgb: bytes, x: int, y: int):
    o = (y * W + x) * 3
    return rgb[o], rgb[o + 1], rgb[o + 2]


def _tab_colored(c) -> bool:
    """Active-tab fill (green, blue, brown My Menu, ...): clearly not the grey (43,43,43) strip, not white."""
    return max(abs(v - 43) for v in c) > 30 and min(c) < 200 and not _menu_like(c)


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
    rows = [r for r in range(7)
            if sum(_menu_like(_px(rgb, x, 144 + 96 * r)) for x in range(1170, 1190, 2)) >= 8]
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
    try:
        qmp.cmd("qom-set", {**prop, "value": False})
        yield True
    finally:
        qmp.cmd("qom-set", {**prop, "value": True})
        if not qmp.cmd("qom-get", prop):
            raise RuntimeError("Could not restore the PDAF model")


class AIControl:
    RECIPE_WAIT_S = 900.0   # a recipe queues behind a running one at most this long, then "busy"

    def __init__(self, machine):
        self.m = machine
        # One recipe at a time (boot preset no-standby + boot preset, API presets/recipes,
        # settings save): two interleaved menu walks break each other ("list top not reached").
        self.recipe_lock = threading.RLock()
        self.recipe_owner = ""

    # ---- frames -------------------------------------------------------
    def _frame(self):
        with self.m.frame_cond:
            return self.m.frame_seq, self.m.frame_rgb

    def _next_frame(self, after: int, timeout: float):
        with self.m.frame_cond:
            if self.m.frame_seq <= after:
                self.m.frame_cond.wait(timeout=timeout)
            return self.m.frame_seq, self.m.frame_rgb

    def _composed(self) -> int:
        """Composed LCD frames (also the identical ones frame_seq skips)."""
        return int(getattr(self.m, "composed_frames", 0))

    def wait_stable(self, change_from: bytes | None = None,
                    change_timeout: float = CHANGE_TIMEOUT_S,
                    settle: float = SETTLE_S, timeout: float = SETTLE_TIMEOUT_S) -> dict:
        """Wait for a change away from `change_from` (if given), then for stability.

        Both limits are measured in time AND composed frames: when the emulator is
        slow the LCD gets at least REACT_FRAMES frames to react (up to SLOW_FACTOR x
        change_timeout) and is called stable only after SETTLE_FRAMES identical frames."""
        t0 = time.monotonic()
        c_start = self._composed()
        seq, rgb = self._frame()
        if not rgb:
            raise RuntimeError("no scanout frame yet (is the camera running?)")
        sig = _signature(rgb)
        changed = change_from is None or _differs(sig, change_from)

        def react_window_open() -> bool:
            el = time.monotonic() - t0
            if el < change_timeout:
                return True
            return el < change_timeout * SLOW_FACTOR and self._composed() - c_start < REACT_FRAMES

        while not changed and react_window_open():
            seq, rgb = self._next_frame(seq, 0.2)
            sig = _signature(rgb)
            changed = _differs(sig, change_from)
        hard = max(timeout, change_timeout) * SLOW_FACTOR
        stable_since = time.monotonic()
        c_stable = self._composed()

        def settled() -> bool:
            return (time.monotonic() - stable_since >= settle and
                    self._composed() - c_stable >= SETTLE_FRAMES)

        while True:
            el = time.monotonic() - t0
            # past `timeout` only a starved emulator (almost no composed frames since the
            # start) gets more time; a live view that keeps changing ends at `timeout` as before
            if settled() or el >= hard or (el >= timeout and
                                           self._composed() - c_start >= REACT_FRAMES):
                break
            seq2, rgb2 = self._next_frame(seq, 0.2)
            if seq2 != seq:
                seq, rgb = seq2, rgb2
                s2 = _signature(rgb)
                if _differs(s2, sig):
                    sig, stable_since, c_stable = s2, time.monotonic(), self._composed()
                    changed = changed or (change_from is not None and _differs(s2, change_from))
        return {"changed": changed, "stable": settled(),
                "waited_s": round(time.monotonic() - t0, 2), "frame_seq": seq,
                "composed_frames": self._composed(),
                **menu_state(rgb)}

    def await_state(self, pred, timeout: float = MENU_OPEN_WAIT_S, frames: int = 3 * REACT_FRAMES) -> dict:
        """Poll the LCD until pred(state) holds; give up after `timeout` s once at
        least `frames` composed frames passed (at most SLOW_FACTOR x timeout)."""
        t0 = time.monotonic()
        c0 = self._composed()
        r = self.state()
        while not pred(r):
            el = time.monotonic() - t0
            if el >= timeout * SLOW_FACTOR or (el >= timeout and self._composed() - c0 >= frames):
                break
            self.wait_stable(change_timeout=0.3, timeout=1.0)
            r = self.state()
        return r

    # ---- actions ------------------------------------------------------
    BOOT_S = 12.0           # native UI accepts keys reliably only after the boot LV settles

    def ready(self, timeout: float = 60.0) -> None:
        """Block until QEMU runs, the scanout delivers frames and boot is over."""
        t0 = time.monotonic()
        while time.monotonic() - t0 < timeout:
            st = self.m.status_dict()
            if st.get("state") == "running" and (st.get("uptime_s") or 0) >= self.BOOT_S:
                # identical frames are not re-published, so watch the composed count
                c0 = getattr(self.m, "composed_frames", 0)
                time.sleep(0.5)
                if getattr(self.m, "composed_frames", 0) > c0 and self._frame()[1]:
                    return
            elif st.get("state") in ("off", "stopped"):
                raise RuntimeError("camera is off (use zr_power start)" +
                                   (f": {st['detail']}" if st.get("detail") else ""))
            time.sleep(0.25)
        raise RuntimeError(f"camera not ready after {timeout:.0f}s (state {self.m.state})")

    def press(self, key: str, hold: float | None = None) -> dict:
        """Hold the key until the LCD visibly reacts (adaptive, max PRESS_MAX_S),
        then release and wait for the screen to settle. A fixed short tap is
        missed whenever the guest samples the MCU key state late (VIDEO LV)."""
        self.ready()
        seq, rgb = self._frame()
        before = _signature(rgb) if rgb else None
        self.m.handle_key(key, "down")
        t0 = time.monotonic()
        arrow = key in REPEAT_KEYS
        if hold is not None and hold > PRESS_MAX_S:
            time.sleep(min(hold, 10.0))            # explicit long press
        else:
            minimum = hold if hold else (ARROW_MIN_S if arrow else 0.08)
            # an arrow held past the firmware auto-repeat steps twice (or more) when the
            # reaction is too small to detect (one digit) or comes late (playback)
            limit = max(minimum, ARROW_MAX_S) if arrow and hold is None else PRESS_MAX_S
            while time.monotonic() - t0 < limit:
                seq, rgb = self._next_frame(seq, max(0.01, min(0.1, limit - (time.monotonic() - t0))))
                if time.monotonic() - t0 >= minimum and rgb and _differs(_signature(rgb), before):
                    break
            if arrow and time.monotonic() - t0 < minimum:
                time.sleep(minimum - (time.monotonic() - t0))
        held = time.monotonic() - t0
        self.m.handle_key(key, "up")
        res = self.wait_stable(change_from=before, change_timeout=0.8)
        if not res["changed"] and before is not None:
            # small reactions (one digit, a thin cursor) stay under QUIET: look finer, so
            # callers that retry "no reaction" (menu_item/choose _step) do not step twice
            _, now = self._frame()
            if now and _differs(_signature(now), before, FINE_QUIET):
                res["changed"] = True
                res["small_change"] = True
        res.update(key=key, held_s=round(held, 2))
        return res

    def navigate(self, keys: list[str], hold: float | None = None) -> dict:
        steps = []
        for k in keys:
            r = self.press(k, hold)
            steps.append({k2: r[k2] for k2 in ("key", "changed", "stable", "menu_open", "focus", "tab", "row")})
        final = self.state()
        return {"steps": steps, **final}

    def mode(self, mode: str) -> dict:
        """Flip PHOTO/VIDEO. Flipping straight from a running live view stops the
        emulated scanout (C1.11 and C2.00 alike), while flipping with the native
        menu open works. Exit PHOTO through MENU to avoid starting AF."""
        self.ready()
        if mode not in ("photo", "video"):
            raise ValueError("mode must be 'photo' or 'video'")
        if self.m.status_dict().get("mode_selector") == mode:
            return {**self.wait_stable(), "mode_selector": mode, "via_menu": False}
        self.menu_open()
        before = _signature(self._frame()[1])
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
        try:
            out = self.m.hmp(f"xp /1wx {self.SHOOT_STATE_ADDR:#x}")
            m = re.search(r":\s+0x([0-9a-f]+)", out)
            return int(m.group(1), 16) if m else None
        except Exception:  # noqa: BLE001
            return None

    def wait_shoot_ready(self, timeout: float) -> int | None:
        end = time.time() + timeout
        st = self.shoot_state()
        while st is not None and st != 8 and time.time() < end:
            time.sleep(0.5)
            st = self.shoot_state()
        return st

    # P11: [0xa03f0cf48] = current still-capture object, set at 0x41182084 on a full
    # press and never cleared. On the next press the UI request (0x411bdd34 ->
    # 0x411653bc -> handler 0x41165468) can run before the new object is set; it
    # then reads +0xa58 of the previous, already released object (NULL -> CAPSVC
    # data abort 0x4116553c). C1.11 has the same code but the set wins the race.
    # Test-tool workaround (host write to guest RAM, ZRUI_PHOTO_CLEAR_STALE=0 off):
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

    def shutter(self, full: bool = True, hold: float = 0.6) -> dict:
        """Real shutter contact order: half (AF/metering), +full, back to half, release."""
        self.ready()
        state_before = None
        if full and self.m.status_dict().get("mode_selector") == "photo":
            state_before = self.wait_shoot_ready(float(os.environ.get("ZRUI_SHUTTER_WAIT", "90")))
            if state_before == 8 and os.environ.get("ZRUI_PHOTO_CLEAR_STALE", "1") != "0":
                self._clear_stale_capture()
        _, rgb = self._frame()
        before = _signature(rgb) if rgb else None
        # P11: a separate half press first sends the PHOTO AF start (event 6,
        # state 0xa); the emulated lens never finishes AF, and a full press in
        # that state crashes CAPSVC (data abort 0x4116553c, [obj+0xa58]==NULL).
        # A direct full press (half+full in one MCU frame) goes straight to the
        # capture (event 8, state 0xd). ZRUI_HALF_SETTLE=<s> restores half first.
        settle = os.environ.get("ZRUI_HALF_SETTLE")
        if not full or settle:
            self.m.set_keys(["half"])
            time.sleep(float(settle) if (full and settle) else 0.4)
        if full:
            self.m.set_keys(["half", "full"])
            time.sleep(max(0.1, min(hold, 30.0)))
            self.m.set_keys(["half"])
            time.sleep(0.2)
        self.m.set_keys([])
        return {**self.wait_stable(change_from=before), "full": full,
                **({"shoot_state_before": state_before} if state_before is not None else {})}

    def _all_photos(self, card_path) -> list[dict]:
        """Photos on the CFexpress card plus, with ZRUI_SD_CARD=1, the microSD card
        (those paths are prefixed "microsd/", as accepted by GET /api/photo/...)."""
        from card_clips import list_photos
        rows = list_photos(card_path)
        sd = getattr(self.m, "sd_path", None)
        if getattr(self.m, "sd_inserted", False) and sd and sd.is_file():
            try:
                rows += [dict(r, path="microsd/" + r["path"]) for r in list_photos(sd)]
            except Exception:  # noqa: BLE001 - e.g. card being formatted
                pass
        return rows

    def shutter_and_wait(self, full: bool = True, hold: float = 0.6, wait_file: float = 0.0) -> dict:
        """Press shutter and optionally wait for new complete photo file(s) on the card."""
        before: set[str] = set()
        list_photos = self._all_photos
        if wait_file:
            try:
                before = {r["path"] for r in list_photos(self.m.card_path)}
            except Exception:  # noqa: BLE001
                before = set()
        r = self.shutter(full, hold)
        if wait_file:
            new = []
            end = time.time() + min(wait_file, 300.0)
            while time.time() < end:
                time.sleep(1.5)
                try:
                    rows = list_photos(self.m.card_path)
                except Exception:  # noqa: BLE001
                    continue
                cand = [x for x in rows if x["path"] not in before]
                if cand and all(x["complete"] for x in cand):
                    # Give companion file (e.g. .NEF alongside .JPG) a short window to appear.
                    time.sleep(2.0)
                    try:
                        rows2 = list_photos(self.m.card_path)
                        cand2 = [x for x in rows2 if x["path"] not in before]
                        if cand2 and all(x["complete"] for x in cand2):
                            new = cand2
                            break
                        # Companion appeared and is still writing; keep polling until complete.
                        continue
                    except Exception:  # noqa: BLE001
                        new = cand
                        break
            r["new_files"] = new
        return r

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
                time.sleep(gap)
        state_after = self.wait_shoot_ready(float(os.environ.get("ZRUI_SHUTTER_WAIT", "90")))
        return {
            "count": count,
            "shots": shots,
            "files": all_files,
            "shoot_state_after": state_after,
            **self.state(),
        }

    # ---- VIDEO recording -------------------------------------------------
    def _tap(self, key: str, hold: float = 0.3) -> None:
        self.m.handle_key(key, "down")
        time.sleep(hold)
        self.m.handle_key(key, "up")

    def recording(self) -> bool:
        _, rgb = self._frame()
        return is_recording(rgb)

    def record(self, action: str = "toggle", seconds: float | None = None) -> dict:
        """Start/stop VIDEO REC.  Start first restarts the live view (MENU, half):
        in this emulator the R3D frontend header pool (17 blocks) is full during a
        running live view and a REC started then crashes the firmware; right after
        the live view restarts the pool is free.  Stop = REC button."""
        self.ready()
        rec = self.recording()
        if action == "toggle":
            action = "stop" if rec else "start"
        if action == "start" and not rec:
            # One MENU press (do not retry until the menu is recognised: repeated
            # MENU presses toggle it and leave the live view in an unknown state),
            # then adaptive presses (held until the LCD reacts): a short HALF tap may
            # not close the menu before MOVIE arrives in a slow live view.
            # Right after a REC stop the camera is still finalising the clip
            # and ignores keys for a while; a start that did not take is
            # retried (safe: nothing is recording).
            # ZRUI_REC_LV_RESTART=0: skip the MENU/half live-view restart (needs a
            # machine whose R3D frontend header pool keeps up).
            lv_restart = os.environ.get("ZRUI_REC_LV_RESTART", "1") != "0"
            for attempt in range(1, 4):
                if lv_restart:
                    self.press("menu")
                    time.sleep(1.0)
                    self.press("half")
                    time.sleep(0.5)
                # hold REC at least 0.3 s: the live view changes every frame, so "held until
                # the LCD reacts" would release after 80 ms, which a loaded guest can miss
                self.press("movie", 0.3)
                t0 = time.monotonic()
                while time.monotonic() - t0 < 15 and not self.recording():
                    time.sleep(0.25)
                if self.recording():
                    break
                if self.state().get("menu_open"):
                    self.menu_close()
                time.sleep(3.0)
            self.last_record_attempts = attempt
            if seconds:
                time.sleep(max(0.0, min(float(seconds), 3600.0)))
                action = "stop"
        if action == "stop" and self.recording():
            self.press("movie", 0.3)
            t0 = time.monotonic()
            while time.monotonic() - t0 < 20 and self.recording():
                time.sleep(0.25)
            time.sleep(1.0)
        return {**self.state(), "recording": self.recording(),
                "start_attempts": getattr(self, "last_record_attempts", 0) if action == "stop" or seconds else None}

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

    def playback(self, action: str = "open", timeout: float = 90.0, count: int = 1) -> dict:
        """open | close | next | prev | info_next | info_prev | play | pause | stop |
        seek_fwd | seek_back | step_fwd | step_back | disp | zoom_in | thumbnail | info.
        open/close press the playback button (close: half-press)
        and wait (up to `timeout` s) until the LCD changed and settled. The others
        press the mapped key `count` times. Needs c3 Power off delay > Playback
        longer than the firmware default 10 s (boot preset no-standby sets 10 min):
        when that delay runs out the camera turns the LCD off and goes to standby,
        which the emulator cannot leave."""
        action = (action or "open").strip().lower().replace("-", "_")
        self.ready()
        if action in ("open", "close"):
            in_pb = getattr(self, "in_playback", False)
            if (action == "open") == in_pb:
                return {**self.state(), "playback": in_pb, "changed": False, "note": "already " + action}
            _, rgb = self._frame()
            before = _signature(rgb) if rgb else None
            key = "play" if action == "open" else "half"
            self.m.handle_key(key, "down")
            time.sleep(0.5)
            self.m.handle_key(key, "up")
            r = self.wait_stable(change_from=before, change_timeout=float(timeout),
                                 settle=2.0, timeout=float(timeout))
            if r.get("changed"):
                self.in_playback = action == "open"
            r.update(playback=getattr(self, "in_playback", False), action=action)
            return r
        key = self.PLAYBACK_KEYS.get(action)
        if not key:
            raise ValueError(f"playback action must be open, close or one of {sorted(self.PLAYBACK_KEYS)}")
        r = {}
        for _ in range(max(1, min(int(count), 50))):
            r = self.press(key)
            if action == "play":
                # OK (ID_SW1_OK) starts movie playback; frames keep changing while
                # playing so only wait briefly for the first decoded frame.
                r = self.wait_stable(change_timeout=2.0, timeout=3.0)
        pb_st = self.m.status_dict().get("playback")
        r.update(playback=getattr(self, "in_playback", False), action=action, key=key)
        if pb_st:
            r["decoder"] = pb_st
        return r

    def touch(self, x: int, y: int, hold: float | None = None) -> dict:
        self.ready()
        if not (0 <= x < W and 0 <= y < H):
            raise ValueError("touch needs 0<=x<1280, 0<=y<800 (LCD pixels)")
        _, rgb = self._frame()
        before = _signature(rgb) if rgb else None
        # A fixed host sleep can amount to a single controller report
        # while encoding. Wait for 5 reports (~80 ms guest time), with
        # a wall-clock bound and a single release, never a second tap.
        start = self.m.touch_reports() if hold is None else None
        try:
            self.m.set_touch(f"{x}:{y}")
            if start is None:
                time.sleep(.12 if hold is None else hold)
            else:
                deadline = time.monotonic() + 1.2
                while time.monotonic() < deadline:
                    time.sleep(.025)
                    reports = self.m.touch_reports()
                    if reports is None or reports < start or reports - start >= 5:
                        break
        finally:
            self.m.set_touch("up")
        return self.wait_stable(change_from=before)

    def dial(self, which: int, delta: int) -> dict:
        self.ready()
        _, rgb = self._frame()
        before = _signature(rgb) if rgb else None
        self.m.handle_key(dial=which, delta=delta)
        return self.wait_stable(change_from=before)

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
        for _ in range(3):
            if r["menu_open"]:
                return r
            self.press("menu")
            r = self.await_state(lambda s: s["menu_open"])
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
        # up to ~8 tries: right after a frame-size change the live
        # view reconfigures for seconds and drops key presses
        for i in range(8):
            if not r["menu_open"]:
                r = self.wait_stable(change_timeout=0.3)
                if not r["menu_open"]:
                    return r
            if i >= 3:
                time.sleep(1.0)
            # Recheck after a delay so a late exit cannot reopen MENU.
            # In photo mode even the last retry must respect the AF opt-out.
            if key == "menu" and not self.state()["menu_open"]:
                return self.wait_stable(change_timeout=0.3)
            r = self.press(key)
        self._need(not r["menu_open"], "close menu", r)
        return r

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
                    if reopened or r.get("recording") or r.get("state") != "running":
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

    # Two-row card slot dialogs (Destination, Primary slot selection, Format memory card):
    # rows 194..380 / 390..576 px, the highlighted row is filled yellow; the list wraps.
    SLOT_ROW_Y = (230, 420)

    def slot_choice(self, slot: int) -> dict:
        """Open the highlighted item (a CFexpress / microSD slot dialog) and pick `slot`
        (1 = CFexpress, 2 = microSD) from whichever row the dialog opened on."""
        if slot not in (1, 2):
            raise ValueError("slot must be 1 (CFexpress) or 2 (microSD)")
        r = self.press("right")
        for _ in range(4):
            _, rgb = self._frame()
            hl = [_menu_like(_px(rgb, 300, y)) for y in self.SLOT_ROW_Y] if rgb else [False, False]
            if hl[slot - 1] and not hl[2 - slot]:
                return self.press("center")
            if hl[0] or hl[1]:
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
        _, rgb = self._frame()
        before = _signature(rgb) if rgb else None
        r2 = self.wait_stable(change_from=before, change_timeout=1.5)
        if r2["changed"]:
            return {**r2, "key": key}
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
        c = _px(self._frame()[1], 600, 144 + 96 * row) if row is not None else (0, 0, 0)
        self._need(c[0] > 220 and _menu_like(c), "highlighted row enabled (not greyed)", r)
        return r

    def mcu_rx(self, family: int, body_hex: str) -> dict:
        """Deliver one body-MCU frame to the guest (machine property zr-mcu-rx)."""
        self.ready()
        self.m.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-mcu-rx",
                                   "value": f"{int(family)}:{body_hex}"})
        time.sleep(0.5)
        return self.wait_stable()

    def run_recipe(self, steps: list, name: str = "recipe", wait: float | None = None) -> dict:
        """Execute recipe steps (see zrui/presets.json); every step is verified.
        Recipes are serialized: a second one waits (up to `wait` s, default
        RECIPE_WAIT_S) for the running one, then fails with 'busy: ...'."""
        t0 = time.monotonic()
        if not self.recipe_lock.acquire(timeout=self.RECIPE_WAIT_S if wait is None else max(0.0, wait)):
            raise RuntimeError(f"busy: {self.recipe_owner or 'another recipe'} is still running "
                               f"(waited {time.monotonic() - t0:.0f}s)")
        outer = self.recipe_owner
        self.recipe_owner = outer or name
        try:
            res = self._run_recipe(steps)
        finally:
            self.recipe_owner = outer
            self.recipe_lock.release()
        q = time.monotonic() - t0 - res.pop("_run_s", 0.0)
        if q >= 1.0:
            res["queued_s"] = round(q, 1)
        return res

    def _run_recipe(self, steps: list) -> dict:
        t_run = time.monotonic()
        log = []
        for st in steps:
            op = st.get("op")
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
                r = self.slot_choice(int(st["slot"]))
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
                time.sleep(float(st.get("s", 1.0)))
                r = self.wait_stable()
            elif op == "shutter":
                r = self.shutter_and_wait(bool(st.get("full", True)), float(st.get("hold", 0.6)),
                                          float(st.get("wait_file", 0.0) or 0.0))
            elif op == "photo_series":
                r = self.photo_series(int(st.get("count", 5)), float(st.get("hold", 0.3)),
                                      float(st.get("wait_file", 90.0)), float(st.get("gap", 1.5)))
            elif op == "touch":
                r = self.touch(int(st["x"]), int(st["y"]))
            elif op == "toggle":
                r = self.toggle(bool(st.get("on", True)))
            elif op == "expect_enabled":
                r = self.expect_enabled()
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
        seq, rgb = self._frame()
        st = self.m.status_dict()
        return {"state": st.get("state"), "mode_selector": st.get("mode_selector"),
                "fps": st.get("fps"), "frame_seq": seq,
                "composed_frames": st.get("composed_frames"),
                "recording": is_recording(rgb) if rgb else False,
                **(menu_state(rgb) if rgb else {"menu_open": False, "focus": None, "tab": None, "row": None})}

    def screenshot_png(self, scale: int = 1) -> bytes:
        _, rgb = self._frame()
        if not rgb:
            raise RuntimeError("no scanout frame yet")
        return png(rgb, self.m.frame_w or W, self.m.frame_h or H, max(1, min(int(scale), 4)))
