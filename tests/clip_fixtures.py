#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Small synthetic clips, photos and exFAT cards for the clip metadata tests.

  python3 tests/clip_fixtures.py <dir>      writes the example cards used by the tests

No camera data: structures only, pictures are a few filler bytes. Serial numbers are invented.
"""
import calendar
import struct
import sys
import time
from pathlib import Path

MAC = 2082844800
CLUSTER = 4096
SERIAL = b"9900001"


def secs(text):
    return calendar.timegm(time.strptime(text, "%Y-%m-%d %H:%M:%S"))


def stamp(t):
    return time.strftime("%Y:%m:%d %H:%M:%S", time.gmtime(t)).encode() + b"\0"


def offset_text(minutes):
    return b"%c%02d:%02d\0" % (b"-+"[minutes >= 0], abs(minutes) // 60, abs(minutes) % 60)


# ---- video --------------------------------------------------------------------------

def box(kind, *payload):
    body = b"".join(payload)
    return struct.pack(">I4s", len(body) + 8, kind) + body


def nctg(entries):
    size = {2: 1, 3: 2, 4: 4, 5: 8, 7: 1}
    return b"".join(struct.pack(">IHH", tag, typ, len(b) // size[typ]) + b for tag, typ, b in entries)


def clip(codec=b"NR3D", local=None, offset=120, frames=48, rate=(24000, 1001), size=None,
         preview=b"p1", serial=SERIAL, tc=None, drop=False, name=None, model=b"NIKON ZR\0",
         nikon=True, mvhd=True, stsz=None, extra_stts=()):
    """local = camera time as seconds of the calendar time (secs()), None = blank."""
    raw = codec in (b"NR3D", b"NRAW")
    size = size or ((6060, 3410) if raw else (1920, 1080))
    unix = local - 60 * (offset or 0) if local is not None else None
    when = unix + MAC if unix is not None and mvhd else 0
    per = 64 if raw else 16
    nominal = round(rate[0] / rate[1])

    def moov(base):
        times = struct.pack(">II", when, when)
        stsd = struct.pack(">II", 0, 1) + struct.pack(">I4s", 86, codec) + bytes(24) + \
            struct.pack(">HH", *size) + bytes(50)
        stts = struct.pack(">II", 0, 1 + len(extra_stts)) + struct.pack(">II", frames, rate[1]) + \
            b"".join(struct.pack(">II", *x) for x in extra_stts)
        stbl = box(b"stbl", box(b"stsd", stsd), box(b"stts", stts),
                   box(b"stsz", struct.pack(">III", 0, per, frames if stsz is None else stsz)),
                   box(b"co64", struct.pack(">IIQ", 0, 1, base)))
        tracks = box(b"trak", box(b"tkhd", bytes(4), times, bytes(72)), box(
            b"mdia", box(b"mdhd", bytes(4), times, struct.pack(">II", rate[0], frames * rate[1]),
                         bytes(4)),
            box(b"hdlr", bytes(8), b"vide", bytes(13)), box(b"minf", stbl)))
        if tc is not None:
            entry = struct.pack(">I4s", 34, b"tmcd") + bytes(8) + bytes(4) + \
                struct.pack(">III", drop, rate[0], rate[1]) + bytes((nominal, 0))
            tracks += box(b"trak", box(b"mdia", box(b"hdlr", bytes(8), b"tmcd", bytes(13)), box(
                b"minf", box(b"stbl", box(b"stsd", struct.pack(">II", 0, 1), entry),
                             box(b"co64", struct.pack(">IIQ", 0, 1, base + per * frames))))))
        udta = b""
        if nikon:
            tags = [(0x01, 2, b"NIKON CORPORATION\0"), (0x02, 2, model)]
            if local is not None:
                tags += [(0x11, 2, stamp(local)), (0x12, 2, stamp(local))]
            tags += [(0x13, 4, struct.pack(">II", frames, 0)), (0x16, 5, struct.pack(">II", *rate))]
            if offset is not None:
                tags.append((0x19, 2, offset_text(offset)))
            if name:
                n = name.encode() + b"\0"
                tags.append((0x523D, 7, struct.pack(">HH", len(n) + 4, 0x1056) + n))
            if serial:
                tags.append((0x110A431, 2, serial + b"\0"))
            udta = box(b"udta", box(b"NCDT", box(b"NCTG", nctg(tags)),
                                    box(b"NCVW", preview * 100) if preview else b""))
        return box(b"moov", box(b"mvhd", bytes(4), times, struct.pack(">II", rate[0], frames * rate[1]),
                                bytes(80)), tracks, udta)

    head = box(b"ftyp", b"niko\0\0\0\1niko")
    base = len(head) + len(moov(0)) + 8
    media = bytes([7]) * (per * frames) + (struct.pack(">I", tc) if tc is not None else b"")
    return head + moov(base) + box(b"mdat", media)


# ---- photos -------------------------------------------------------------------------

def ifd(entries, at, en="<"):
    """One IFD at offset `at` of the TIFF structure; entries = (tag, type, count, bytes)."""
    entries = sorted(entries)
    out, data = struct.pack(en + "H", len(entries)), b""
    data_at = at + 6 + 12 * len(entries)
    for tag, typ, count, raw in entries:
        if len(raw) <= 4:
            value = raw.ljust(4, b"\0")
        else:
            value = struct.pack(en + "I", data_at + len(data))
            data += raw + bytes(len(raw) % 2)
        out += struct.pack(en + "HHI", tag, typ, count) + value
    return out + bytes(4) + data


def exif(local=None, offset=120, sub=b"44", serial=SERIAL, shutter=None, model=b"NIKON ZR\0",
         base_entries=(), world=None):
    def text(tag, raw):
        return tag, 2, len(raw), raw

    first = [text(0x110, model), *base_entries]
    sub_ifd = []
    if local is not None:
        first.append(text(0x132, stamp(local)))
        sub_ifd += [text(0x9003, stamp(local)), text(0x9004, stamp(local))]
        if offset is not None:
            sub_ifd += [text(t, offset_text(offset)) for t in (0x9010, 0x9011, 0x9012)]
        if sub is not None:
            sub_ifd += [text(t, sub + b"\0") for t in (0x9290, 0x9291, 0x9292)]
    if serial:
        sub_ifd.append(text(0xA431, serial + b"\0"))
    note = []
    if shutter is not None:
        note.append((0xA7, 4, 1, struct.pack("<I", shutter)))
    if world is not None:
        note.append((0x24, 7, 4, struct.pack("<hBB", world, 0, 2)))
    if note:
        raw = b"Nikon\0\x02\x11\0\0" + b"II*\0" + struct.pack("<I", 8) + ifd(note, 8)
        sub_ifd.append((0x927C, 7, len(raw), raw))
    first.append((0x8769, 4, 1, b"\0\0\0\0"))
    at = 8 + len(ifd(first, 8))
    first[-1] = (0x8769, 4, 1, struct.pack("<I", at))
    return b"II*\0" + struct.pack("<I", 8) + ifd(first, 8) + ifd(sub_ifd, at)


def jpeg(size=(6048, 4032), with_exif=True, **kw):
    def segment(marker, body):
        return b"\xff" + bytes([marker]) + struct.pack(">H", len(body) + 2) + body
    app1 = segment(0xE1, b"Exif\0\0" + exif(**kw)) if with_exif else b""
    sof = segment(0xC0, b"\x08" + struct.pack(">HH", size[1], size[0]) + b"\x01\x01\x11\0")
    return b"\xff\xd8" + app1 + sof + segment(0xDA, b"\x01\x01\0\0\x3f\0") + b"\x55" * 300 + b"\xff\xd9"


def nef(size=(6048, 4032), **kw):
    def build(strip):
        return exif(base_entries=[(0x100, 4, 1, struct.pack("<I", size[0])),
                                  (0x101, 4, 1, struct.pack("<I", size[1])),
                                  (0x111, 4, 1, struct.pack("<I", strip)),
                                  (0x117, 4, 1, struct.pack("<I", 900))], **kw)
    return build(len(build(0))) + b"\x33" * 900


# ---- exFAT card ---------------------------------------------------------------------

def fat_stamp(t):
    y, mo, d, h, mi, s = time.gmtime(t)[:6]
    return (y - 1980) << 25 | mo << 21 | d << 16 | h << 11 | mi << 5 | s // 2, t % 2 * 100


def entry_set(name, attributes, first, size, valid, when=None, utc=0, centis=0, contiguous=True):
    units = name.encode("utf-16le")
    chunks = [units[i:i + 30] for i in range(0, len(units), 30)]
    fat, odd = fat_stamp(when) if when is not None else (0, 0)
    e = bytearray(32)
    e[0], e[1] = 0x85, 1 + len(chunks)
    struct.pack_into("<HHIII", e, 4, attributes, 0, fat, fat, fat)
    e[20] = e[21] = odd + centis
    e[22] = e[23] = e[24] = utc
    s = bytearray(32)
    s[0], s[1], s[3] = 0xC0, 3 if contiguous else 1, len(units) // 2
    struct.pack_into("<QIIQ", s, 8, valid, 0, first, size)
    group = e + s + b"".join(b"\xc1\0" + c.ljust(30, b"\0") for c in chunks)
    total = 0
    for i, v in enumerate(group):
        if i not in (2, 3):
            total = (((total >> 1) | ((total & 1) << 15)) + v) & 0xFFFF
    struct.pack_into("<H", group, 2, total)
    return bytes(group)


class File:
    def __init__(self, path, data, when=None, utc=0, centis=0, valid=None, size=None,
                 fragmented=False):
        self.path, self.data, self.when, self.utc, self.centis = path, data, when, utc, centis
        self.size = len(data) if size is None else size
        self.valid = self.size if valid is None else valid
        self.fragmented = fragmented


def card_image(path, files, serial=0x1234ABCD, label="TEST", mbr=False):
    """Writes a minimal exFAT volume (no allocation bitmap, read-only use)."""
    clusters = {}                   # number -> bytes
    fat = {}
    free = [2]

    def store(data, fragmented=False):
        n = max(1, -(-len(data) // CLUSTER))
        step = 2 if fragmented else 1
        first, used = free[0], []
        for i in range(n):
            c = first + i * step
            clusters[c] = data[i * CLUSTER:(i + 1) * CLUSTER]
            used.append(c)
        for a, b in zip(used, used[1:]):
            fat[a] = b
        fat[used[-1]] = 0xFFFFFFFF
        free[0] = used[-1] + 1
        return first, n

    tree = {"": b""}
    for f in files:
        parts = f.path.split("/")
        for i in range(1, len(parts)):
            tree.setdefault("/".join(parts[:i]), b"")
    for f in files:
        first = store(f.data, f.fragmented)[0] if f.data else 0
        folder, _, name = f.path.rpartition("/")
        tree[folder] += entry_set(name, 0x20, first, f.size, f.valid, f.when, f.utc, f.centis,
                                  not f.fragmented)
    root = 0
    for folder in sorted(tree, key=lambda d: (-d.count("/") - bool(d), d)):
        body = tree[folder]
        if not folder:
            units = label.encode("utf-16le")
            body = b"\x83" + bytes([len(label)]) + units.ljust(30, b"\0") + body
        first, n = store(body + bytes(32))
        if folder:
            parent, _, name = folder.rpartition("/")
            tree[parent] += entry_set(name, 0x10, first, n * CLUSTER, n * CLUSTER)
        else:
            root = first
    count = free[0] + 8
    fat_sectors = (count * 4 + 8 + 511) // 512
    heap = 24 + fat_sectors
    total = heap + count * CLUSTER // 512
    boot = bytearray(512)
    boot[:11] = b"\xeb\x76\x90EXFAT   "
    struct.pack_into("<QQIIIIII", boot, 64, 0, total, 24, fat_sectors, heap, count, root, serial)
    boot[104:114] = b"\0\1\0\0\x09\x03\x01\x80\0\0"
    boot[510:] = b"\x55\xaa"
    image = bytearray(total * 512)
    image[:512] = boot
    for c, v in fat.items():
        struct.pack_into("<I", image, 24 * 512 + 4 * c, v)
    for c, data in clusters.items():
        at = heap * 512 + (c - 2) * CLUSTER
        image[at:at + len(data)] = data
    if mbr:
        head = bytearray(1 << 20)
        struct.pack_into("<BBBBBBBBII", head, 446, 0, 0, 0, 0, 7, 0, 0, 0, 2048, total)
        head[510:512] = b"\x55\xaa"
        image = head + image
    Path(path).write_bytes(image)
    return Path(path)


# ---- example cards ------------------------------------------------------------------

T0 = secs("2026-09-11 10:00:00")


def example(out):
    """Two cards with every ordinary case; returns their paths."""
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    cf, sd = [], []

    def add(card, path, data, t):
        card.append(File(path, data, when=t))

    d = "DCIM/100NIKON/"
    add(cf, d + "DSC_9998.R3D", clip(local=T0, preview=b"a1"), T0)
    add(cf, d + "DSC_9998.MP4", clip(b"avc1", local=T0, preview=b"a1"), T0)
    add(cf, d + "DSC_9999.NEF", nef(local=T0 + 60, shutter=10), T0 + 60)
    add(cf, d + "DSC_9999.JPG", jpeg(local=T0 + 60, shutter=10), T0 + 60)
    d = "DCIM/101NIKON/"                        # numbering starts again in a new folder
    add(cf, d + "DSC_0001.R3D", clip(local=T0 + 120, preview=b"a2"), T0 + 120)
    add(sd, d + "DSC_0001.MP4", clip(b"avc1", local=T0 + 120, preview=b"a2"), T0 + 120)
    add(cf, d + "DSC_0002.NEF", nef(local=T0 + 180, shutter=11), T0 + 180)
    add(sd, d + "DSC_0002.JPG", jpeg(local=T0 + 180, shutter=11), T0 + 180)
    add(sd, d + "DSC_0003.MP4", clip(b"avc1", local=T0 + 240, preview=b"a3"), T0 + 240)
    add(cf, d + "A001_C001_0911AB.R3D", clip(local=T0 + 300, preview=b"a4",
                                             name="A001_C001_0911AB.R3D"), T0 + 300)
    add(sd, d + "A001_C001_0911AB.MP4", clip(b"avc1", local=T0 + 300, preview=b"a4",
                                             name="A001_C001_0911AB.MP4"), T0 + 300)
    add(cf, d + "DSC_0004.MOV", clip(b"hvc1", local=T0 + 360, size=(3840, 2160), preview=b"a5"), T0 + 360)
    return (card_image(out / "cfexpress.raw", cf, 0x11112222, "CFE", mbr=True),
            card_image(out / "microsd.raw", sd, 0x33334444, "MSD"))


if __name__ == "__main__":
    print(*example(sys.argv[1]), sep="\n")
