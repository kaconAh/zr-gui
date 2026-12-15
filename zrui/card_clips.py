#!/usr/bin/env python3
"""List the video clips on a zrui virtual card (read-only): codec, size, frames, rate.

  python3 zrui/card_clips.py <runs-dir>/cfexpress-card.raw
  GET /api/clips   ·   MCP zr_clips

R3D NE FX 6K is coded 6060x3410.
Reads the exFAT directory and the MP4/ISO-BMFF sample tables (stsd/stsz/mdhd) of every
.R3D/.NEV/.MOV/.MP4. A clip still being written has no moov yet and shows as incomplete.
"""
import json
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from inspect_virtual_exfat import catalog          # noqa: E402
from virtual_exfat_file import VirtualExfatFile    # noqa: E402

VIDEO = (".R3D", ".NEV", ".MOV", ".MP4")
CONTAINERS = ("moov", "trak", "mdia", "minf", "stbl")


def _boxes(f, off, end, path, out):
    while off + 8 <= end:
        size, typ = struct.unpack(">I4s", f.read_at(off, 8))
        hdr = 8
        if size == 1:
            size = struct.unpack(">Q", f.read_at(off + 8, 8))[0]
            hdr = 16
        if size == 0:
            size = end - off
        if size < hdr:
            break
        name = path + "/" + typ.decode("latin1")
        out.append((name, off, size, hdr))
        if typ.decode("latin1") in CONTAINERS:
            _boxes(f, off + hdr, off + size, name, out)
        off += size


def clip_info(card, name):
    f = VirtualExfatFile(card, name)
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
        elif p.endswith("/stsd"):
            e = f.read_at(off + hdr + 8, 48)
            cur["codec"] = e[4:8].decode("latin1")
            if cur["codec"] == "tmcd" and len(e) >= 33:
                flags, _ts, _fd, nf = struct.unpack(">IIIB", e[20:33])
                cur["tmcd_flags"], cur["tmcd_nf"] = flags, nf
            else:
                cur["width"], cur["height"] = struct.unpack(">HH", e[32:36])
        elif p.endswith("/stsz"):
            _, ss, cnt = struct.unpack(">III", f.read_at(off + hdr, 12))
            cur["frames"] = cnt
        elif p.endswith("/co64") and cur.get("codec") == "tmcd":
            b = f.read_at(off + hdr, 16)
            if len(b) >= 16 and struct.unpack(">I", b[4:8])[0] > 0:
                cur["tmcd_off"] = struct.unpack(">Q", b[8:16])[0]
        elif p.endswith("/stco") and cur.get("codec") == "tmcd":
            b = f.read_at(off + hdr, 12)
            if len(b) >= 12 and struct.unpack(">I", b[4:8])[0] > 0:
                cur["tmcd_off"] = struct.unpack(">I", b[8:12])[0]
        elif p.endswith("/mdhd"):
            b = f.read_at(off + hdr, 32)
            if b[0] == 0:
                ts, du = struct.unpack(">II", b[12:20])
            else:
                ts, du = struct.unpack(">I", b[20:24])[0], struct.unpack(">Q", b[24:32])[0]
            cur["timescale"], cur["duration"] = ts, du
    video = next((t for t in tracks if t.get("width")), None)
    tmcd = next((t for t in tracks if t.get("codec") == "tmcd"), None)
    row = {"path": name, "bytes": f.size, "complete": bool(video)}
    if video:
        fr, ts, du = video.get("frames", 0), video.get("timescale", 0), video.get("duration", 0)
        secs = du / ts if ts else 0
        row.update(codec=video.get("codec"), width=video["width"], height=video["height"],
                   frames=fr, seconds=round(secs, 3), fps=round(fr / secs, 3) if secs else None,
                   audio_tracks=sum(1 for t in tracks if t is not video and t.get("codec") and t.get("codec") != "tmcd"))
    if tmcd and tmcd.get("tmcd_off") and tmcd.get("tmcd_nf"):
        nf = tmcd["tmcd_nf"]
        df = bool(tmcd.get("tmcd_flags", 0) & 1)
        v = struct.unpack(">I", f.read_at(tmcd["tmcd_off"], 4))[0]
        sep = ";" if df else ":"
        row["start_tc"] = f"{(v // (nf * 3600)) % 24:02d}:{(v // (nf * 60)) % 60:02d}:{(v // nf) % 60:02d}{sep}{v % nf:02d}"
    return row


def list_clips(card):
    card = Path(card)
    files = [r["path"] for r in catalog(card)["files"]
             if not r.get("directory") and r["path"].upper().endswith(VIDEO)]
    rows = []
    for n in sorted(files):
        try:
            rows.append(clip_info(card, n))
        except Exception as e:  # noqa: BLE001 - e.g. a clip still being written
            rows.append({"path": n, "complete": False, "error": str(e)})
    return rows


PHOTO = (".JPG", ".NEF", ".NRW", ".HIF")


def list_photos(card):
    """Still images on the card (P11): path and size, newest name last."""
    card = Path(card)
    return [{"path": r["path"], "bytes": r["bytes"], "complete": r.get("valid_bytes") == r["bytes"]}
            for r in sorted(catalog(card)["files"], key=lambda r: r["path"])
            if not r.get("directory") and r["path"].upper().endswith(PHOTO)]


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
