#!/usr/bin/env python3
"""List the video clips on a zrui virtual card (read-only): codec, size, frames, rate.

  python3 zrui/card_clips.py <runs-dir>/cfexpress-card.raw
  GET /api/clips   ·   MCP zr_clips

Open gate R3D NE 6K is coded 6060x4040 (6048x4032 visible); stock FX 6K is 6060x3410.
Reads the exFAT directory and the MP4/ISO-BMFF sample tables (stsd/stsz/mdhd) of every
.R3D/.NEV/.MOV/.MP4. A clip still being written has no moov yet and shows as incomplete.
"""
import json
import os
import struct
import sys
import threading
from bisect import bisect_right
from collections import Counter
from pathlib import Path
from typing import NamedTuple

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from inspect_virtual_exfat import catalog          # noqa: E402
from virtual_exfat_file import VirtualExfatFile    # noqa: E402

if __package__:
    from .clip_meta import Card, MAX_BOXES, card_identity as _identity, counter_to_tc
else:
    from clip_meta import Card, MAX_BOXES, card_identity as _identity, counter_to_tc

VIDEO = (".R3D", ".NEV", ".MOV", ".MP4")
CONTAINERS = ("moov", "trak", "mdia", "minf", "stbl")


def _boxes(f, off, end, path, out):
    while off + 8 <= end:
        if len(out) >= MAX_BOXES or path.count("/") > 6:
            raise ValueError("too many or too deeply nested boxes")
        size, typ = struct.unpack(">I4s", f.read_at(off, 8))
        hdr = 8
        if size == 1:
            size = struct.unpack(">Q", f.read_at(off + 8, 8))[0]
            hdr = 16
        if size == 0:
            size = end - off
        if size < hdr or size > end - off:
            raise ValueError("invalid or truncated box")
        name = path + "/" + typ.decode("latin1")
        out.append((name, off, size, hdr))
        if typ.decode("latin1") in CONTAINERS:
            _boxes(f, off + hdr, off + size, name, out)
        off += size


def clip_info(card, name):
    f = VirtualExfatFile(card, name)
    try:
        return _clip_info(f, name)
    finally:
        f.close()


def _records(f, offset, count, fmt):
    """Iterate large sample tables with bounded reads."""
    step = struct.calcsize(fmt)
    while count:
        n = min(count, 4096)
        yield from struct.iter_unpack(fmt, f.read_at(offset, n * step))
        offset += n * step
        count -= n


def _video_complete(f, track, media):
    """Check declared video sizes, timing and chunk locations without reading pixels."""
    frames = track.get("frames", 0)
    if not (frames and track.get("description") and track.get("timescale") and track.get("duration")
            and media and track.get("timing") and track.get("chunks")):
        return False
    data_size = sum(end - start for start, end in media)
    offset, count = track["timing"]
    if not 0 < count <= frames <= data_size:
        return False
    total = duration = 0
    for samples, delta in _records(f, offset, count, ">II"):
        if not samples or not delta:
            return False
        total += samples
        duration += samples * delta
    if total != frames or duration != track["duration"]:
        return False
    fixed, offset = track["sizes"]
    size = fixed * frames if fixed else sum(n for n, in _records(f, offset, frames, ">I"))
    if not 0 < size <= data_size:
        return False
    offset, count, fmt = track["chunks"]
    starts = [start for start, _ in media]
    if not 0 < count <= frames:
        return False
    for pos, in _records(f, offset, count, fmt):
        i = bisect_right(starts, pos) - 1
        if i < 0 or pos + (size if count == 1 else fixed or 1) > media[i][1]:
            return False
    return True


