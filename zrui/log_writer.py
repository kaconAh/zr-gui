# SPDX-License-Identifier: GPL-2.0-or-later
"""A log file written by a thread of its own.

The caller drains QEMU's output pipe. While it waited for a busy disk the pipe filled up and
the next fprintf() stopped the guest, because the board prints under QEMU's global lock."""
import sys
import threading
from pathlib import Path


class LogWriter:
    FLUSH_S = 0.25

    def __init__(self, path: Path):
        self.path = path
        self._file = path.open("w", encoding="utf-8", errors="replace")
        self._cv = threading.Condition()
        self._lines: list[str] = []
        self._closing = False
        self._thread = threading.Thread(target=self._run, daemon=True, name=f"log {path.name}")
        self._thread.start()

    def write(self, line: str) -> None:
        with self._cv:
            self._lines.append(line)
            if len(self._lines) == 1:
                self._cv.notify()

    def close(self) -> None:
        """Returns when every line is in the file."""
        with self._cv:
            self._closing = True
            self._cv.notify()
        self._thread.join()

    def _run(self) -> None:
        failed = False
        while True:
            with self._cv:
                self._cv.wait_for(lambda: self._lines or self._closing)
                lines, self._lines = self._lines, []
                closing = self._closing
            try:
                if lines:
                    self._file.write("\n".join(lines) + "\n")
                    self._file.flush()
                if closing:
                    self._file.close()
            except OSError as e:           # disk full: keep the emulator running, say it once
                if not failed:
                    print(f"zrui: {self.path.name} is incomplete: {e}", file=sys.stderr, flush=True)
                failed = True
            if closing:
                return
            with self._cv:                 # collect a batch, but end at once on close()
                self._cv.wait_for(lambda: self._closing, self.FLUSH_S)
