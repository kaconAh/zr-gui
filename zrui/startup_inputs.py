# SPDX-License-Identifier: GPL-2.0-or-later
"""Small immutable facts about launch inputs, local to this server process.

Never retain an image, writable media, run identity or a resolved command line.
Each boot still chooses the firmware, reads its receipt and applies today's options.
"""
from __future__ import annotations

import functools
import hashlib
import json
import os
from pathlib import Path


def _version(st):
    # Include ctime even when a build tool preserves mtime and the file size.
    return st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns


def _read(path, version, extract):
    with path.open("rb") as stream:
        if _version(os.fstat(stream.fileno())) != version:
            raise OSError(f"{path} changed before it could be read")
        result = extract(stream)
        if _version(os.fstat(stream.fileno())) != version or _version(path.stat()) != version:
            raise OSError(f"{path} changed while it was being read")
    return result


# Separate limits keep large launch records from displacing the tiny scalar entries.
_CACHES = {key: functools.lru_cache(maxsize=n)(_read) for key, n in (
    ("digest", 64), ("capabilities", 16), ("menu", 16), ("command", 8))}


def enabled() -> bool:
    return os.environ.get("ZR_PERF_CACHE") != "0"


def stats() -> dict:
    return {"enabled": enabled(), **{k: v.cache_info()._asdict() for k, v in _CACHES.items()}}


def _load(kind, path, extract):
    path = Path(path)
    st = path.stat()
    cacheable = enabled() and (kind != "command" or st.st_size <= 64 * 1024)
    read = _CACHES[kind] if cacheable else _read
    return read(path, _version(st), extract)


def _digest(stream):
    return hashlib.file_digest(stream, "sha256").hexdigest()


def sha256(path: Path) -> str:
    """For selecting immutable launch inputs only. Evidence uses identity.sha256."""
    return _load("digest", path, _digest)


def _command(stream):
    args = json.load(stream)["command"]
    if not isinstance(args, list) or not all(isinstance(arg, str) for arg in args):
        raise ValueError("the launch record must contain a list of command arguments")
    return tuple(args)


def command(path: Path) -> list[str]:
    return list(_load("command", path, _command))


_OPTIONS = (b"zr-no-standby-model", b"raw-source-pacing-model", b"zr-card-guest-time",
            b"zr-rgb-zone-model", b"zr-card-cache-sync")
_CHUNK = 16 << 20


def _scan(stream) -> frozenset[bytes]:
    # These property names tend to be close in the executable. Prefer the area
    # near a known hit, with a full search for other layouts and older binaries.
    pending = set(_OPTIONS)
    overlap = max(map(len, _OPTIONS)) - 1
    tail = b""
    # Avoid allocating and then shrinking a 16 MiB buffer for a shorter file.
    # On macOS those reallocated blocks can remain resident across many boots.
    remaining = os.fstat(stream.fileno()).st_size
    while pending and remaining:
        size = min(_CHUNK, remaining)
        data = tail + stream.read(size)
        if len(data) != len(tail) + size:
            raise OSError("the emulator binary was truncated during startup")
        remaining -= size
        anchor = data.find(_OPTIONS[0])
        if anchor >= 0:
            pending.difference_update(name for name in _OPTIONS
                                      if data.find(name, max(0, anchor - 65536), anchor + 65536) >= 0)
        pending = {name for name in pending if name not in data}
        tail = data[-overlap:]
        del data
    return frozenset(_OPTIONS).difference(pending)


def capabilities(binary: str | Path) -> frozenset[bytes]:
    path = Path(binary)
    return _load("capabilities", path, _scan) if path.is_file() else frozenset()