def _clip_info(f, name):
    out = []
    _boxes(f, 0, f.size, "", out)
    tracks = []
    cur = None
    for p, off, size, hdr in out:
        if p.endswith("/trak"):
            cur = {}
            tracks.append(cur)
        elif cur is None:
            continue
        # QuickTime stores a second data handler (dhlr/alis) under minf.
        # Only the mdia handler identifies the media track (vide/soun).
        elif p == "/moov/trak/mdia/hdlr" and size - hdr >= 12:
            cur["handler"] = f.read_at(off + hdr + 8, 4)
        elif p.endswith("/stsd"):
            if size - hdr < 16:
                raise ValueError("truncated sample description")
            description = f.read_at(off + hdr + 4, min(52, size - hdr - 4))
            count, length = struct.unpack_from(">II", description)
            e = description[4:]
            cur["description"] = count > 0 and 36 <= length <= size - hdr - 8
            cur["codec"] = e[4:8].decode("latin1")
            if cur["codec"] == "tmcd" and len(e) >= 33:
                flags, _ts, _fd, nf = struct.unpack(">IIIB", e[20:33])
                cur["tmcd_flags"], cur["tmcd_nf"] = flags, nf
            elif len(e) >= 36:
                cur["width"], cur["height"] = struct.unpack(">HH", e[32:36])
        elif p.endswith("/stsz"):
            if size - hdr < 12:
                raise ValueError("truncated sample count")
            _, ss, cnt = struct.unpack(">III", f.read_at(off + hdr, 12))
            if ss == 0 and size - hdr - 12 < 4 * cnt:
                raise ValueError("truncated sample sizes")
            cur["frames"] = cnt
            cur["sizes"] = ss, off + hdr + 12
        elif p.endswith(("/stts", "/stco", "/co64")):
            if size - hdr < 8:
                raise ValueError("truncated table header")
            count = struct.unpack(">I", f.read_at(off + hdr + 4, 4))[0]
            width = 4 if p.endswith("/stco") else 8
            if size - hdr - 8 < width * count:
                raise ValueError("truncated sample table")
            if p.endswith("/stts"):
                cur["timing"] = off + hdr + 8, count
            else:
                cur["chunks"] = off + hdr + 8, count, ">I" if width == 4 else ">Q"
        elif p.endswith("/mdhd"):
            b = f.read_at(off + hdr, min(32, size - hdr))
            if not b or b[0] not in (0, 1):
                raise ValueError("invalid media header")
            if b[0] == 0:
                ts, du = struct.unpack(">II", b[12:20])
            else:
                ts, du = struct.unpack(">I", b[20:24])[0], struct.unpack(">Q", b[24:32])[0]
            cur["timescale"], cur["duration"] = ts, du
    media = [(off + hdr, off + size) for p, off, size, hdr in out if p == "/mdat" and size > hdr]
    video = next((t for t in tracks if t.get("handler") == b"vide"
                  and t.get("width") and t.get("height")), None)
    tmcd = next((t for t in tracks if t.get("codec") == "tmcd"), None)
    row = {"path": name, "bytes": f.size, "complete": False}
    if video:
        fr, ts, du = video.get("frames", 0), video.get("timescale", 0), video.get("duration", 0)
        secs = du / ts if ts else 0
        complete = _video_complete(f, video, media)
        row.update(complete=complete,
                   codec=video.get("codec"), width=video["width"], height=video["height"],
                   frames=fr, seconds=round(secs, 3), fps=round(fr / secs, 3) if secs else None,
                   open_gate=complete and (video.get("codec"), video["width"], video["height"]) == ("NR3D", 6060, 4040),
                   audio_tracks=sum(1 for t in tracks if t.get("handler") == b"soun"))
    if tmcd and tmcd.get("chunks") and tmcd["chunks"][1] and tmcd.get("tmcd_nf"):
        nf = tmcd["tmcd_nf"]
        df = bool(tmcd.get("tmcd_flags", 0) & 1)
        offset, _, fmt = tmcd["chunks"]
        pos = struct.unpack(fmt, f.read_at(offset, struct.calcsize(fmt)))[0]
        if not any(start <= pos <= end - 4 for start, end in media):
            raise ValueError("timecode outside media data")
        v = struct.unpack(">I", f.read_at(pos, 4))[0]
        row["start_tc"] = counter_to_tc(v, nf, df)
    return row


