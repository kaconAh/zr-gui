# SPDX-License-Identifier: GPL-2.0-or-later
"""LCD frames from QEMU through shared memory; the producer is qemu/nikon-zr-scanout-shm.h.

The name is unlinked as soon as the memory exists and QEMU inherits the descriptor, so no
crash, failed start or kill -9 of either process can leave anything behind, and instances
cannot meet. Shared memory is not backed by a volume: a frame costs no disk writes."""
from collections import deque
import mmap
import os
import secrets
import select
import struct
import threading
import time

MAGIC = 0x314D4353525A
SLOTS, DATA = 3, 16384
SLOT_BYTES = 16 << 20          # largest frame the board composes; untouched pages cost nothing
_WORD = struct.Struct("<Q")
_SLOT = struct.Struct("<QIIQ")


class FrameHistory:
    """Optional ordered HTTP delivery. All access is under the run's frame condition.

    The ordinary live view and AI requests always use the latest picture. Only
    an ordered reader renews this short subscription. Retain immutable RGB
    references, never the rotating producer slots or an old run's pictures.
    """

    CAPACITY = 8
    MAX_BYTES = 24 << 20
    IDLE_S = 2.0  # Longer than two 0.8 s long polls.

    def __init__(self):
        self.enabled = os.environ.get("ZR_PERF_CACHE") != "0"
        self._frames: deque[tuple[int, int, int, bytes, int]] = deque()
        self._bytes = self._hits = self._misses = 0
        self._until = 0.
        self._media = None

    def _expire(self, now: float, media: int | None = None) -> None:
        changed = media is not None and media != self._media
        if changed:
            self._hits = self._misses = 0
            self._media = media
        if now >= self._until or changed:
            self._frames.clear()
            self._bytes = 0
            self._until = 0.

    def publish(self, now: float, media: int, seq: int, w: int, h: int, rgb: bytes, composed: int) -> None:
        if not self._until:
            return
        self._expire(now, media)
        if not self._until:
            return
        while self._frames and (len(self._frames) >= self.CAPACITY or self._bytes + len(rgb) > self.MAX_BYTES):
            self._bytes -= len(self._frames.popleft()[3])
        if len(rgb) <= self.MAX_BYTES:
            self._frames.append((seq, w, h, bytes(rgb), composed))
            self._bytes += len(rgb)

    def next_after(self, after: int, media: int) -> tuple[int, int, int, bytes, int] | None:
        now = time.monotonic()
        self._expire(now, media)
        if not self.enabled or media % 2:
            return None
        self._until = now + self.IDLE_S
        if after <= 0:
            return None  # A fresh reader must start with the live picture.
        next_frame = next((f for f in self._frames if f[0] > after), None)
        if next_frame and next_frame[0] == after + 1:
            self._hits += 1
        elif next_frame:
            self._misses += 1  # Any gap remains visible to the reader via X-Frame-Seq.
        return next_frame

    def stats(self) -> dict:
        if self._until:
            self._expire(time.monotonic())
        return dict(active=bool(self._until), frames=len(self._frames), bytes=self._bytes,
                    media_generation=self._media,
                    hits=self._hits, misses=self._misses)


def _anonymous(size: int) -> int:
    from _posixshmem import shm_open, shm_unlink   # what multiprocessing.shared_memory uses
    while True:
        name = f"/zrui-{os.getpid():x}-{secrets.token_hex(6)}"     # macOS allows 31 characters
        try:
            fd = shm_open(name, os.O_RDWR | os.O_CREAT | os.O_EXCL, mode=0o600)
            break
        except FileExistsError:
            continue
    try:
        shm_unlink(name)
        os.ftruncate(fd, size)
    except BaseException:
        os.close(fd)
        raise
    return fd


class ScanoutShm:
    """One run's channel. Pass child_fds and env to the child, then call started()."""

    def __init__(self, slot_bytes: int = SLOT_BYTES):
        size = DATA + SLOTS * slot_bytes
        self._mem = _anonymous(size)
        self._wake = self._child_wake = -1
        try:
            self._map = mmap.mmap(self._mem, size)
            self._wake, self._child_wake = os.pipe()
            os.set_blocking(self._wake, False)
        except BaseException:
            self.started()
            raise
        self._fence = threading.Lock()
        self.closed = False            # QEMU has ended
        self.composed = 0              # as of the last read()
        self.changed = 0               # producer's picture number, not the server's sequence
        self.published_at = 0          # composition that produced it, 0 from an older producer
        self.skipped = 0               # changed pictures replaced before the reader copied them

    @property
    def child_fds(self) -> tuple[int, int]:
        return self._mem, self._child_wake

    @property
    def env(self) -> str:
        return f"{self._mem},{self._child_wake}"

    def started(self) -> None:
        """Drop the child's ends; without this the end of QEMU would not be seen."""
        for name in ("_mem", "_child_wake"):
            if (fd := getattr(self, name)) >= 0:
                os.close(fd)
                setattr(self, name, -1)

    def close(self) -> None:
        self.started()
        if self._wake >= 0:
            os.close(self._wake)
            self._wake = -1
        self._map.close()

    def _word(self, offset: int) -> int:
        return _WORD.unpack_from(self._map, offset)[0]

    def _barrier(self) -> None:
        # Unlock followed by lock orders every earlier read before every later one.
        with self._fence:
            pass
        with self._fence:
            pass

    @property
    def attached(self) -> bool:
        """False for a binary without shared memory; it writes the file instead."""
        return self._word(0) == MAGIC

    def wait(self, timeout: float) -> bool:
        """True when QEMU composed something or ended since the last call."""
        if self.closed:
            return True
        poll = select.poll()           # select() fails on descriptors above 1023
        poll.register(self._wake, select.POLLIN)
        if not poll.poll(timeout * 1000):
            return False
        try:
            while data := os.read(self._wake, 4096):
                if len(data) < 4096:
                    return True
            self.closed = True
        except BlockingIOError:
            pass
        return True

    def still_current(self) -> bool:
        """Check the producer while the reader itself is blocked sampling QMP.

        Equal RGB does not establish that the DSP and bank state are unchanged.
        """
        composed = self._word(64)
        self._barrier()
        return composed == self.composed and self._word(72) >> 2 == self.changed

    def read(self) -> tuple[int, int, bytes] | None:
        """Newest picture if it changed since the last call. Updates `composed`."""
        composed = self._word(64)
        self._barrier()
        while (latest := self._word(72)) >> 2 != self.changed:
            changed, slot = latest >> 2, latest & 3
            at, data = 128 + 64 * slot, DATA + slot * self._word(8)
            self._barrier()
            lock = self._word(at)
            self._barrier()
            number, w, h, at_publish = _SLOT.unpack_from(self._map, at + 8)
            if not lock & 1 and number == changed:
                pixels = self._map[data:data + w * h * 3]
                self._barrier()
                if self._word(at) == lock:
                    self.skipped += changed - self.changed - 1
                    # The producer may replace the slot after our header read.
                    # The seqlock protects its composition number too. Previous
                    # producers leave this reserved word zero.
                    self.changed, self.composed = changed, max(composed, at_publish)
                    self.published_at = at_publish
                    return w, h, pixels
            # Overwritten meanwhile, so a newer picture is already there.
        self.composed = max(self.composed, composed)
        return None
