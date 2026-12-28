# SPDX-License-Identifier: GPL-2.0-or-later
"""Ready-state snapshots: start from a saved machine instead of a boot (docs/snapshot.md).

A snapshot is one directory of the store:
    meta.json   key parts and measurements
    state       QEMU migration stream without the RAM
    ram         board state and guest RAM, compressed (qemu/nikon-zr-snapshot.h)
    card.raw    clone of the card at the moment of the save, missing without a card
    start.raw   clone of the card the saved run started from: the card a later run must have
    nor.log     camera settings log at that moment, missing when there was none

It is used only when everything that shaped the boot is identical: binary, firmware and every
other file the command line names, all options, the QEMU environment, the card content and the
settings log. Compared by content, never by name or date.
"""
from __future__ import annotations

import contextlib
import errno
import fcntl
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import identity

FORMAT = 1
KEEP = 3
CHUNK = 4 << 20
# Read by QEMU, or by a library in it. Paths of one run are replaced by names before the hash.
ENV = re.compile(r"^(ZR_|WL_|NIKON_|QEMU_|G_|X264_|X265_|SVT_|AV_)")

# What the server decides for a run. It may act on the machine after the start.
SERVER = ("boot_mode", "direct_video", "english", "lens_attached", "battery_pct", "still_scene", "scene",
          "scene_mode", "faces", "audio_sim", "icount")
# ZRUI options that name a place or steer the server only. Every other one, a new one too, is part of the key.
PLACES = {"ZRUI_" + n for n in ("SNAPSHOT", "SNAPSHOT_STORE", "SNAPSHOT_AFTER_S", "BINARY_STORE", "NO_BINARY_COPY",
                                "FIRMWARE", "RUN_RECORD", "RUNS_DIR", "SOCKET_ROOT", "NOR_SEED", "NO_CLEANUP",
                                "IDLE_MIN", "QMP_CONNECT_S", "URL", "ALLOW_KILL_FOREIGN")}


class Refused(RuntimeError):
    """This run cannot be saved or restored. The text says why."""


def enabled() -> bool:
    return os.environ.get("ZRUI_SNAPSHOT", "0") == "1"


def server_option(name: str) -> bool:
    return name.startswith("ZRUI_") and name not in PLACES