def _clips(volume, files):
    """One validated directory and one paged FAT for the whole request."""
    counts = Counter(r["path"] for r in files)
    rows = []
    for entry in sorted(files, key=lambda e: e["path"]):
        n = entry["path"]
        try:
            if counts[n] != 1:
                raise ValueError("One validated regular file required")
            if not 0 < entry["bytes"] <= volume.length or entry["valid_bytes"] != entry["bytes"]:
                raise ValueError("Complete initialized file required")
            if not entry["contiguous"] and volume.count * 4 + 8 > 32 << 20:
                raise ValueError("FAT metadata bound exceeded")
            clip = volume.open(entry)
            clip.check_chain()
            rows.append(_clip_info(clip, n))
        except Exception as e:  # noqa: BLE001 - e.g. a clip still being written
            rows.append({"path": n, "complete": False, "error": str(e)})
    return rows


def _video_files(card):
    return [r for r in catalog(card)["files"]
            if not r["directory"] and r["path"].upper().endswith(VIDEO)]


def list_clips(card):
    """A standalone listing never shares results with another invocation."""
    card = Path(card)
    stamp = _identity(card.stat())
    files = _video_files(card)
    if not files and _identity(card.stat()) == stamp:
        return []
    with Card(card, walk=False) as volume:
        rows = _clips(volume, files)
        if _identity(os.fstat(volume.f.fileno())) != stamp or _identity(card.stat()) != stamp:
            raise RuntimeError("card changed during clip listing")
    return rows


class _MetadataCard(Card):
    """Remember just the bytes used to derive a listing, including every FAT link."""

    def __init__(self, path, limit):
        self.reads, self.available = [], limit
        super().__init__(path, walk=False)

    def _read(self, off, n):
        data = super()._read(off, n)
        if self.reads is not None:
            self.available -= n + 160  # offset, bytes and tuple overhead
            if self.available < 0 or len(self.reads) >= 4096:
                self.reads = None
            else:
                self.reads.append((self.origin + off, data))
        return data


class _Listing(NamedTuple):
    key: tuple
    reads: tuple
    rows: bytes
    cost: int


class CatalogCache:
    """Two read-only metadata entries, owned by a single machine.

    A hit requires a fresh directory, matching card, boot and slot generation
    and byte-for-byte validation of the metadata. Never cache media payloads,
    partial listings, I/O errors or an open file descriptor.
    """
    LIMIT = 1 << 20  # per slot

    def __init__(self):
        self.lock = threading.Lock()
        self._entries = {}
        self.hits = self.misses = self.bypasses = 0

    def stats(self):
        with self.lock:
            return dict(hits=self.hits, misses=self.misses, bypasses=self.bypasses,
                        entries=len(self._entries), bytes=sum(v.cost for v in self._entries.values()))

    def clips(self, path, slot, generation):
        path = Path(path)
        if slot not in ("cfexpress", "microsd"):
            raise ValueError("unknown card slot")
        with self.lock:
            if os.environ.get("ZR_PERF_CACHE") == "0" or not generation:
                self._entries.clear()
                self.bypasses += 1
                return list_clips(path)
            stamp = _identity(path.stat())
            files = _video_files(path)
            prior = self._entries.pop(slot, None)
            if not files:
                if _identity(path.stat()) != stamp:
                    raise RuntimeError("card changed during clip listing")
                self.bypasses += 1
                return []
            directory = json.dumps(files).encode()
            key = generation, str(path), stamp, directory
            with _MetadataCard(path, self.LIMIT - len(directory)) as volume:
                fd = volume.f.fileno()
                hit = prior and key == prior.key and all(
                    os.pread(fd, len(data), off) == data for off, data in prior.reads)
                rows = json.loads(prior.rows) if hit else _clips(volume, files)
                if _identity(os.fstat(fd)) != stamp or _identity(path.stat()) != stamp:
                    raise RuntimeError("card changed during clip listing")
                if hit:
                    self._entries[slot] = prior
                    self.hits += 1
                else:
                    self.misses += 1
                    if volume.reads is not None and all(r["complete"] for r in rows):
                        encoded = json.dumps(rows).encode()
                        if len(encoded) <= volume.available:
                            cost = self.LIMIT - volume.available + len(encoded)
                            self._entries[slot] = _Listing(key, tuple(volume.reads), encoded, cost)
                return rows


