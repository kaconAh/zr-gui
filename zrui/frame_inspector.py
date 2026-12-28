"""Bounded circular-buffer Frame Inspector for ZRgui Parity & Debug.

Disabled by default (enabled=False) so normal ZRgui usage incurs zero memory
and zero CPU overhead. Stores zlib-compressed RGB24 frames alongside Engine
1548 bank/address/generation telemetry, supports layer/alpha inspection,
2-frame amplified diff with changed-region bounding box, event timeline, and
self-contained reproduction bundle export.
"""
from __future__ import annotations

import base64
from collections import deque
from copy import deepcopy
from dataclasses import dataclass, field
import threading
import time
from typing import Any
import zlib


def _capture_meta(seq: int, meta: dict[str, Any] | None) -> dict[str, Any]:
    """Keep raw diagnostics for export, but only associate a complete sample with its own pixels."""
    snapshot = deepcopy(meta or {})
    if not isinstance(snapshot.get("telemetry"), dict):
        snapshot["telemetry"] = {}
    sample = snapshot["telemetry"]
    if sample.get("valid") is not True:
        error = sample.get("error") or "No valid observation for this frame"
    elif not (sample.get("boot_id") and sample.get("run_id")
              and type(sample.get("seq")) is int and sample["seq"] > 0
              and type(sample.get("media_generation")) is int and not sample["media_generation"] % 2):
        error = "Missing observation sequence or unstable camera generation"
    elif sample.get("start_frame") != seq or sample.get("end_frame") != seq:
        error = "Observation crossed an LCD frame boundary"
    else:
        return snapshot
    sample.update(valid=False, error=error)
    return snapshot


def _observed(meta: dict[str, Any]) -> tuple[dict, dict, dict]:
    if not meta["telemetry"]["valid"]:
        return {}, {}, {}
    return meta.get("scanout") or {}, meta.get("sync") or {}, meta.get("lut_lifecycle") or {}


def _dense_diff(a: bytes, b: bytes, w: int, h: int, gain: int):
    """Whole-picture changes. Keep the standard-library-only launcher usable."""
    try:
        from PIL import Image, ImageChops
    except ImportError:
        return None
    delta = ImageChops.difference(Image.frombytes("RGB", (w, h), a), Image.frombytes("RGB", (w, h), b))
    red, green, blue = delta.split()
    peak = ImageChops.lighter(ImageChops.lighter(red, green), blue)
    bounds = peak.getbbox()
    bbox = None
    if bounds:
        x, y, right, bottom = bounds
        bbox = [x, y, right - x, bottom - y]
    amplified = delta.point([min(255, v * gain) for v in range(256)] * 3)
    return amplified.tobytes(), w * h - peak.histogram()[0], peak.getextrema()[1], bbox


@dataclass
class InspectorFrame:
    seq: int
    timestamp_ms: int
    width: int
    height: int
    rgb_z: bytes
    alpha_z: bytes | None = None
    video_z: bytes | None = None
    meta: dict[str, Any] = field(default_factory=dict)


