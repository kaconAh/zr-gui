#!/usr/bin/env python3
"""Read-only free space and card state of both Nikon ZR slots, from stock firmware RAM.

Opt-in: ZRUI_CARD_DIAG=1, then GET /api/card-capacity[?rate=<bytes/s>][&files=1][&overhead=0].
Nothing is written to the guest and no guest code is called; values come from
static C2.00 objects (see ADDR) read through the monitor command `xp`.

Three layers are kept apart on purpose:
  fs     exFAT/FAT middleware volume table: the live count, changed by every cluster
         allocation and release. This is the value to use.
  dcf    the firmware's storage snapshot: statfs result taken at mount and after a file
         is finished, the clusters given to open files since, and a fixed reserve.
         GUI and recording code use it, so it explains the number on the LCD.
  mrap   recording application copy; only filled while recording, zeros in standby.
         Zero there means "no data", never "card full".
"""
import hashlib
import struct
import time

RAM = (0xA00000000, 0xA40000000)
HEAP_ALIAS = 0x400000000     # heap pointers use VA 0xExxxxxxxx for the same RAM (HMP gva2gpa)
ADDR = {
    "card": 0xA031CAE90,       # blockdev ptr[2], init result[2], partition class[2]
    "sd_detect": 0xA02FE093C,  # microSD card detect cached by the SD driver, 1 = inserted
    "fs": 0xA059355F8,         # fs ready, mounted count, ..., volume table at +0x38
    "dcf_drives": 0xA056F6888,  # heap object per drive
    "reserve": 0xA05715FC8,    # fixed reserve tables
    "mrap": 0xA05456210,       # recording application state
}
FS_VOLUMES, FS_STRIDE, FS_LEN = 0x38, 0xE0, 0x38 + 2 * 0xE0
DCF_INFO, DCF_LEN = 0x2372C8, 0x68
RESERVE_LEN, MRAP_LEN = 0xF8, 0xF0
# Verify the layout against guest memory without embedding any firmware code.
SITES = (0x40911828, 0x408d4074, 0x408c4914, 0x409169cc, 0x40769988)
LAYOUT_SHA256 = "7f4dd1323b9ec9b327add9e9a30f6ab5dab2fee67bfdac4bba319248f70a0624"
SLOTS = (("cfexpress", "A:"), ("microsd", "B:"))
FS_TYPE = {1: "FAT12", 2: "FAT16", 3: "FAT32", 4: "exFAT"}
MAX_SECONDS = 359999          # 99:59:59, stock cap
FILE_BASE = 96 << 20          # stock recording overhead per file


def u16(b, o):
    return struct.unpack_from("<H", b, o)[0]


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def decode_fs(table):
    """Volumes by drive name. A slot without an entry is not mounted; what is left in the
    unnamed entry belongs to the previous card and must not be used."""
    out = {}
    for i in range(2):
        v = table[FS_VOLUMES + i * FS_STRIDE:][:FS_STRIDE]
        name = v[0x10:0x18].split(b"\0")[0].decode("latin1")
        if not name:
            continue
        cluster = u16(v, 0x74) * u32(v, 0x80)
        total = u64(v, 0xB8) - 1 if u64(v, 0xB8) else 0
        free = u64(v, 0x30)
        sane = (v[0x70] == 1 and v[0x72] in FS_TYPE and cluster >= 512 and not cluster & cluster - 1
                and 0 < total <= 0xFFFFFFF5 and free <= total)
        out[name] = {"entry": i, "state": v[0x70], "type": FS_TYPE.get(v[0x72], str(v[0x72])),
                     "cluster_size": cluster, "total_clusters": total, "free_clusters": free, "valid": sane}
    return out


