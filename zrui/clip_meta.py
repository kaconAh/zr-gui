#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Read-only metadata of clips and photos: card identity, creation time, frames, rate, timecode.

  python3 zrui/clip_meta.py <cfexpress.raw> [--sd <microsd.raw>]     a virtual card image
  python3 zrui/clip_meta.py --folder <dir>                           files in a host folder

Rules of this module:
  * Unknown is None, never 0. A value that is present and zero stays zero.
  * Every value names its source (box / tag / directory field) and, for times, the precision
    and whether the time zone is known.
  * Nothing is guessed and nothing is paired here. Pairing: zrui/pbx_bridge.py.
  * All sizes and counts in a file are untrusted: each read is bounded, each loop has a limit.
"""
import argparse
import calendar
import hashlib
import json
import os
import re
import struct
import sys
import time
from array import array
from math import gcd
from pathlib import Path

VIDEO_EXT = {".R3D": "R3D-NE", ".NEV": "N-RAW", ".MOV": "MOV", ".MP4": "MP4"}
PHOTO_EXT = {".NEF": "NEF", ".NRW": "NRW", ".JPG": "JPEG", ".JPEG": "JPEG", ".HIF": "HEIF"}

MAX_ENTRIES = 70000            # files and folders on one card
MAX_DIR_BYTES = 64 << 20       # one directory
MAX_DEPTH = 8                  # nested folders
MAX_BOXES = 4096               # boxes of one file
MAX_PAYLOAD = 4 << 20          # one metadata box (NCTG, stts, ...)
MAX_PREVIEW = 32 << 20         # NCVW / NCTH, hashed only
MAX_TAGS = 4096                # entries of one NCTG table / one IFD
MAX_IFDS = 32                  # IFDs of one TIFF structure
MAC_EPOCH = 2082844800         # 1904-01-01 -> 1970-01-01
TIME_MIN, TIME_MAX = 946684800, 4102444800   # 2000-01-01 .. 2100-01-01


class FormatError(ValueError):
    """The file or the card does not have the expected structure."""


# ---- byte access --------------------------------------------------------------------

class HostFile:
    """read_at() over a regular host file."""

    def __init__(self, path):
        self.f = open(path, "rb")
        self.f.seek(0, 2)
        self.size = self.valid = self.f.tell()

    def read_at(self, off, n):
        if off < 0 or n < 0 or off + n > self.valid:
            raise FormatError("read outside the file")
        self.f.seek(off)
        data = self.f.read(n)
        if len(data) != n:
            raise FormatError("short read")
        return data

    def close(self):
        self.f.close()


class BytesFile:
    """read_at() over bytes (tests, fuzzing)."""

    def __init__(self, data, size=None):
        self.data, self.valid = data, len(data)
        self.size = len(data) if size is None else size

    def read_at(self, off, n):
        if off < 0 or n < 0 or off + n > self.valid:
            raise FormatError("read outside the file")
        return self.data[off:off + n]

    def close(self):
        pass


def _window(f, size):
    """(offset, length) of the exFAT volume: the image itself or its first exFAT partition."""
    boot = f.read(512)
    if len(boot) != 512:
        raise FormatError("short volume header")
    if boot[3:11] == b"EXFAT   ":
        return 0, size
    if boot[510:] != b"\x55\xaa":
        raise FormatError("no exFAT volume or MBR")
    for k in range(4):
        e = boot[446 + 16 * k:462 + 16 * k]
        if e[4] == 7:
            start, count = struct.unpack_from("<II", e, 8)
            off, length = start * 512, count * 512
            if off < 512 or length < 512 or off + length > size:
                raise FormatError("partition exceeds the image")
            f.seek(off)
            if f.read(11)[3:11] != b"EXFAT   ":
                raise FormatError("partition is not exFAT")
            return off, length
    raise FormatError("no exFAT partition")


class CardFile:
    """One file of a Card; cluster positions are resolved only as far as they are needed."""

    def __init__(self, card, entry):
        self.card, self.entry = card, entry
        self.size, self.valid = entry["bytes"], min(entry["valid_bytes"], entry["bytes"])
        self._chain = array("I")
        self._seen = {}  # One byte per cluster in each visited FAT page

    def _cluster(self, index):
        c = self.card
        if self.entry["contiguous"]:
            return c.check_cluster(self.entry["first_cluster"] + index)
        chain = self._chain
        if index < len(chain):
            return chain[index]
        current = c.fat_next(chain[-1]) if chain else self.entry["first_cluster"]
        while True:
            page = c.fat_page(current)
            base = current & ~1023
            start, end = max(2, base), min(c.count + 2, base + len(page))
            if base not in self._seen:
                self._seen[base] = bytearray(len(page))
            seen = self._seen[base]
            # Large recordings have consecutive runs even with the FAT enabled.
            # Validate every link and check for cycles before appending a run.
            count = min(index + 1 - len(chain), end - current)
            slot = current - base
            if count > 32 and page[slot:slot + count - 1] == array("I", range(current + 1, current + count)):
                if 1 in seen[slot:slot + count]:
                    raise FormatError("cyclic cluster chain")
                seen[slot:slot + count] = b"\1" * count
                chain.append(current)
                chain.extend(page[slot:slot + count - 1])
                if len(chain) > index:
                    return chain[index]
                current = page[slot + count - 1]
                continue
            while start <= current < end:
                slot = current - base
                if seen[slot]:
                    raise FormatError("cyclic cluster chain")
                seen[slot] = 1
                chain.append(current)
                if len(chain) > index:
                    return current
                current = page[slot]

    def read_at(self, off, n):
        if off < 0 or n < 0 or off + n > self.valid:
            raise FormatError("read outside the file")
        out = []
        while n:
            index, inside = divmod(off, self.card.cluster)
            take = min(n, self.card.cluster - inside)
            out.append(self.card.read_cluster(self._cluster(index), inside, take))
            off += take
            n -= take
        return b"".join(out)

    def check_chain(self):
        """Raises when the last clusters of the file cannot be reached."""
        if self.valid:
            self._cluster((self.valid - 1) // self.card.cluster)

    def close(self):
        pass


class Card:
    """Read-only view of an exFAT card image. One bad directory entry does not hide the rest;
    such findings are in .problems."""

    def __init__(self, path, *, walk=True):
        self.path = Path(path)
        if not self.path.is_file():
            raise FormatError("regular card image required")
        size = self.path.stat().st_size
        self.f = open(self.path, "rb")
        try:
            self.origin, self.length = _window(self.f, size)
            boot = self._read(0, 512)
            if not 9 <= boot[108] <= 12 or boot[109] > 25 - boot[108]:
                raise FormatError("unsupported exFAT geometry")
            self.sector = 1 << boot[108]
            self.cluster = self.sector << boot[109]
            self.fat, self.fat_sectors, heap, self.count, self.root = \
                struct.unpack_from("<IIIII", boot, 80)
            self.heap = heap * self.sector
            if (self.heap + self.count * self.cluster > self.length
                    or self.count * 4 + 8 > self.fat_sectors * self.sector):
                raise FormatError("inconsistent volume geometry")
            serial = struct.unpack_from("<I", boot, 100)[0]
            self.serial = f"{serial >> 16:04X}-{serial & 0xffff:04X}"
            self.label = None
            self.problems = []
            self.entries = []
            self._fat_pages = {}
            if walk:  # card_clips has already read and validated a stricter directory
                self._walk()
        except BaseException:
            self.f.close()
            raise

    def close(self):
        self.f.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()

    def _read(self, off, n):
        if off < 0 or n < 0 or off + n > self.length:
            raise FormatError("read outside the volume")
        self.f.seek(self.origin + off)
        data = self.f.read(n)
        if len(data) != n:
            raise FormatError("short volume read")
        return data

    def check_cluster(self, c):
        if not 2 <= c < self.count + 2:
            raise FormatError("cluster outside the volume")
        return c

    def read_cluster(self, c, inside, n):
        return self._read(self.heap + (self.check_cluster(c) - 2) * self.cluster + inside, n)

    def fat_page(self, c):
        page = self.check_cluster(c) // 1024
        if page not in self._fat_pages:
            if len(self._fat_pages) >= 1024:
                self._fat_pages.clear()
            n = min(4096, self.fat_sectors * self.sector - page * 4096)
            values = array("I", self._read(self.fat * self.sector + page * 4096, n))
            if sys.byteorder != "little":
                values.byteswap()
            self._fat_pages[page] = values
        return self._fat_pages[page]

    def fat_next(self, c):
        return self.check_cluster(self.fat_page(c)[c % 1024])

    def _directory_bytes(self, first, length, contiguous):
        """Bytes of a directory up to its end marker."""
        out, c, seen = [], first, set()
        while True:
            if c in seen:
                raise FormatError("cyclic directory")
            seen.add(c)
            data = self.read_cluster(c, 0, self.cluster)
            out.append(data)
            total = len(out) * self.cluster
            if any(data[i] == 0 for i in range(0, len(data), 32)):
                break
            if length is not None and total >= length:
                break
            if total >= MAX_DIR_BYTES:
                raise FormatError("directory is too large")
            if contiguous:
                c += 1
            else:
                try:
                    c = self.fat_next(c)
                except FormatError:
                    break                       # end of chain without an end marker
        return b"".join(out)

    def _walk(self):
        todo, done = [("", self.root, None, False, 0)], set()
        while todo:
            prefix, first, length, contiguous, depth = todo.pop(0)
            if first in done:
                self.problems.append(f"{prefix or '/'}: folder listed twice")
                continue
            done.add(first)
            try:
                data = self._directory_bytes(first, length, contiguous)
            except FormatError as e:
                if not prefix:
                    raise
                self.problems.append(f"{prefix}: {e}")
                continue
            i = 0
            while i + 32 <= len(data) and data[i]:
                if data[i] == 0x83 and not prefix and data[i + 1] <= 11:
                    self.label = data[i + 2:i + 2 + 2 * data[i + 1]].decode("utf-16le", "replace")
                if data[i] != 0x85:
                    i += 32
                    continue
                end = i + 32 * (data[i + 1] + 1)
                row = self._entry(data[i:end], prefix) if end <= len(data) else None
                if row is None:
                    self.problems.append(f"{prefix or '/'}: damaged directory entry")
                    i += 32
                    continue
                if len(self.entries) >= MAX_ENTRIES:
                    self.problems.append("too many files, the rest is not listed")
                    return
                self.entries.append(row)
                if row["directory"]:
                    if depth + 1 >= MAX_DEPTH:
                        self.problems.append(f"{row['path']}: folders nested too deep")
                    elif row["first_cluster"]:
                        todo.append((row["path"] + "/", row["first_cluster"], row["bytes"],
                                     row["contiguous"], depth + 1))
                i = end

    @staticmethod
    def _entry(g, prefix):
        if not 3 <= len(g) // 32 <= 19 or g[32] != 0xC0:
            return None
        checksum = 0
        for n, value in enumerate(g):
            if n not in (2, 3):
                checksum = (((checksum >> 1) | ((checksum & 1) << 15)) + value) & 0xFFFF
        if checksum != struct.unpack_from("<H", g, 2)[0]:
            return None
        raw = b"".join(g[o + 2:o + 32] for o in range(64, len(g), 32) if g[o] == 0xC1)[:g[35] * 2]
        name = raw.decode("utf-16le", "replace")
        if not name or len(raw) != g[35] * 2 or "/" in name or "\0" in name or name in (".", ".."):
            return None
        attributes = struct.unpack_from("<H", g, 4)[0]
        return {"path": prefix + name, "directory": bool(attributes & 0x10),
                "bytes": struct.unpack_from("<Q", g, 56)[0],
                "valid_bytes": struct.unpack_from("<Q", g, 40)[0],
                "first_cluster": struct.unpack_from("<I", g, 52)[0],
                "contiguous": bool(g[33] & 2),
                "times": [t for t in (
                    exfat_time("exfat:create", *struct.unpack_from("<I", g, 8), g[20], g[22]),
                    exfat_time("exfat:modify", *struct.unpack_from("<I", g, 12), g[21], g[23]))
                    if t]}

    def open(self, entry):
        return CardFile(self, entry)


# ---- times --------------------------------------------------------------------------

def _iso(secs):
    return time.strftime("%Y-%m-%dT%H:%M:%S", time.gmtime(secs))


def make_time(source, unix=None, local=None, offset=None, offset_source=None, zone=None,
              precision="second", ms=0):
    """One time stamp. unix/utc is None while the time zone is unknown; local is camera time."""
    if unix is None and local is not None and offset is not None:
        unix = local - 60 * offset
    if local is None and unix is not None and offset is not None:
        local = unix + 60 * offset
    for v in (unix, local):
        if v is not None and not TIME_MIN <= v < TIME_MAX:
            return None
    if unix is None and local is None:
        return None
    if zone is None:
        zone = "known" if unix is not None else "unknown"
    return {"source": source, "unix": unix, "utc": None if unix is None else _iso(unix),
            "local": None if local is None else _iso(local), "offset_min": offset,
            "offset_source": offset_source if offset is not None else None,
            "zone": zone, "precision": precision, "ms": ms}


def _civil(y, mo, d, h, mi, s):
    """Seconds of a calendar date, None when the date does not exist."""
    if not (1 <= mo <= 12 and 1 <= d <= 31 and h < 24 and mi < 60 and s < 60 and 1980 <= y < 2108):
        return None
    if d > calendar.monthrange(y, mo)[1]:
        return None
    return calendar.timegm((y, mo, d, h, mi, s))


def exfat_time(source, stamp, centis, utc_offset):
    """exFAT: 2 s steps + 10 ms field; the UTC offset counts only with its valid bit set."""
    t = _civil((stamp >> 25) + 1980, stamp >> 21 & 15, stamp >> 16 & 31,
               stamp >> 11 & 31, stamp >> 5 & 63, (stamp & 31) * 2)
    if t is None:
        return None
    fine = 0 < centis < 200
    if fine:
        t += centis // 100
    offset = None
    if utc_offset & 0x80:
        q = utc_offset & 0x7F
        offset = (q - 128 if q & 0x40 else q) * 15
    return make_time(source, local=t, offset=offset, offset_source=source + ":utc_offset",
                     precision="10ms" if fine else "2s", ms=centis % 100 * 10 if fine else 0)


def parse_datetime(raw):
    """'2026:09:11 10:25:12\\0' -> seconds of that calendar time, None when blank or invalid."""
    m = re.fullmatch(rb"(\d{4}):(\d\d):(\d\d) (\d\d):(\d\d):(\d\d)\s*", raw.split(b"\0")[0])
    return _civil(*map(int, m.groups())) if m else None


def parse_offset(raw):
    """'+02:00\\0' -> 120, None when blank or invalid."""
    m = re.fullmatch(rb"([+-])(\d\d):(\d\d)\s*", raw.split(b"\0")[0])
    if not m or int(m[2]) > 14 or int(m[3]) > 59:
        return None
    return (int(m[2]) * 60 + int(m[3])) * (-1 if m[1] == b"-" else 1)


def parse_world_time(raw, en):
    """Nikon MakerNote 0x0024: int16 minutes from UTC, uint8 daylight saving."""
    if len(raw) < 3 or raw[2] > 1:
        return None
    off = struct.unpack_from(en + "h", raw)[0] + 60 * raw[2]
    return off if -14 * 60 <= off <= 15 * 60 and off % 15 == 0 else None


def _text(raw):
    return raw.split(b"\0")[0].decode("ascii", "replace").strip() or None


def _key(*parts):
    """Equality key. Not anonymous: a 7-digit serial number can be found by trying them all."""
    return hashlib.sha256("|".join(map(str, parts)).encode()).hexdigest()[:16]


# ---- ISO BMFF video -----------------------------------------------------------------

CONTAINERS = {b"moov", b"trak", b"mdia", b"minf", b"stbl", b"udta", b"NCDT"}


def _boxes(r, issues):
    """All boxes (path, payload offset, payload size) in file order; depth is at most 6."""
    out = []

    def walk(off, end, path, depth):
        while end - off >= 8:
            if len(out) >= MAX_BOXES:
                issues.append("too_many_boxes")
                return False
            if off + 8 > r.valid:
                issues.append(f"box_truncated:{path or '/'}")
                return True
            size, typ = struct.unpack(">I4s", r.read_at(off, 8))
            head = 8
            if size == 1:
                if off + 16 > min(end, r.valid):
                    issues.append(f"box_truncated:{path or '/'}")
                    return True
                size, head = struct.unpack(">Q", r.read_at(off + 8, 8))[0], 16
            elif size == 0:
                if depth:                       # legal only for the last box of the file
                    if off + 8 < end:
                        issues.append(f"box_size_zero:{path}")
                    return True
                size = end - off
            name = f"{path}/{typ.decode('latin1')}"
            if size < head:
                issues.append(f"box_size_invalid:{name}")
                return True
            if off + size > end or off + size > r.valid:
                issues.append(f"box_truncated:{name}")
                out.append((name, off + head, max(0, min(end, r.valid) - off - head), True))
                return True
            out.append((name, off + head, size - head, False))
            if typ in CONTAINERS and depth < 6 and not walk(off + head, off + size, name, depth + 1):
                return False
            off += size
        return True

    walk(0, r.size, "", 0)
    return out


NCTG_SIZE = {1: 1, 2: 1, 3: 2, 4: 4, 5: 8, 6: 1, 7: 1, 8: 2, 9: 4, 10: 8, 11: 4, 12: 8, 13: 4}


def parse_nctg(b, issues):
    """Nikon NCTG table -> {tag: (type, count, bytes)}; stops at the first invalid entry."""
    tags, i = {}, 0
    while i + 8 <= len(b):
        tag, typ, count = struct.unpack_from(">IHH", b, i)
        n = NCTG_SIZE.get(typ, 0) * count
        if typ not in NCTG_SIZE or i + 8 + n > len(b) or len(tags) >= MAX_TAGS:
            issues.append("nctg_damaged")
            break
        tags.setdefault(tag, (typ, count, b[i + 8:i + 8 + n]))
        i += 8 + n
    return tags


def embedded_name(b):
    """File name the camera wrote into NCTG 0x523d (u16 length, u16 tag, text); tag 0x1056."""
    i = 0
    while i + 4 <= len(b):
        n, tag = struct.unpack_from(">HH", b, i)
        if n < 4 or i + n > len(b):
            return None
        if tag == 0x1056:
            name = b[i + 4:i + n].split(b"\0")[0]
            return name.decode("ascii") if name and all(32 < c < 127 for c in name) else None
        i += n
    return None


def counter_to_tc(value, nominal, drop):
    """Timecode frame counter -> HH:MM:SS:FF, with real drop-frame numbering."""
    if drop and nominal % 30 == 0:
        skip = nominal // 15                    # 2 at 30, 4 at 60, 8 at 120
        ten, minute = nominal * 600 - 9 * skip, nominal * 60 - skip
        tens, rest = divmod(value, ten)
        value += 9 * skip * tens
        if rest >= nominal * 60:
            value += skip * (1 + (rest - nominal * 60) // minute)
    s, f = divmod(value, nominal)
    return f"{s // 3600 % 24:02d}:{s // 60 % 60:02d}:{s % 60:02d}{';' if drop else ':'}{f:02d}"


def _track_table(r, t, name, limit=MAX_PAYLOAD):
    off, size = t["boxes"].get(name, (0, 0))
    return r.read_at(off, min(size, limit)) if size else b""


def _parse_track(r, t, issues):
    b = _track_table(r, t, "mdhd", 64)
    if len(b) >= 20 and b[0] == 0:
        t["mdhd"], t["scale"], t["duration"] = struct.unpack_from(">I", b, 4)[0], \
            *struct.unpack_from(">II", b, 12)
    elif len(b) >= 32 and b[0] == 1:
        t["mdhd"] = struct.unpack_from(">Q", b, 4)[0]
        t["scale"], t["duration"] = struct.unpack_from(">IQ", b, 20)
    b = _track_table(r, t, "tkhd", 64)
    if len(b) >= 12:
        t["tkhd"] = struct.unpack_from(">Q" if b[0] == 1 else ">I", b, 4)[0]
    b = _track_table(r, t, "hdlr", 64)
    t["handler"] = b[8:12] if len(b) >= 12 else None
    b = _track_table(r, t, "stsd", 4096)
    if len(b) >= 16:
        t["codec"] = b[12:16].decode("latin1")
        t["entry"] = b[8:]
    b = _track_table(r, t, "stsz", 12)
    if len(b) == 12:
        fixed, count = struct.unpack_from(">II", b, 4)
        have = t["boxes"]["stsz"][1]
        if (fixed and fixed * count > r.size) or (not fixed and 12 + 4 * count > have):
            issues.append("stsz_out_of_range")
        else:
            t["samples"], t["sample_size"] = count, fixed
    b = _track_table(r, t, "stts")
    if len(b) >= 8:
        n = struct.unpack_from(">I", b, 4)[0]
        if 8 + 8 * n > len(b):
            issues.append("stts_out_of_range")
        elif n:
            t["stts"] = [struct.unpack_from(">II", b, 8 + 8 * i) for i in range(n)]
    for name, fmt in (("stco", "I"), ("co64", "Q")):
        b = _track_table(r, t, name, 32 << 20)
        if len(b) >= 8:
            n, w = struct.unpack_from(">I", b, 4)[0], struct.calcsize(fmt)
            if 8 + w * n > len(b):
                issues.append(f"{name}_out_of_range")
            elif n:
                t["first_chunk"] = struct.unpack_from(">" + fmt, b, 8)[0]
                t["last_chunk"] = struct.unpack_from(">" + fmt, b, 8 + w * (n - 1))[0]


def _rate(num, den, source):
    if not num or not den or num > den * 100000:
        return None
    g = gcd(num, den)
    return {"num": num // g, "den": den // g, "source": source}


def video_meta(r, row):
    issues = row["issues"]
    boxes = _boxes(r, issues)
    top, tracks, cur, udta = {}, [], None, {}
    for path, off, size, cut in boxes:
        leaf = path.rsplit("/", 1)[1]
        if path == "/moov/trak":
            cur = {"boxes": {}}
            tracks.append(cur)
        elif path.startswith("/moov/trak/") and cur is not None:
            if not cut and (leaf != "hdlr" or path == "/moov/trak/mdia/hdlr"):
                cur["boxes"].setdefault(leaf, (off, size))
        elif path.startswith("/moov/udta/NCDT/"):
            if not cut:
                udta.setdefault(leaf, (off, size))
        else:
            if leaf in ("moov", "mdat", "mvhd"):
                top.setdefault(leaf, (off, size, cut))
    if "moov" not in top or top["moov"][2]:
        issues.append("no_moov" if "moov" not in top else "moov_truncated")
        row["status"] = "incomplete"
        return
    for t in tracks:
        _parse_track(r, t, issues)
    video = next((t for t in tracks if t.get("handler") == b"vide"), None) or \
        next((t for t in tracks if len(t.get("entry", b"")) >= 28 + 8
              and t.get("handler") is None and t.get("codec") != "tmcd"), None)

    tags = {}
    if "NCTG" in udta:
        off, size = udta["NCTG"]
        if size > MAX_PAYLOAD:
            issues.append("nctg_too_large")
        else:
            tags = parse_nctg(r.read_at(off, size), issues)

    def tag(n):
        return tags.get(n, (0, 0, b""))[2]

    # --- time
    offset, offset_source = parse_offset(tag(0x19)), "nctg:0x0019"
    if offset is None:
        offset, offset_source = parse_world_time(tag(0x2000024), ">"), "nctg:0x2000024"
    zone = "known" if tags else "assumed"       # other makers often store local time in mvhd
    stamps = []
    if "mvhd" in top and not top["mvhd"][2]:
        b = r.read_at(top["mvhd"][0], min(top["mvhd"][1], 24))
        if len(b) >= 12:
            stamps.append(("mvhd", struct.unpack_from(">Q" if b[0] == 1 else ">I", b, 4)[0]))
    if video:
        stamps += [(k, video[k]) for k in ("tkhd", "mdhd") if k in video]
    times = [make_time(s, unix=v - MAC_EPOCH, offset=offset, offset_source=offset_source,
                       zone=zone) for s, v in stamps]
    for n, name in ((0x12, "nctg:0x0012"), (0x11, "nctg:0x0011")):
        times.append(make_time(name, local=parse_datetime(tag(n)), offset=offset,
                               offset_source=offset_source))
    times = [t for t in times if t]
    known = [t for t in times if t["unix"] is not None]
    if known and any(abs(t["unix"] - known[0]["unix"]) > 1 for t in known):
        issues.append("time_conflict")
    row["times"] = times + row["times"]

    # --- identity
    row["model"] = _text(tag(2))
    serial = _text(tag(0x110A431))
    if serial and serial.strip("0"):
        row["camera_key"] = _key("camera", row["model"], serial)
    for name in ("NCVW", "NCTH"):               # the same JPEG is in the master and its proxy
        off, size = udta.get(name, (0, 0))
        if 64 < size <= MAX_PREVIEW:
            h = hashlib.sha256()
            for at in range(0, size, 1 << 20):
                h.update(r.read_at(off + at, min(1 << 20, size - at)))
            row["shared_id"] = {"value": h.hexdigest()[:16], "source": f"sha256({name})"}
            break
    row["embedded_name"] = embedded_name(tag(0x523D))

    # --- picture, frames, rate
    if video is None:
        issues.append("no_video_track")
        row["status"] = "damaged"
        return
    row["codec"] = video.get("codec")
    e = video.get("entry", b"")
    if len(e) >= 36:
        w, h = struct.unpack_from(">HH", e, 32)
        row["width"], row["height"] = w or None, h or None
    stts = video.get("stts")
    if "samples" in video:
        row["frames"] = {"value": video["samples"], "source": "stsz"}
        if stts and sum(c for c, _ in stts) != video["samples"]:
            issues.append("frames_conflict:stts")
    t13 = tags.get(0x13)
    if t13 and t13[0] == 4 and t13[1] >= 1:
        n = struct.unpack_from(">I", t13[2])[0]
        if row["frames"] is None:
            row["frames"] = {"value": n, "source": "nctg:0x0013"}
        elif n != row["frames"]["value"]:
            issues.append("frames_conflict:nctg")
    scale = video.get("scale")
    if stts and scale:
        deltas = {d for c, d in stts if c}
        if len(deltas) == 1:
            row["fps"] = _rate(scale, deltas.pop(), "stts")
        elif deltas:
            row["fps"] = _rate(scale * sum(c for c, _ in stts), sum(c * d for c, d in stts),
                               "stts:average")
            issues.append("variable_frame_rate")
    t16 = tags.get(0x16)
    if row["fps"] is None and t16 and t16[0] == 5 and t16[1] >= 1:
        row["fps"] = _rate(*struct.unpack_from(">II", t16[2]), "nctg:0x0016")

    # --- timecode track
    tc = next((t for t in tracks if t.get("codec") == "tmcd"), None)
    if tc:
        e = tc.get("entry", b"")
        at = tc.get("first_chunk")
        if len(e) >= 33 and at is not None and at + 4 <= r.valid and 0 < e[32] <= 240:
            drop = bool(struct.unpack_from(">I", e, 20)[0] & 1)
            value = struct.unpack(">I", r.read_at(at, 4))[0]
            row["timecode"] = {"value": counter_to_tc(value, e[32], drop), "drop": drop,
                               "counter": value, "nominal_fps": e[32], "source": "tmcd"}
        else:
            issues.append("tmcd_damaged")

    # --- is the file whole?
    last = video.get("last_chunk")
    if not row["frames"] or not row["frames"]["value"]:
        issues.append("no_frames")
        row["status"] = "damaged"
    elif last is None:
        issues.append("no_chunks")
        row["status"] = "damaged"
    elif last + (video.get("sample_size") or 1) > r.valid or \
            any(i.startswith("box_truncated:/") and i.count("/") == 1 for i in issues):
        issues.append("media_truncated")            # a box of the top level does not fit
        row["status"] = "incomplete"
    elif any(i.startswith(("box_", "too_many", "stsz_", "stts_", "stco_", "co64_")) for i in issues):
        row["status"] = "damaged"


# ---- EXIF photos --------------------------------------------------------------------

TIFF_SIZE = {1: 1, 2: 1, 3: 2, 4: 4, 5: 8, 6: 1, 7: 1, 8: 2, 9: 4, 10: 8, 11: 4, 12: 8, 13: 4}


class Tiff:
    """Bounded TIFF/EXIF reader: every IFD is read once, values only on request."""

    def __init__(self, r, base, end, issues):
        self.r, self.base, self.end, self.issues = r, base, end, issues
        h = r.read_at(base, 8)
        self.en = {b"II": "<", b"MM": ">"}.get(h[:2])
        if not self.en or struct.unpack(self.en + "H", h[2:4])[0] != 42:
            raise FormatError("not a TIFF structure")
        self.first = struct.unpack(self.en + "I", h[4:])[0]
        self.seen = set()

    def ifd(self, off):
        """({tag: (type, count, value offset in the file)}, next IFD)"""
        if off in self.seen or len(self.seen) >= MAX_IFDS:
            self.issues.append("exif_ifd_loop")
            return {}, 0
        self.seen.add(off)
        at = self.base + off
        if off < 8 or at + 2 > self.end:
            self.issues.append("exif_out_of_range")
            return {}, 0
        n = struct.unpack(self.en + "H", self.r.read_at(at, 2))[0]
        if n > MAX_TAGS or at + 2 + 12 * n > self.end:
            self.issues.append("exif_out_of_range")
            return {}, 0
        data, tags = self.r.read_at(at + 2, 12 * n), {}
        for i in range(n):
            tag, typ, count = struct.unpack_from(self.en + "HHI", data, 12 * i)
            size = TIFF_SIZE.get(typ, 0) * count
            if not size:
                continue
            pos = at + 2 + 12 * i + 8
            if size > 4:
                pos = self.base + struct.unpack_from(self.en + "I", data, 12 * i + 8)[0]
                if pos + size > self.end:
                    self.issues.append(f"exif_value_out_of_range:0x{tag:04x}")
                    continue
            tags.setdefault(tag, (typ, count, pos))
        tail = at + 2 + 12 * n
        nxt = struct.unpack(self.en + "I", self.r.read_at(tail, 4))[0] if tail + 4 <= self.end else 0
        return tags, nxt

    def raw(self, tags, tag, limit=4096):
        typ, count, pos = tags.get(tag, (0, 0, 0))
        return self.r.read_at(pos, min(TIFF_SIZE.get(typ, 0) * count, limit)) if count else b""

    def ints(self, tags, tag):
        typ, count, _ = tags.get(tag, (0, 0, 0))
        fmt = {1: "B", 3: "H", 4: "I"}.get(typ)
        if not fmt:
            return []
        b = self.raw(tags, tag, 1 << 20)
        n = len(b) // struct.calcsize(fmt)
        return list(struct.unpack(f"{self.en}{n}{fmt}", b))


def exif_meta(r, base, end, row):
    """Fills times, model, camera_key, shared_id. Returns the Tiff and IFD0 for the caller."""
    issues = row["issues"]
    t = Tiff(r, base, end, issues)
    ifd0, _ = t.ifd(t.first)
    sub = t.ints(ifd0, 0x8769)
    exif = t.ifd(sub[0])[0] if sub else {}
    row["model"] = _text(t.raw(ifd0, 0x110, 64))
    serial = _text(t.raw(exif, 0xA431, 64))
    shutter, world, world_en = None, b"", t.en

    if 0x927C in exif:                          # Nikon MakerNote: own TIFF header at +10
        _, size, pos = exif[0x927C]
        if size >= 18 and r.read_at(pos, 6) == b"Nikon\0":
            try:
                note = Tiff(r, pos + 10, min(end, pos + size), issues)
                mk, _ = note.ifd(note.first)
                serial = serial or _text(note.raw(mk, 0x1D, 64))
                shutter = (note.ints(mk, 0xA7) or [None])[0]
                world, world_en = note.raw(mk, 0x24, 4), note.en
            except FormatError as e:
                issues.append(f"makernote:{e}")
    if serial and serial.strip("0"):
        row["camera_key"] = _key("camera", row["model"], serial)

    found = []
    for source, ifd, tag, off_tag, sub_tag in (
            ("exif:DateTimeOriginal", exif, 0x9003, 0x9011, 0x9291),
            ("exif:DateTimeDigitized", exif, 0x9004, 0x9012, 0x9292),
            ("exif:DateTime", ifd0, 0x132, 0x9010, 0x9290)):
        local = parse_datetime(t.raw(ifd, tag, 64))
        if local is None:
            continue
        offset, offset_source = parse_offset(t.raw(exif, off_tag, 16)), f"exif:0x{off_tag:04x}"
        if offset is None:
            offset, offset_source = parse_world_time(world, world_en), "makernote:0x0024"
        frac = t.raw(exif, sub_tag, 16).split(b"\0")[0].strip()
        ms, precision = 0, "second"
        if re.fullmatch(rb"\d{1,9}", frac):
            ms = int((frac + b"000")[:3])
            precision = {1: "100ms", 2: "10ms"}.get(len(frac), "1ms")
        found.append(make_time(source, local=local, offset=offset, offset_source=offset_source,
                               precision=precision, ms=ms))
    found = [f for f in found if f]
    row["times"] = found + row["times"]
    row["shutter_count"] = shutter
    return t, ifd0


def _jpeg_segments(r):
    """(marker, payload offset, payload size) up to the first scan."""
    off = 2
    for _ in range(1024):
        if off + 4 > r.valid:
            raise FormatError("jpeg_header_truncated")
        b = r.read_at(off, 4)
        if b[0] != 0xFF:
            raise FormatError("jpeg_marker_expected")
        if b[1] == 0xFF:                        # fill byte
            off += 1
            continue
        size = struct.unpack(">H", b[2:])[0]
        if size < 2 or off + 2 + size > r.valid:
            raise FormatError("jpeg_header_truncated")
        yield b[1], off + 4, size - 2
        if b[1] == 0xDA:
            return
        off += 2 + size
    raise FormatError("jpeg_too_many_segments")


def jpeg_meta(r, row):
    issues = row["issues"]
    if r.valid < 4 or r.read_at(0, 2) != b"\xff\xd8":
        raise FormatError("not a JPEG file")
    exif = False
    try:
        for marker, off, size in _jpeg_segments(r):
            if marker == 0xE1 and not exif and size > 14 and r.read_at(off, 6) == b"Exif\0\0":
                exif = True
                try:
                    exif_meta(r, off + 6, off + size, row)
                except FormatError as e:
                    issues.append(f"exif:{e}")
            elif marker == 0xE2 and size > 12 and r.read_at(off, 4) == b"MPF\0":
                try:
                    t = Tiff(r, off + 4, off + size, issues)
                    row["mpf_images"] = (t.ints(t.ifd(t.first)[0], 0xB001) or [None])[0]
                except FormatError as e:
                    issues.append(f"mpf:{e}")
            elif 0xC0 <= marker <= 0xCF and marker not in (0xC4, 0xC8, 0xCC) and size >= 5:
                row["height"], row["width"] = struct.unpack(">HH", r.read_at(off + 1, 4))
    except FormatError as e:
        issues.append(str(e))
        row["status"] = "incomplete" if "truncated" in str(e) else "damaged"
        return
    if not exif:
        issues.append("no_exif")
    tail = r.read_at(max(0, r.valid - 65536), min(65536, r.valid)).rstrip(b"\0")
    if not tail.endswith(b"\xff\xd9"):
        issues.append("jpeg_no_end_marker")
        row["status"] = "incomplete"


def nef_meta(r, row):
    """NEF / NRW: a TIFF file. Whole when all strips named by IFD0 and its SubIFDs are inside."""
    t, ifd0 = exif_meta(r, 0, r.valid, row)
    ifds = [ifd0] + [t.ifd(o)[0] for o in t.ints(ifd0, 0x14A)[:8]]
    best = 0
    for d in ifds:
        w, h = (t.ints(d, 0x100) or [0])[0], (t.ints(d, 0x101) or [0])[0]
        if w * h > best:
            best, row["width"], row["height"] = w * h, w, h
        for start, length in ((0x111, 0x117), (0x201, 0x202), (0x144, 0x145)):
            for o, n in zip(t.ints(d, start), t.ints(d, length)):
                if o + n > r.valid:
                    row["issues"].append("strip_truncated")
                    row["status"] = "incomplete"
                    return
    if not best:
        row["issues"].append("no_image")
        row["status"] = "damaged"


# ---- rows ---------------------------------------------------------------------------

def media_kind(path):
    """('video' | 'photo', format) by extension, None for other files and macOS '._' files."""
    name = path.rsplit("/", 1)[-1].upper()
    ext = name[name.rfind("."):] if "." in name[1:] else ""
    if name.startswith("."):
        return None
    if ext in VIDEO_EXT:
        return "video", VIDEO_EXT[ext]
    if ext in PHOTO_EXT:
        return "photo", PHOTO_EXT[ext]
    return None


def file_meta(r, path, slot=None, volume=None, fs_times=()):
    """Metadata row of one opened file. Never raises for a damaged file."""
    kind, fmt = media_kind(path)
    row = {"slot": slot, "volume": volume, "path": path, "bytes": r.size, "valid_bytes": r.valid,
           "kind": kind, "format": fmt, "status": "ok", "time": None, "times": list(fs_times),
           "frames": None, "fps": None, "timecode": None, "codec": None, "width": None,
           "height": None, "model": None, "camera_key": None, "shared_id": None,
           "embedded_name": None, "shutter_count": None, "mpf_images": None, "issues": []}
    try:
        if not r.valid:
            row["status"] = "incomplete"
            row["issues"].append("empty")
        elif kind == "video":
            video_meta(r, row)
        elif fmt == "JPEG":
            jpeg_meta(r, row)
        elif fmt in ("NEF", "NRW"):
            nef_meta(r, row)
        else:
            row["issues"].append("format_not_parsed")   # HEIF: no sample to verify against
        if isinstance(r, CardFile):
            r.check_chain()
    except (FormatError, struct.error, OSError) as e:
        row["status"] = "damaged"
        row["issues"].append(f"unreadable:{e}")
    if r.valid < r.size and row["status"] == "ok":
        row["status"] = "incomplete"
        row["issues"].append("valid_bytes_short")
    if row["embedded_name"] and row["embedded_name"].upper() != path.rsplit("/", 1)[-1].upper():
        row["issues"].append("renamed")
    row["issues"] = list(dict.fromkeys(row["issues"]))[:32]
    row["time"] = row["times"][0] if row["times"] else None
    return row


def _order(row):
    return row["path"].upper(), row["path"]


def card_identity(st):
    """Compare both name and open file at the start and end of a read."""
    return st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns


def scan_card(image, slot):
    """{'slot', 'state': 'ok'|'missing'|'error', 'volume', 'files': [...], 'problems': [...]}"""
    out = {"slot": slot, "state": "missing", "volume": None, "files": [], "problems": []}
    if image is None or not Path(image).exists():
        return out
    try:
        stamp = card_identity(Path(image).stat())
        with Card(image) as card:
            out["state"] = "ok"
            out["volume"] = volume = {"serial": card.serial, "label": card.label}
            out["problems"] = card.problems[:64]
            rows = [file_meta(card.open(e), e["path"], slot, volume, e["times"])
                    for e in card.entries if not e["directory"] and media_kind(e["path"])]
            if card_identity(os.fstat(card.f.fileno())) != stamp or card_identity(card.path.stat()) != stamp:
                raise FormatError("card changed during metadata scan")
            out["files"] = sorted(rows, key=_order)
    except (FormatError, OSError) as e:
        out.update(state="error", files=[], volume=None, problems=[str(e)])
    return out


def scan_folder(root, slot):
    """The same for files in a host folder (no directory times: copying changes them)."""
    root = Path(root)
    out = {"slot": slot, "state": "ok", "volume": None, "files": [], "problems": []}
    for p in root.rglob("*"):
        name = p.relative_to(root).as_posix()
        if p.is_file() and media_kind(name):
            r = HostFile(p)
            try:
                out["files"].append(file_meta(r, name, slot))
            finally:
                r.close()
    out["files"].sort(key=_order)
    return out


def list_media(image, slot="cfexpress"):
    return scan_card(image, slot)["files"]


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("card", nargs="?", help="CFexpress image")
    ap.add_argument("--sd", help="microSD image")
    ap.add_argument("--folder", help="host folder instead of a card image")
    a = ap.parse_args()
    if a.folder:
        out = [scan_folder(a.folder, "cfexpress")]
    elif a.card or a.sd:
        out = [scan_card(a.card, "cfexpress"), scan_card(a.sd, "microsd")]
    else:
        ap.error("a card image or --folder is required")
    json.dump({"cards": out}, sys.stdout, indent=1)
    print()


if __name__ == "__main__":
    main()