PHOTO = (".JPG", ".NEF", ".NRW", ".HIF")


def list_photos(card):
    """Still images on the card (P11): path and size, newest name last."""
    card = Path(card)
    return [{"path": r["path"], "bytes": r["bytes"], "complete": r.get("valid_bytes") == r["bytes"]}
            for r in sorted(catalog(card)["files"], key=lambda r: r["path"])
            if not r.get("directory") and r["path"].upper().endswith(PHOTO)]


def card_present(machine, sd):
    """Attached images remain on disk when a card-detect fault removes the medium."""
    if not (machine.sd_inserted if sd else machine.card_inserted):
        return False
    if os.environ.get("ZRUI_SD_FAULT", "0") in ("", "0") or not machine.sd_inserted:
        return True
    state = machine.sd_fault.status() if sd else machine.sd_fault.cfe({"action": "status"})
    return bool(state["present"] and state.get("medium", True))


def list_for_machine(machine, kind, boot_id=None):
    """Serve one synchronized listing. A restart or exchange invalidates the response."""
    if kind not in ("clips", "photos"):
        raise ValueError("unknown media kind")
    with machine._transition_lock:
        media = machine._media_identity()
        media_generation = media[0]
        if media_generation % 2:
            raise RuntimeError("card exchange in progress")
        run, card, sd = machine.run_id, machine.card_path, machine.sd_path
        if not hasattr(machine, "catalog_cache"):
            machine.catalog_cache = CatalogCache()
        cache = machine.catalog_cache
        primary, secondary = card_present(machine, False), card_present(machine, True)
    state = machine.card_sync()
    if state.get("error") or state.get("unwritten"):
        raise RuntimeError("card data not fully written")
    key = (boot_id, run, media, state.get("guest_bytes"), state.get("host_writes")) if run else None

    def scan(path, slot):
        if kind == "clips":
            rows = cache.clips(path, slot, key)
        else:
            stamp = _identity(path.stat())
            rows = list_photos(path)
            if _identity(path.stat()) != stamp:
                raise RuntimeError("card changed during photo listing")
        return [dict(row, slot=slot) for row in rows]

    out = {"card": str(card), "run_id": run, "boot_id": boot_id, "media_generation": media_generation,
           kind: scan(card, "cfexpress") if primary else []}
    if secondary:
        out["sd_card"] = str(sd)
        try:
            out["sd_" + kind] = scan(sd, "microsd")
        except (OSError, ValueError) as e:
            out["sd_error"] = str(e)
    with machine._transition_lock:
        if machine.run_id != run or machine._media_identity() != media:
            raise RuntimeError("machine or card changed during listing")
    out["cache"] = cache.stats()
    return out


def list_media(card, slot="cfexpress"):
    """Clips and photos with times, exact rate, timecode and identity (see clip_meta.py).

    The rows have their own keys; list_clips() and list_photos() stay as they were."""
    from clip_meta import list_media as rows
    return rows(card, slot)


def read_file(card, name):
    """Bytes of one complete file on the card (e.g. a JPEG for inspection)."""
    f = VirtualExfatFile(Path(card), name)
    try:
        return f.read_at(0, f.size)
    finally:
        f.close()


if __name__ == "__main__":
    print(json.dumps(list_clips(sys.argv[1]), indent=1))
