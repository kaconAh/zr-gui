# SPDX-License-Identifier: GPL-2.0-or-later
"""Optional structured decoder log (ZRUI_DECODER_LOG=1): <run_dir>/decoder-events.jsonl.

Built from the ZR_WAVE5_TRACE lines QEMU already prints, so the model has no second code path.
One JSON object per line: event (create, probe, decode, flush, end or a failure),
instance, open (counts decoder openings, instances are reused), sequence (INIT or FLUSH),
clip, host_s, model_ns, frame (cumulative DMA writes), slot (decoded buffer),
output (successful picture write), display (separate presentation order index), waiting
(display buffers the firmware still holds). None of these proves LCD presentation.
The clip name is read from guest RAM by the writer thread, never by the thread that drains
QEMU's output: a QMP call there could block the emulator.
"""
from __future__ import annotations

import json
import queue
import re
import threading
import time
from pathlib import Path

CREATE = re.compile(r"Z9_WAVE5_DEC_CREATE idx=(\d+) mode=(\d+)")
PROBE = re.compile(r"Z9_WAVE5_DEC_INIT_SEQ_OK (\d+)x(\d+) .*?depth=(\d+) fps=(\d+)/(\d+) min_fb=(\d+)")
PROBE_FAIL = re.compile(r"Z9_WAVE5_DEC_INIT_SEQ error (.*)")
STEP = re.compile(r"Z9_W5T DEC_PIC idx=(\d+) .*?len=(\d+) .*?end=(\d+) .*?consumed=(\d+) "
                  r".*?ok=(\d+) frame=(-?\d+) type=(\d+)(?: poc=(?P<poc>-?\d+) display=(?P<display>-?\d+))? "
                  r"flag=(?P<flag>[0-9a-f]+)(?: written=(?P<written>[01]) damaged=(?P<damaged>[01]))?")
COMMAND = re.compile(r"Z9_W5T ns=(-?\d+) cmd=([0-9a-f]+) idx=(\d+) ok=(\d+) .*?pics=(\d+)")
CODEC = {0: "hevc", 2: "h264"}
CMD_FLUSH, CMD_FINISH, CMD_INIT_SEQ, CMD_DEC_PIC = 0x10, 0x20, 0x40, 0x100
MAX_BYTES = 8 * 1024 * 1024