def ceil_div(a, b):
    return -(-a // b) if b else 0


def decode_reserve(table, drive, cluster):
    """Fixed reserve in clusters: common entries and entries of one drive,
    each ceil(bytes / cluster) plus a fixed number of clusters."""
    n, per = min(u16(table, 0), 10), min(u16(table, 2 + 2 * drive), 10)
    rows = [table[8 + 8 * i:][:8] for i in range(n)] + [table[0x58 + 0x50 * drive + 8 * i:][:8] for i in range(per)]
    return sum(ceil_div(u32(r, 4), cluster) + r[0] for r in rows)


def decode_dcf(info, reserve, drive):
    status, cluster = u32(info, 4), u32(info, 0x1C)
    total, free, open_files = u64(info, 0x20), u64(info, 0x28), u32(info, 0x30)
    fixed = decode_reserve(reserve, drive, cluster)
    usable = max(0, free - fixed - open_files) if status == 1 and not info[0x62] else 0
    return {"drive": u32(info, 0), "status": status, "write_protected": bool(info[8]),
            "up_to_date": info[0x38] == 1, "phase": u32(info, 0x3C), "cluster_size": cluster, "total_clusters": total,
            "free_clusters": free, "open_files_clusters": open_files, "fixed_reserve_clusters": fixed,
            "blocked": bool(info[0x62]), "usable_clusters": usable}


def decode_mrap(a, slot):
    b = a[0x78 + 0x20 * slot:]
    if u32(b, 8) == 0:
        return None
    return {"status": u32(b, 8), "free_bytes": u64(b, 0x10), "cluster_size": u32(b, 0x18),
            "effective_slot": u32(a, 0xC0), "files": u32(a, 0xD0), "clip_ms": u32(a, 0xD4), "total_ms": u32(a, 0xD8)}


def estimate_seconds(usable_bytes, rate, files=1, overhead=0):
    """Stock formula: whole seconds that fit after 96 MiB per file, one second held back.
    rate is bytes/s of everything written to this card. None = unknown."""
    if usable_bytes is None or not rate or rate <= 0:
        return None
    left = usable_bytes - files * FILE_BASE - overhead
    if left < rate:
        return 0
    return min(left // rate - 1, MAX_SECONDS)


def decode(raw, rate=None, files=1, overhead=0):
    """Both slots from one consistent set of memory blocks (see read_blocks)."""
    fs_ready = u32(raw["fs"], 0) != 0
    volumes = decode_fs(raw["fs"]) if fs_ready else {}
    slots = {}
    for i, (slot, drive) in enumerate(SLOTS):
        card = raw["card"]
        init, part = u32(card, 0x10 + 4 * i), u32(card, 0x18 + 4 * i)
        block = raw["block"][i]
        info = raw["dcf"][i]
        dcf = decode_dcf(info, raw["reserve"], i) if info else None
        fs = volumes.get(drive)
        mounted = fs is not None if fs_ready else None
        valid = bool(fs and fs["valid"])
        ready = (valid and init == 0 and (dcf is None or dcf["status"] == 1)) if fs_ready else None
        # During boot an empty slot and a slot not probed yet look the same; the storage
        # object says "no card" for certain only once it is marked up to date.
        present = None
        if mounted or slot == "microsd" and fs_ready and u32(raw["sd_detect"], 0) == 1:
            present = True
        elif fs_ready and dcf and dcf["up_to_date"] and dcf["status"] == 0:
            present = False
        wp = block[0x14] != 0 if mounted and block else dcf["write_protected"] if mounted and dcf else None
        row = {"present": present, "mounted": mounted, "ready": ready, "write_protected": wp,
               "filesystem": fs["type"] if valid else None,
               "cluster_size": fs["cluster_size"] if valid else None,
               "free_bytes": fs["free_clusters"] * fs["cluster_size"] if valid else None,
               "total_bytes": fs["total_clusters"] * fs["cluster_size"] if valid else None,
               "source": "fs-volume-table" if valid else None}
        row["reserve"] = row["usable_bytes"] = row["snapshot"] = None
        if valid and dcf and dcf["status"] == 1 and dcf["cluster_size"] == fs["cluster_size"]:
            c = fs["cluster_size"]
            # While files are open the snapshot keeps its old free count and adds every cluster
            # written since. Those are already gone from the live count; only the part promised
            # but not allocated yet is still to be held back.
            pending = max(0, dcf["open_files_clusters"] - (dcf["free_clusters"] - fs["free_clusters"]))
            row["reserve"] = {"fixed_bytes": dcf["fixed_reserve_clusters"] * c,
                              "pending_bytes": pending * c}
            row["usable_bytes"] = max(0, fs["free_clusters"] - dcf["fixed_reserve_clusters"] - pending) * c
            row["snapshot"] = {"free_bytes": dcf["free_clusters"] * c, "usable_bytes": dcf["usable_clusters"] * c,
                               "lag_bytes": (dcf["free_clusters"] - fs["free_clusters"]) * c}
        row["stale"] = bool(valid and (not dcf or dcf["status"] != 1 or dcf["cluster_size"] != fs["cluster_size"]
                                       or dcf["free_clusters"] != fs["free_clusters"]))
        row["estimate_s"] = estimate_seconds(row["usable_bytes"], rate, files, overhead)
        row["recording"] = decode_mrap(raw["mrap"], i)
        row["raw"] = {"init_result": init, "partition_class": part, "fs": fs, "dcf": dcf}
        slots[slot] = row
    return {"fs_ready": fs_ready, "mounted_volumes": u32(raw["fs"], 4), "slots": slots}


def pointer(value, size):
    """Physical address of a firmware heap pointer, 0 when it cannot be one."""
    if RAM[0] + HEAP_ALIAS <= value < RAM[1] + HEAP_ALIAS:
        value -= HEAP_ALIAS
    return value if RAM[0] <= value and value + size <= RAM[1] and not value & 7 else 0


def read_blocks(read):
    raw = {k: read(ADDR[k], n) for k, n in (("card", 0x30), ("fs", FS_LEN), ("reserve", RESERVE_LEN), ("mrap", MRAP_LEN))}
    raw["sd_detect"] = read(ADDR["sd_detect"], 4)
    drives = read(ADDR["dcf_drives"], 16)
    raw["dcf"] = [read(p + DCF_INFO, DCF_LEN) if (p := pointer(u64(drives, 8 * i), DCF_INFO + DCF_LEN)) else None
                  for i in range(2)]
    raw["block"] = [read(p, 0x18) if (p := pointer(u64(raw["card"], 8 * i), 0x18)) else None for i in range(2)]
    return raw


class CardCapacity:
    """Reader with a change counter. The firmware keeps no time or generation with the
    count, so both are the reader's own: they say when a change was first seen here."""

    def __init__(self, read):
        self.read = read
        self.generation = {}
        self.supported = None

    def check_firmware(self):
        if self.supported is None:
            self.supported = hashlib.sha256(b"".join(self.read(a, 16) for a in SITES)).hexdigest() == LAYOUT_SHA256
        return self.supported

    def sample(self, rate=None, files=1, overhead=0):
        if not self.check_firmware():
            return {"supported": False, "error": "MAIN without the known C2.00 storage functions"}
        t0 = time.time()
        raw = read_blocks(self.read)
        tries = 1
        while tries < 5:  # the guest keeps running: accept two equal reads in a row
            again = read_blocks(self.read)
            tries += 1
            same = all(raw[k] == again[k] for k in ("card", "fs", "dcf", "block", "reserve"))
            raw = again
            if same:
                break
        else:
            same = False
        out = dict(decode(raw, rate, files, overhead), supported=True, consistent=same, reads=tries,
                   read_at=round(time.time(), 3), read_ms=round((time.time() - t0) * 1000, 1))
        for slot, row in out["slots"].items():
            key = (row["mounted"], row["free_bytes"], row["total_bytes"])
            old = self.generation.get(slot)
            if old is None or old[0] != key:
                old = self.generation[slot] = (key, old[1] + 1 if old else 1, out["read_at"])
            row["generation"], row["changed_at"] = old[1], old[2]
            if not same:
                row["stale"] = True
        return out
