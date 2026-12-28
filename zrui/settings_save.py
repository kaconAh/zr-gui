# SPDX-License-Identifier: GPL-2.0-or-later
"""Publish settings only after the current guest completes its own save."""
from contextlib import contextmanager
import math
import os
from pathlib import Path
import re
import struct
import tempfile
import threading
import time


_HEADER = struct.Struct("<4sIII")
# C2.00 section table, MAIN + 0x509e728. Standby finishes with one of
# these two copies. Other sections and even fault dumps also grow the log.
_BANKS = (0x068e0000, 0x06cc0000)
_SIZE = 0x20000
_COMMIT = {_HEADER.pack(b"ZNOR", 1, base + _SIZE - 4, 4) + b"ENDM" for base in _BANKS}


def _validate(f, start: int) -> dict:
    """Check all records for replay and the final section for this save.

    An ENDM in a payload, a previous save or another section cannot finish
    the operation. Require erase, contiguous program, generation and tag.
    """
    f.seek(0)
    pos = written = erased = 0
    bank = generation = None
    committed = False
    while header := f.read(_HEADER.size):
        if len(header) != _HEADER.size:
            raise ValueError(f"short NOR header at {pos}")
        tag, kind, offset, n = _HEADER.unpack(header)
        # Match the controller's aligned erase sizes and page-program limits.
        if (tag != b"ZNOR" or kind > 1 or n == 0 or offset + n > 128 << 20 or
                (not kind and (n not in (4096, 32768, 65536) or offset % n)) or
                (kind and (n % 4 or offset % 4 or (offset % 256) + n > 256))):
            raise ValueError(f"invalid NOR record at {pos}")
        data = f.read(n) if kind else b""
        if kind and len(data) != n:
            raise ValueError(f"short NOR payload at {pos}")
        following = pos + _HEADER.size + len(data)
        if pos < start < following:
            raise ValueError("the save began inside a NOR record")
        if pos >= start:
            if committed:
                raise ValueError(f"unexpected record after final NOR section at {pos}")
            if generation is not None:
                # NOR replay ANDs successive writes. A second generation
                # record would therefore not contain the value reported here.
                if offset != bank + _SIZE - 4 or header + data not in _COMMIT:
                    raise ValueError(f"invalid NOR commit after generation at {pos}")
                committed = True
            elif not kind and offset in _BANKS:
                bank, written, erased = offset, 0, n
            elif bank is not None and bank <= offset < bank + _SIZE:
                if not kind and offset == bank + erased and not written and erased + n <= _SIZE:
                    erased += n
                elif kind and erased == _SIZE and offset == bank + written and written + n <= _SIZE - 8:
                    written += n
                elif kind and offset == bank + _SIZE - 8 and n == 4 and written:
                    generation = int.from_bytes(data, "little")
                    if generation > 0xfffffff0:
                        raise ValueError(f"invalid NOR generation at {pos}")
                else:
                    raise ValueError(f"incomplete NOR section at {pos}")
        pos = following
    if not committed:
        raise ValueError("missing final NOR section generation or ENDM")
    return {"nor_generation": generation, "nor_bank": hex(bank), "nor_bytes": pos,
            "nor_bytes_written": pos - start}


def _stamp(st):
    return st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns


def _stat(path):
    try:
        return _stamp(path.stat())
    except FileNotFoundError:
        return None