def clone(src: Path, dst: Path) -> None:
    """Copy-on-write clone. Without file system support a sparse copy."""
    for command in (["cp", "-c", str(src), str(dst)], ["cp", "--reflink=auto", "--sparse=always", str(src), str(dst)],
                    ["cp", str(src), str(dst)]):
        if subprocess.run(command, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
            return
    raise OSError(f"cannot clone {src} to {dst}")


def _physical(fd: int, offset: int, length: int) -> tuple[int | None, int]:
    """(device offset, length) of the block run at offset, None when the system cannot tell."""
    if sys.platform != "darwin":
        return None, length
    log2phys = struct.Struct("=Iqq")        # struct log2phys, F_LOG2PHYS_EXT
    try:
        _, run, device = log2phys.unpack(fcntl.fcntl(fd, 65, log2phys.pack(0, length, offset)))
    except OSError:
        return None, length
    return (device, min(run, length)) if device >= 0 and run > 0 else (None, length)


class _NoExtents(Exception):
    """The file system cannot report sparse extents. Read the actual bytes."""


def _data(fd: int, size: int):
    """(start, end) of the parts of a sparse file that are no hole."""
    if not hasattr(os, "SEEK_DATA") or not hasattr(os, "SEEK_HOLE"):
        raise _NoExtents
    end = 0
    while end < size:
        try:
            try:
                start = os.lseek(fd, end, os.SEEK_DATA)
            except OSError as exc:
                if exc.errno == errno.ENXIO:    # SEEK_DATA only: a hole to EOF
                    return
                raise
            stop = os.lseek(fd, start, os.SEEK_HOLE)
        except OSError as exc:
            if exc.errno in (errno.EINVAL, errno.ENOTSUP, errno.EOPNOTSUPP, errno.ENOSYS):
                raise _NoExtents from exc
            raise
        if not end <= start < stop <= size:
            raise OSError(errno.EIO, "invalid sparse extent while comparing card images")
        yield start, stop
        end = stop


def _read_at(fd: int, length: int, offset: int) -> bytes | bytearray:
    """pread may return fewer bytes than requested even before EOF."""
    part = os.pread(fd, length, offset)
    if len(part) == length:
        return part
    data = bytearray(part)
    while part and len(data) < length:
        part = os.pread(fd, length - len(data), offset + len(data))
        data.extend(part)
    return data


def _same_range(x: int, y: int, start: int, end: int, shared: bool) -> bool:
    while start < end:
        run = end - start
        if shared:
            device, run = _physical(x, start, run)
            other, run = _physical(y, start, run)
            if device is not None and device == other:
                start += run
                continue
        run = min(run, CHUNK)
        left = _read_at(x, run, start)
        if len(left) != run or left != _read_at(y, run, start):
            return False
        start += run
    return True


def _version(st: os.stat_result) -> tuple:
    return st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns


def _target(path: Path | None) -> tuple | None:
    try:
        return _version(path.lstat()) if path is not None else None
    except FileNotFoundError:
        return None


def same_content(a: Path, b: Path) -> bool:
    """True only when every byte is equal. Blocks two clones still share are equal without a read,
    so a card that was only cloned costs a walk over its extents and not a read of its size."""
    with a.open("rb", buffering=0) as fa, b.open("rb", buffering=0) as fb:
        x, y = fa.fileno(), fb.fileno()
        sa, sb = os.fstat(x), os.fstat(y)
        if sa.st_size != sb.st_size:
            return False
        for fd in (x, y):
            os.fsync(fd)                    # delayed writes have no block yet
        shared = sa.st_dev == sb.st_dev
        try:
            for one, two in ((x, y), (y, x)):   # the second pass finds data over a hole of the first
                for start, end in _data(one, sa.st_size):
                    if not _same_range(one, two, start, end, shared):
                        return False
        except _NoExtents:
            if not _same_range(x, y, 0, sa.st_size, False):
                return False
        # A concurrent slot swap leaves both old descriptors readable.
        return _target(a) == _version(sa) and _target(b) == _version(sb)


def named_files(argv: list[str]) -> list[Path]:
    """Files the command line names, also inside option lists such as -M a=b,c=/x."""
    found = set()
    for word in argv[1:]:
        for text in (word, *(part.partition("=")[2] for part in word.split(","))):
            if "/" in text and os.path.exists(text):
                found.add(text)
    return [Path(p) for p in sorted(found)]


def scene_files(argv: list[str]) -> list[Path]:
    """Resolve the effective scene, including literal commas in QEMU option values."""
    spec = identity.machine_flags(argv).get("zr-scene", "")
    if spec.startswith("file:"):
        return [Path(spec[5:])]
    if spec.startswith("seq:"):
        # Match zr_scene_scan_seq: only lower-case .raw names, in filename order.
        directory = Path(spec[4:])
        frames = sorted(p for p in directory.iterdir() if len(p.name) > 4 and p.name.endswith(".raw"))
        if not frames:
            raise Refused(f"the scene sequence is empty: {directory}")
        return frames
    return []


def boot_parts(argv: list[str], env: dict, places: dict[str, str]) -> dict:
    """Everything that shapes the boot but the card and the settings log. places: path -> name."""
    order = sorted((p for p in places if p), key=len, reverse=True)

    def plain(text: str) -> str:
        for path in order:
            text = text.replace(path, "{" + places[path] + "}")
        return text

    files = {}
    for path in named_files(argv):
        if any(str(path) == p or str(path).startswith(p + "/") for p in order):
            continue
        if not path.is_file():
            raise Refused(f"the command line names a directory or device: {path}")
        files[str(path)] = identity.sha256(path)
    for path in scene_files(argv):
        if not path.is_file():
            raise Refused(f"the scene does not name a regular frame: {path}")
        files[str(path)] = identity.sha256(path)
    return {
        "format": FORMAT,
        "binary": identity.sha256(Path(argv[0])),
        "argv": [plain(a) for a in argv[1:]],
        "env": {k: plain(v) for k, v in sorted(env.items()) if ENV.match(k)},
        "files": files,
    }


def digest(parts: dict) -> str:
    return hashlib.sha256(json.dumps(parts, sort_keys=True).encode()).hexdigest()


def restore_args(snapshot: Path) -> list[str]:
    return ["-M", f"zr-snapshot-ram={snapshot / 'ram'}", "-incoming", f"file:{snapshot / 'state'}"]


def nor_hash(path: Path | None) -> str:
    return identity.sha256(path) if path and path.is_file() else ""


class Store:
    def __init__(self, root: Path):
        self.root = Path(root)

    def find(self, boot: str, card: Path | None, nor: str) -> Path | None:
        for path in sorted(m.parent for m in self.root.glob(f"{boot[:32]}-*/meta.json")):
            try:
                meta = json.loads((path / "meta.json").read_text())
                start = path / "start.raw"
                saved = path / "card.raw"
                matches = ((meta["boot_key"], meta["nor"]) == (boot, nor)
                           and start.is_file() == saved.is_file() == bool(card)
                           and (card is None or start.stat().st_size == saved.stat().st_size)
                           and (path / "state").stat().st_size == meta["state_bytes"]
                           and (path / "ram").stat().st_size == meta["ram_bytes"]
                           and nor_hash(path / "nor.log") == meta["nor_saved"])
            except (OSError, ValueError, KeyError, TypeError) as e:
                print(f"zrui: snapshot {path.name} ignored: {e!r}", file=sys.stderr, flush=True)
                continue
            # A read error on the input card must cancel restoration, even if
            # there are more candidates. The launcher can still cold boot.
            if matches and (card is None or same_content(card, start)):
                return path
        return None

    def restore(self, boot: str, card: Path | None, nor: Path | None, nor_start: str) -> Path | None:
        """Check the same target generation before comparison and before publication."""
        expected = (_target(card), _target(nor))
        found = self.find(boot, card, nor_start)
        if found:
            if nor_hash(nor) != nor_start:
                raise Refused("the settings changed during snapshot lookup")
            self.place(found, card, nor, expected=expected)
        return found

    def drop(self, path: Path) -> None:
        if path.parent == self.root:
            shutil.rmtree(path, ignore_errors=True)

    def prune(self) -> None:
        old = sorted(self.root.glob("*/meta.json"), key=lambda p: p.stat().st_mtime, reverse=True)[KEEP:]
        for meta in old:
            self.drop(meta.parent)

    @staticmethod
    def place(snapshot: Path, card: Path | None, nor: Path | None, *, expected: tuple | None = None) -> None:
        """Card and settings log of the saved moment in place of the equal ones the run started from."""
        if expected is None:
            expected = (_target(card), _target(nor))
        meta = json.loads((snapshot / "meta.json").read_text())
        if not isinstance(meta, dict) or "nor_saved" not in meta:
            raise Refused("missing snapshot settings receipt")
        with contextlib.ExitStack() as stack:
            staged = []
            for name, target in (("card.raw", card), ("nor.log", nor)):
                if target is None:
                    continue
                source = snapshot / name
                if name == "nor.log" and not source.exists():
                    if meta["nor_saved"]:
                        raise Refused("the saved settings disappeared during snapshot restoration")
                    staged.append((target, None))
                    continue
                before = source.stat()
                folder = stack.enter_context(tempfile.TemporaryDirectory(dir=target.parent, prefix=".restore-"))
                tmp = Path(folder) / name
                clone(source, tmp)
                if tmp.stat().st_size != before.st_size or _target(source) != _version(before):
                    raise Refused(f"the snapshot changed while restoring {name}")
                if name == "nor.log" and nor_hash(tmp) != meta["nor_saved"]:
                    raise Refused("the cloned settings do not match the saved settings receipt")
                tmp.chmod(0o644)
                staged.append((target, tmp))
            if expected != (_target(card), _target(nor)):
                raise Refused("the card or settings changed during snapshot restoration")
            for target, tmp in staged:
                if tmp is None:
                    target.unlink(missing_ok=True)
                else:
                    tmp.replace(target)
        (snapshot / "meta.json").touch()        # time of use, for prune()

    @staticmethod
    def _card_written(qmp, end: float) -> None:
        """Card data QEMU still holds in RAM (block filter zr-card-cache) belongs into the image that
        is cloned. "stop" writes it; what a host error left behind must not become a snapshot."""
        while True:
            try:
                state = json.loads(qmp.cmd("qom-get", {"path": "/machine", "property": "zr-card-cache-state"}) or "{}")
            except RuntimeError as e:
                if "not found" in str(e):       # binary without this layer: the image is always complete
                    return
                raise
            if not state.get("unwritten"):
                return
            if state.get("error") or time.monotonic() > end:
                raise Refused(f"{state['unwritten']} bytes of the card are not in its image")
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-card-cache-sync", "value": True})
            time.sleep(0.02)

    def save(self, qmp, parts: dict, card: Path | None, nor: Path | None,
             start: Path | None, nor_start: str, alive=lambda: True, limit_s: float = 60.0, ran_s: float = 0) -> Path:
        """Stop the machine, write the snapshot, let it run on. It always runs on, also after an error.
        start and nor_start: clone of the card and hash of the settings log this run started from."""
        boot = digest(parts)
        final = self.root / f"{boot[:32]}-{time.time_ns():x}"
        tmp = self.root / f".{final.name}.{os.getpid()}"
        shutil.rmtree(tmp, ignore_errors=True)
        tmp.mkdir(parents=True)
        t0 = time.monotonic()
        try:
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-snapshot-ram", "value": str(tmp / "ram")})
            qmp.cmd("migrate-set-parameters", {"max-bandwidth": 0})
            if card:        # "stop" writes the rest, but QMP does not answer meanwhile
                self._card_written(qmp, t0 + limit_s)
                t0 = time.monotonic()
            qmp.cmd("stop")
            try:
                # A card write still open on the host disk pauses guest time (zr-card-guest-time).
                while json.loads(qmp.cmd("qom-get", {"path": "/machine", "property": "zr-card-host-state"})
                                 or "{}").get("holding"):
                    if time.monotonic() - t0 > limit_s:
                        raise Refused("the card was still writing")
                    time.sleep(0.02)
                if card:
                    self._card_written(qmp, t0 + limit_s)
                qmp.cmd("migrate", {"uri": f"file:{tmp / 'state'}"})
                while True:
                    info = qmp.cmd("query-migrate") or {}
                    if info.get("status") == "completed":
                        break
                    if info.get("status") in ("failed", "cancelled"):
                        raise Refused(info.get("error-desc") or "QEMU did not save the machine, see qemu.log")
                    if time.monotonic() - t0 > limit_s:
                        qmp.cmd("migrate_cancel")
                        raise Refused(f"not saved within {limit_s:g} s")
                    time.sleep(0.02)
                if card:
                    clone(card, tmp / "card.raw")
                if nor and nor.is_file():
                    clone(nor, tmp / "nor.log")
            finally:
                for left in range(20, -1, -1):      # never leave the camera stopped
                    try:
                        qmp.cmd("cont")
                        break
                    except RuntimeError:
                        if not left:
                            raise
                        time.sleep(0.25)
            paused = time.monotonic() - t0
            while not (tmp / "ram").exists():       # written by a child of QEMU while the camera runs
                if not (tmp / "ram.part").exists() and not (tmp / "ram").exists():
                    raise Refused("QEMU could not write the RAM file, is the disk full?")
                if not alive() or time.monotonic() - t0 > 20 * limit_s:
                    raise Refused("the RAM file was not finished")
                time.sleep(0.1)
            state, ram = (tmp / "state").stat(), (tmp / "ram").stat()
            if start:
                clone(start, tmp / "start.raw")
            meta = {"ran_s": round(ran_s, 1), "nor": nor_start, "boot_key": boot, "parts": parts, "nor_saved": nor_hash(tmp / "nor.log"),
                    "state_bytes": state.st_size, "ram_bytes": ram.st_size,
                    "paused_s": round(paused, 2), "written_s": round(time.monotonic() - t0, 2), "saved": time.strftime("%Y-%m-%dT%H:%M:%S")}
            for name in ("state", "ram", "card.raw", "start.raw", "nor.log"):
                if (tmp / name).exists():
                    (tmp / name).chmod(0o444)
            (tmp / "meta.json").write_text(json.dumps(meta, indent=1))
            tmp.rename(final)
            self.prune()
            return final
        finally:
            shutil.rmtree(tmp, ignore_errors=True)
