# SPDX-License-Identifier: GPL-2.0-or-later
"""Publish settings only after the current guest completes its own save at power-off."""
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
# C2.00 section table, MAIN + 0x509e570: the settings sections with two copies.
# Each ends with a generation at size - 8 and ENDM at size - 4. The firmware
# writes only sections that differ from the stored copy.
_SECTIONS = {base: size for size, copies in (
    (0x80000, (0x071a0000, 0x07220000)), (0x60000, (0x06400000, 0x06460000)),
    (0x20000, (0x068e0000, 0x06cc0000, 0x06900000, 0x06ce0000, 0x06920000, 0x06d00000)),
) for base in copies}
# Header record of the shutdown. It ends with ENDM in a record of its own. Behind it
# every power-off adds a marker and the time, until the firmware starts a new header.
_HEADERS = {0x06940000: 0x80000, 0x06d20000: 0x80000}
_MAIN = (0x071a0000, 0x07220000)
_ALL = {**_SECTIONS, **_HEADERS}
# Standby of other firmware versions ends with one of these two copies.
_BANKS = (0x068e0000, 0x06cc0000)
_COMMIT = {_HEADER.pack(b"ZNOR", 1, base + 0x20000 - 4, 4) + b"ENDM" for base in _BANKS}
# Power-off of C2.00: state, mask of the steps begun, flags (byte 2: finished).
# State 1 saves the settings. State 5 begins the last step: it stops the services,
# which note folder, last file and free space of the card, and saves again. A camera
# started without that second save takes the number of an existing clip and loses the
# new one. Step bit 0 is missing when the power-off was cancelled.
SHUTDOWN_STATE_ADDR, SHUTDOWN_STATE_SIZE = 0xa03767994, 12


def switched_off(words: int) -> bool:
    """Whether the three words show a finished power-off."""
    return words & 0xffffffff == 5 and bool(words >> 32 & 1) and bool(words >> 80 & 0xff)


def _validate(f, start: int) -> dict:
    """Check all records for replay and every section written by this save.

    A section must be erased, programmed without a gap and closed with its
    generation and ENDM. An ENDM in a payload or in a previous save is no proof.
    """
    f.seek(0)
    pos = 0
    save: dict[int, dict] = {}      # sections begun by this save
    kept = set()                    # complete copies of the main settings section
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
        base = next((b for b, size in _ALL.items() if b <= offset < b + size), None)
        if base in _MAIN and not kind:
            kept.discard(base)
        elif base in _MAIN and offset == base + _ALL[base] - 4 and data == b"ENDM":
            kept.add(base)
        if pos >= start and base is not None:
            _section_record(save, base, kind, offset - base, n, data, pos)
        pos = following
    for base, part in save.items():
        if not part["closed"]:
            raise ValueError(f"NOR section {base:#x} is not complete")
    # Settings that have not changed are not written again.
    if not kept or pos == start:
        raise ValueError("the NOR log has no complete settings section")
    return {"nor_sections": {hex(b): p["generation"] for b, p in save.items() if b in _SECTIONS},
            "nor_bytes": pos, "nor_bytes_written": pos - start}


def _section_record(save, base, kind, at, n, data, pos):
    size, part = _ALL[base], save.get(base)
    if not kind:
        if at == 0 and (part is None or part["closed"]):
            save[base] = {"erased": n, "written": 0, "generation": None, "closed": False}
        elif part and not part["closed"] and at == part["erased"] and not part["written"] and at + n <= size:
            part["erased"] += n
        else:
            raise ValueError(f"unexpected NOR erase at {pos}")
        return
    if part and not part["closed"] and part["erased"] != size:
        raise ValueError(f"NOR section {base:#x} was not erased completely at {pos}")
    if base in _HEADERS:
        # Records behind the ENDM can also belong to the header of an earlier save.
        if part and not part["closed"]:
            if at != part["written"]:
                raise ValueError(f"incomplete NOR header at {pos}")
            part.update(written=at + n, closed=data == b"ENDM")
    elif part is None or part["closed"]:
        raise ValueError(f"NOR section {base:#x} written without an erase at {pos}")
    elif part["generation"] is not None:
        # NOR replay ANDs successive writes. A second generation record would
        # therefore not contain the value reported here.
        if at != size - 4 or data != b"ENDM":
            raise ValueError(f"invalid NOR commit after generation at {pos}")
        part["closed"] = True
    elif at == size - 8 and n == 4 and part["written"]:
        part["generation"] = int.from_bytes(data, "little")
        if part["generation"] > 0xfffffff0:
            raise ValueError(f"invalid NOR generation at {pos}")
    elif at == part["written"] and at + n <= size - 8:
        part["written"] += n
    else:
        raise ValueError(f"incomplete NOR section at {pos}")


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
        self.phase("waiting for the NOR write", format="NOR", nor_bytes_before=size)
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
            # Read the state before the log: nothing is written after the power-off has finished.
            off = m.c200 and switched_off(m.ai._read(SHUTDOWN_STATE_ADDR, SHUTDOWN_STATE_SIZE))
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
            if length >= size + 20 and (off or not m.c200):
                with m.nor_log.open("rb") as source:
                    source.seek(length - 20)
                    if off or source.read(20) in _COMMIT:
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
            elif off:
                raise RuntimeError("the camera switched off without a NOR write")
            # Old binaries emit no event. This fallback also checks for child
            # exit and keeps the idle watchdog alive during guest standby.
            m._nor_changed.wait(min(.2 if m.c200 else 1.0, self.remaining()))

    def run(self):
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
                if m.c200:
                    # The power switch of the body. The firmware stops its devices,
                    # finishes the card and writes the settings that have changed.
                    self.phase("switching the camera off", format="NOR")
                    if ai._read(SHUTDOWN_STATE_ADDR):
                        raise RuntimeError("the camera is already switching off")
                    m.switch_off()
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