class SettingsSave:
    def __init__(self, machine, restart, name, timeout):
        self.start = time.monotonic()
        if not math.isfinite(timeout) or not 0 < timeout <= threading.TIMEOUT_MAX:
            raise ValueError("a finite positive settings timeout is required")
        self.end = self.start + timeout
        self.m = machine
        self.proc = machine.proc
        self.media = machine.media_generation
        self.name = re.sub(r"[^A-Za-z0-9._-]", "_", name or machine.run_id)
        self.restart = restart
        self.status = {"state": "starting", "restart": restart, "run_id": machine.run_id}

    def phase(self, state, **kw):
        self.status.update(state=state, elapsed_s=round(time.monotonic() - self.start, 3), **kw)

    def remaining(self):
        if (self.m.proc is not self.proc or self.m._stop_evt.is_set() or
                self.proc is None or self.proc.poll() is not None):
            raise RuntimeError("camera was restarted/stopped during the save")
        if self.m.firmware_fault:
            raise RuntimeError(f"firmware fault during the save: {self.m.firmware_fault}")
        if self.media % 2 or self.media != self.m.media_generation:
            raise RuntimeError("card changed during the save")
        left = self.end - time.monotonic()
        if left <= 0:
            raise TimeoutError(f"settings save timeout during {self.status['state']}")
        return left

    @contextmanager
    def transition(self):
        if not self.m._transition_lock.acquire(timeout=self.remaining()):
            raise TimeoutError("settings save timeout waiting for the camera")
        try:
            self.remaining()
            yield
        finally:
            self.m._transition_lock.release()

    def publish(self, dst, write, verify):
        dst.parent.mkdir(exist_ok=True)
        with tempfile.NamedTemporaryFile(dir=dst.parent, delete=False) as f:
            tmp = Path(f.name)
            try:
                info = write(f)
                f.flush()
                os.fsync(f.fileno())
                f.close()
                with self.transition(), self.m.lock:
                    verify()
                    self.remaining()
                    tmp.replace(dst)
            finally:
                tmp.unlink(missing_ok=True)
        self.status.update(saved=str(dst), **info)

    def native(self, before):
        m = self.m
        size = before[2] if before else 0
        self.phase("waiting for the standby NOR write", format="NOR", nor_bytes_before=size)
        last = size
        identity = before[:2] if before else None
        first_guest = None
        while True:
            self.remaining()
            m.last_activity = time.time()
            # Report progress from the existing timer sampler. It can go stale
            # while the host stalls and is never evidence of a finished write.
            host = time.monotonic()
            self.status["elapsed_s"] = round(host - self.start, 3)
            clock = getattr(m, "ai_clock", None)
            if clock and clock[0] == self.status["run_id"]:
                if first_guest is None:
                    first_guest = clock[2]
                self.status.update(guest_elapsed_s=round((clock[2] - first_guest) / 1e9, 3),
                                   clock_age_s=round(max(0, host - clock[1]), 3))
            else:
                self.status.update(guest_elapsed_s=None, clock_age_s=None)
            # Clear before looking: a commit racing the read wakes the next wait.
            m._nor_changed.clear()
            now = _stat(m.nor_log)
            length = now[2] if now else 0
            if (identity and (not now or now[:2] != identity)) or length < last:
                raise RuntimeError("NOR log was replaced or truncated during save")
            if now:
                identity = now[:2]
            self.status["nor_bytes_now"] = length
            if length != last:
                if last == size:
                    self.phase("NOR write running", nor_write_after_s=round(time.monotonic() - self.start, 3))
                last = length
                if length >= size + 20:
                    with m.nor_log.open("rb") as source:
                        source.seek(length - 20)
                        if source.read(20) in _COMMIT:
                            def verify():
                                if _stamp(os.fstat(source.fileno())) != now or _stat(m.nor_log) != now:
                                    raise RuntimeError("NOR log changed while publishing")

                            def copy(f):
                                source.seek(0)
                                left = length
                                while left:
                                    self.remaining()
                                    chunk = source.read(min(left, 1 << 20))
                                    if not chunk:
                                        raise RuntimeError("NOR log shrank while copying")
                                    left -= f.write(chunk)
                                return _validate(f, size)

                            self.publish(m.runs_root / "nor-saved" / (self.name + ".nor"), copy, verify)
                            return
            # Old binaries emit no event. This fallback also checks for child
            # exit and keeps the idle watchdog alive during guest standby.
            m._nor_changed.wait(min(1.0, self.remaining()))

    def run(self, load_presets):
        m, ai = self.m, self.m.ai
        acquired = False
        try:
            self.phase("waiting for the recipe queue")
            while not acquired:
                acquired = ai.recipe_lock.acquire(timeout=min(self.remaining(), .5))
            ai.recipe_owner = "settings save"
            self.status["queued_s"] = round(time.monotonic() - self.start, 3)
            with ai.operation(timeout=self.remaining()):
                if not m.persist_settings:
                    raise RuntimeError("NOR persistence is disabled")
                before = _stat(m.nor_log)
                self.phase("standby timer 1 min", format="NOR")
                if m.c200:
                    steps = load_presets()["standby-1m"]["steps"]
                    self.status["recipe"] = ai.run_recipe(steps, "standby-1m").get("steps")
                    if m.c200 and ai._read(0xa040997c0) != 6:
                        raise RuntimeError("firmware did not arm the one-minute standby timer")
                self.native(before)
            if self.restart:
                self.phase("restarting")
                with self.transition():
                    m.restart()
                    self.proc = m.proc
                    self.status["restarted_run_id"] = m.run_id
            self.remaining()
            self.phase("done", ok=True)
        except Exception as e:
            self.phase("failed", error=str(e), ok=False, timeout=isinstance(e, TimeoutError))
        finally:
            if acquired:
                ai.recipe_owner = ""
                ai.recipe_lock.release()