class DecoderLog:
    def __init__(self, path: Path, clip=None, max_bytes: int = MAX_BYTES):
        self.path, self.clip, self.max_bytes = path, clip, max_bytes
        self.dropped = 0
        self.open: dict[int, dict] = {}
        self._opened = 0
        self._steps: dict[int, dict] = {}
        self._pictures: dict[int, int] = {}
        self._probe: dict = {}
        self._flush_error = None
        self._t0 = time.monotonic()
        self._q: queue.Queue = queue.Queue(maxsize=4096)
        self._closing = threading.Event()
        self._thread = threading.Thread(target=self._write, daemon=True)
        self._thread.start()

    def feed(self, line: str) -> None:
        """Called for every line of QEMU output: cheap reject first, never blocks."""
        if not line.startswith("Z9_W") or self._closing.is_set():
            return
        for event in self.parse(line):
            event["host_s"] = round(time.monotonic() - self._t0, 3)
            try:
                self._q.put_nowait(event)
            except queue.Full:
                self.dropped += 1

    def parse(self, line: str) -> list[dict]:
        if m := CREATE.match(line):
            self._opened += 1
            idx = int(m[1])
            self.open[idx] = {"open": self._opened, "sequence": 0, "codec": CODEC.get(int(m[2]), f"mode-{m[2]}")}
            self._pictures[idx] = 0
            self._steps.pop(idx, None)
            self._probe = {}
            self._flush_error = None
            return [{"event": "create", "instance": idx, **self.open[idx]}]
        if m := PROBE.match(line):
            w, h, depth, n, d, fb = map(int, m.groups())
            self._probe = {"event": "probe", "width": w, "height": h, "depth": depth,
                           "fps": round(n / d, 3) if d else None, "min_fb": fb}
            return []
        if m := PROBE_FAIL.match(line):
            self._probe = {"event": "probe_failed", "error": m[1]}
            return []
        if line.startswith("Z9_WAVE5_DEC_FLUSH error "):
            self._flush_error = line.removeprefix("Z9_WAVE5_DEC_FLUSH error ")
            return []
        if m := STEP.match(line):
            idx = int(m[1])
            if idx in self.open:
                # Legacy traces used a boolean frame value. With POC it is a
                # buffer index, including zero, and -1 means no new picture.
                slot = int(m[6]) if m["poc"] is not None else None
                self._steps[idx] = {
                    "decoder_ok": m[5] == "1", "bytes": int(m[2]), "consumed": int(m[4]),
                    "stream_end": m[3] == "1", "slot": slot, "type": int(m[7]),
                    "decoded": slot >= 0 if slot is not None else m[6] == "1",
                    "poc": int(m["poc"]) if m["poc"] else None,
                    "display": int(m["display"]) if m["display"] else None,
                    "waiting": int(m["flag"], 16).bit_count(),
                    "written": m["written"] == "1" if m["written"] else None,
                    "damaged": m["damaged"] == "1" if m["damaged"] else None,
                }
            return []
        m = COMMAND.match(line)
        if not m:
            return []
        cmd, idx = int(m[2], 16), int(m[3])
        # Probe/flush lines carry no instance ID and only describe the
        # immediately following command. DEC_PIC records do carry an ID.
        probe, self._probe = self._probe, {}
        flush_error, self._flush_error = self._flush_error, None
        if idx not in self.open:        # an encoder instance
            return []
        ok, pictures = m[4] == "1", int(m[5])
        step = self._steps.pop(idx, {})
        previous = self._pictures[idx]
        self._pictures[idx] = pictures
        if ok and cmd in (CMD_INIT_SEQ, CMD_FLUSH):
            self.open[idx]["sequence"] += 1
        base = {"instance": idx, **self.open[idx], "model_ns": int(m[1]), "frame": pictures}
        if cmd == CMD_FINISH:
            if not ok:
                return [{"event": "end_failed", **base}]
            # DESTROY clears the instance before the command trace is printed.
            base["frame"] = max(previous, pictures)
            self.open.pop(idx)
            self._pictures.pop(idx)
            return [{"event": "end", **base}]
        if cmd == CMD_FLUSH:
            if not ok or flush_error:
                return [{"event": "flush_failed", "error": flush_error or "command_failed", **base}]
            return [{"event": "flush", **base}]
        if cmd == CMD_INIT_SEQ:
            if not ok or not probe:
                probe["event"] = "probe_failed"
            return [{**probe, **base}]
        if cmd == CMD_DEC_PIC:
            # Earlier traces were emitted before DMA and could report a
            # decoded slot even if writing it failed. Only successful writes
            # increment the command's picture counter.
            if not step:
                return [{"event": "decode_failed", "error": "missing_step", "output": False, **base}]
            error = None
            if not ok or not step["decoder_ok"]:
                error = "command_failed" if not ok else "decoder_failed"
            elif step["damaged"]:
                error = "damaged"
            elif step["decoded"] and (step["written"] is False or pictures != previous + 1):
                error = "picture_not_written"
            elif not step["decoded"] and (step["written"] or pictures != previous):
                error = "unexpected_picture"
            if error:
                step["error"] = error
            return [{"event": "decode_failed" if error else "decode", **step, **base,
                     "output": not error and step["decoded"]}]
        return []

    def _write(self) -> None:
        size = 0
        full = False
        clips = {}
        marker = json.dumps({"event": "log_full", "max_bytes": self.max_bytes}) + "\n"
        with self.path.open("w", encoding="utf-8") as f:
            while not self._closing.is_set() or not self._q.empty():
                event = self._q.get()
                if event is None:
                    break
                if full:
                    self.dropped += 1
                    continue
                idx = event["instance"]
                key = event["open"], event["sequence"]
                if self.clip and event["event"] in ("create", "probe", "flush"):
                    try:
                        clip = self.clip()
                    except Exception:  # noqa: BLE001 - diagnostics must not end the log
                        clip = None
                    clips[idx] = (key, clip)
                previous_key, clip = clips.get(idx, (None, None))
                if key != previous_key:
                    clip = None
                if event["event"] == "end":
                    clips.pop(idx, None)
                line = json.dumps({**event, "clip": clip}) + "\n"
                # json.dumps escapes non-ASCII text, so characters count UTF-8 bytes.
                if size + len(line) + len(marker) > self.max_bytes:
                    full = True
                    self.dropped += 1
                    line = marker if size + len(marker) <= self.max_bytes else ""
                f.write(line)
                f.flush()
                size += len(line)

    def close(self, timeout: float = 3.0) -> None:
        self._closing.set()
        try:
            self._q.put_nowait(None)
        except queue.Full:
            pass  # The writer checks for a closed, empty queue after draining.
        self._thread.join(timeout)