class FrameInspectorRing:
    def __init__(self, capacity: int = 32) -> None:
        self._lock = threading.Lock()
        self._epoch = 0
        self.enabled: bool = False
        self.paused: bool = False
        self._capacity: int = max(4, min(128, int(capacity)))
        self._frames: deque[InspectorFrame] = deque(maxlen=self._capacity)
        self._timeline: deque[dict[str, Any]] = deque(maxlen=128)

    @property
    def capacity(self) -> int:
        return self._capacity

    @property
    def epoch(self) -> int:
        with self._lock:
            return self._epoch

    def configure(
        self,
        *,
        enabled: bool | None = None,
        paused: bool | None = None,
        capacity: int | None = None,
        clear: bool = False,
    ) -> dict[str, Any]:
        with self._lock:
            if (clear or enabled is not None and enabled != self.enabled
                    or paused is not None and paused != self.paused):
                self._epoch += 1
            if clear:
                self._frames.clear()
                self._timeline.clear()
            if capacity is not None:
                cap = max(4, min(128, int(capacity)))
                if cap != self._capacity:
                    self._capacity = cap
                    self._frames = deque(list(self._frames)[-cap:], maxlen=cap)
            if enabled is not None:
                self.enabled = bool(enabled)
                if not self.enabled:
                    self.paused = False
            if paused is not None:
                self.paused = bool(paused)
            return self._status_locked()

    def record_frame(
        self,
        seq: int,
        width: int,
        height: int,
        rgb: bytes,
        meta: dict[str, Any] | None = None,
        *,
        alpha: bytes | None = None,
        video_rgb: bytes | None = None,
        epoch: int | None = None,
    ) -> bool:
        with self._lock:
            if not self.enabled or self.paused or (epoch is not None and epoch != self._epoch):
                return False
            epoch = self._epoch
        if width <= 0 or height <= 0 or len(rgb) != 3 * width * height:
            return False
        now_ms = int(time.time() * 1000)
        meta_copy = _capture_meta(seq, meta)
        rgb_z = zlib.compress(rgb, level=1)
        alpha_z = zlib.compress(alpha, level=1) if alpha else None
        video_z = zlib.compress(video_rgb, level=1) if video_rgb else None
        entry = InspectorFrame(
            seq=seq,
            timestamp_ms=now_ms,
            width=width,
            height=height,
            rgb_z=rgb_z,
            alpha_z=alpha_z,
            video_z=video_z,
            meta=meta_copy,
        )
        with self._lock:
            if self._epoch != epoch or not self.enabled or self.paused:
                return False
            self._frames.append(entry)
            scan, sync, lut = _observed(meta_copy)
            self._timeline.append(
                {
                    "seq": seq,
                    "ts_ms": now_ms,
                    "telemetry": meta_copy["telemetry"],
                    "lcd_frames": scan.get("frames"),
                    "req_bank": scan.get("requested_bank"),
                    "scan_bank": scan.get("scanned_bank"),
                    "l0_mask": scan.get("layer0_mask"),
                    "l1_mask": scan.get("layer1_mask"),
                    "raw_gen": lut.get("last_scanned_raw_gen"),
                    "lv1_gen": lut.get("last_scanned_lv1_gen"),
                    "fw_route": lut.get("fw_route"),
                    "fw_select": lut.get("fw_select"),
                    "sync_flags": sync.get("last_frame_flags"),
                    "sync_anomalies": sync.get("total_anomalies"),
                }
            )
            return True

    def _status_locked(self) -> dict[str, Any]:
        frames_out = []
        mem_bytes = 0
        for f in self._frames:
            mem_bytes += len(f.rgb_z) + (len(f.alpha_z) if f.alpha_z else 0) + (len(f.video_z) if f.video_z else 0)
            scan, sync, lut = _observed(f.meta)
            frames_out.append(
                {
                    "seq": f.seq,
                    "ts_ms": f.timestamp_ms,
                    "telemetry": dict(f.meta["telemetry"]),
                    "w": f.width,
                    "h": f.height,
                    "has_alpha": f.alpha_z is not None,
                    "has_video": f.video_z is not None,
                    "req_bank": scan.get("requested_bank"),
                    "scan_bank": scan.get("scanned_bank"),
                    "color_addr": scan.get("color"),
                    "alpha_addr": scan.get("alpha"),
                    "video_y": scan.get("video_y"),
                    "video_uv": scan.get("video_uv"),
                    "l0_mask": scan.get("layer0_mask"),
                    "l1_mask": scan.get("layer1_mask"),
                    "raw_gen": lut.get("last_scanned_raw_gen"),
                    "lv1_gen": lut.get("last_scanned_lv1_gen"),
                    "fw_route": lut.get("fw_route"),
                    "fw_select": lut.get("fw_select"),
                    "sync_flags": sync.get("last_frame_flags"),
                }
            )
        return {
            "enabled": self.enabled,
            "paused": self.paused,
            "capacity": self._capacity,
            "count": len(self._frames),
            "has_alpha": any(f.alpha_z for f in self._frames),
            "has_video": any(f.video_z for f in self._frames),
            "memory_kb": round(mem_bytes / 1024.0, 1),
            "frames": frames_out,
            "timeline": deepcopy(list(self._timeline)[-40:]),
        }

    def status(self) -> dict[str, Any]:
        with self._lock:
            return self._status_locked()

    def _find_locked(self, seq: int | None) -> InspectorFrame | None:
        if not self._frames:
            return None
        if seq is None:
            return self._frames[-1]
        for f in self._frames:
            if f.seq == seq:
                return f
        return None

    def get_frame_rgb(self, seq: int | None = None, view: str = "composed") -> tuple[int, int, bytes] | None:
        with self._lock:
            f = self._find_locked(seq)
            if f is None:
                return None
            w, h = f.width, f.height
            rgb_z, alpha_z, video_z = f.rgb_z, f.alpha_z, f.video_z

        if view == "alpha":
            if alpha_z is not None:
                aa = zlib.decompress(alpha_z)
                if len(aa) == w * h:
                    out = bytearray(w * h * 3)
                    out[0::3] = out[1::3] = out[2::3] = aa
                    return w, h, bytes(out)
            return None
        if view == "video":
            return (w, h, zlib.decompress(video_z)) if video_z else None
        if view != "composed":
            return None
        return w, h, zlib.decompress(rgb_z)

    def compute_diff(
        self, seq_a: int, seq_b: int, gain: int = 4
    ) -> tuple[int, int, bytes, dict[str, Any]] | None:
        with self._lock:
            fa = self._find_locked(seq_a)
            fb = self._find_locked(seq_b)
            if fa is None or fb is None or (fa.width, fa.height) != (fb.width, fb.height):
                return None
            if any(fa.meta["telemetry"].get(k) != fb.meta["telemetry"].get(k)
                   for k in ("boot_id", "run_id", "media_generation")):
                return None
            w, h = fa.width, fa.height
            za, zb = fa.rgb_z, fb.rgb_z

        a = zlib.decompress(za)
        b = zlib.decompress(zb)
        stride = 3 * w
        rows = [y for y in range(h) if a[y * stride:(y + 1) * stride] != b[y * stride:(y + 1) * stride]]
        # A small outline or HUD update costs only the differing scanlines.
        result = _dense_diff(a, b, w, h, gain) if len(rows) * 4 > h else None
        if result is None:
            result = self._diff_rows(a, b, w, h, gain, rows)
        out, changed_px, max_delta, bbox = result
        stats = {
            "seq_a": seq_a,
            "seq_b": seq_b,
            "width": w,
            "height": h,
            "changed_pixels": changed_px,
            "changed_ratio": round(changed_px / (w * h), 6),
            "max_channel_delta": max_delta,
            "changed_bbox": bbox,
        }
        return w, h, out, stats

    @staticmethod
    def _diff_rows(a: bytes, b: bytes, w: int, h: int, gain: int, rows: list[int]):
        out = bytearray(w * h * 3)
        changed_px = 0
        max_delta = 0
        min_x, min_y = w, h
        max_x, max_y = -1, -1

        for y in rows:
            row_off = y * w * 3
            for x in range(w):
                o = row_off + x * 3
                dr = abs(a[o] - b[o])
                dg = abs(a[o + 1] - b[o + 1])
                db = abs(a[o + 2] - b[o + 2])
                mx = dr if dr >= dg and dr >= db else (dg if dg >= db else db)
                if mx > 0:
                    changed_px += 1
                    if mx > max_delta:
                        max_delta = mx
                    if x < min_x:
                        min_x = x
                    if x > max_x:
                        max_x = x
                    if y < min_y:
                        min_y = y
                    if y > max_y:
                        max_y = y
                    out[o] = min(255, dr * gain)
                    out[o + 1] = min(255, dg * gain)
                    out[o + 2] = min(255, db * gain)

        bbox = [min_x, min_y, max_x - min_x + 1, max_y - min_y + 1] if changed_px > 0 else None
        return bytes(out), changed_px, max_delta, bbox

    def export_bundle(
        self,
        seq: int | None = None,
        compare_seq: int | None = None,
        extra_state: dict[str, Any] | None = None,
    ) -> dict[str, Any] | None:
        with self._lock:
            f = self._find_locked(seq)
            if f is None:
                return None
            timeline = list(self._timeline)
        # A retained frame is immutable. Encoding a large capture must not
        # block recording or clearing the ring.
        snap = {
            "seq": f.seq,
            "timestamp_ms": f.timestamp_ms,
            "width": f.width,
            "height": f.height,
            "meta": deepcopy(f.meta),
            "rgb_zlib_b64": base64.b64encode(f.rgb_z).decode("ascii"),
        }
        bundle: dict[str, Any] = {
            "format": "zr-frame-inspector-repro-v1",
            "exported_ms": int(time.time() * 1000),
            "frame": snap,
            "timeline": deepcopy(timeline),
            "extra_state": extra_state or {},
        }
        if compare_seq is not None:
            diff_res = self.compute_diff(compare_seq, snap["seq"])
            if diff_res is not None:
                _, _, _, stats = diff_res
                bundle["diff_stats"] = stats
        return bundle
