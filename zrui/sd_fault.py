#!/usr/bin/env python3
"""Opt-in runtime faults of the virtual microSD (ZRUI_SD_FAULT=1 with ZRUI_SD_CARD=1).

  GET  /api/test/sd-fault                          state and counters
  POST /api/test/sd-fault {"action": "status"}
       {"action": "remove"}                        card detect, SDHCI removal, supply off
       {"action": "insert", "image": PATH}         the same card, or another image of this runs dir
       {"action": "io-error", "kind": "crc"|"timeout", "count": 0}   CMD24/25 data errors
            optional "after_writes": N (matching writes that still succeed) and
            "lba": [first, last] (only writes starting in this sector range)
       {"action": "slow", "kib_s": 800, "latency_us": 0}             guest-time write speed
       {"action": "disk-full", "free_mib": 8}      standby only: remove, fill exFAT, insert
       {"action": "clear"}                         end io-error / slow (the card stays as it is)

  GET/POST /api/test/cfe-media {"action": "status"|"remove"|"insert", "image": PATH}
       exchanges the CFexpress medium in standby (same size image); refused during REC

No guest RAM is written and neither QEMU nor the guest restarts. A nearly full card is a
normal exFAT volume with one big file, so the firmware meets the real end of its allocation
bitmap; no I/O error is involved. Filling a stopped image:
  python3 zrui/sd_fault.py CARD.raw --free-mib 8
"""
import argparse
import json
import math
import os
import re
from pathlib import Path
import struct
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from virtual_exfat_window import window  # noqa: E402

FILLER = "FILLER.BIN"


def enabled() -> bool:
    return os.environ.get("ZRUI_SD_FAULT", "0") not in ("", "0")


def machine_option() -> str:
    """Extra -M properties; empty (argv unchanged) unless switched on."""
    return ",zr-sd-fault-model=on" if enabled() else ""


def fill_card(path: Path, free_mib: float, name: str = FILLER) -> dict:
    """Leave about free_mib MiB free: one sparse root file takes the last free clusters."""
    path = Path(path)
    origin, _ = window(path)
    with path.open("r+b") as f:
        def read(off, n):
            f.seek(origin + off)
            return bytearray(f.read(n))

        def write(off, data):
            f.seek(origin + off)
            f.write(data)
        boot = read(0, 512)
        sector, cluster = 1 << boot[108], 1 << (boot[108] + boot[109])
        fat, fat_len, heap, count, root = struct.unpack_from("<IIIII", boot, 80)

        def at(c):
            return heap * sector + (c - 2) * cluster
        # root directory chain
        chain, c = [], root
        while 2 <= c < count + 2 and c not in chain:
            chain.append(c)
            c = struct.unpack("<I", read(fat * sector + c * 4, 4))[0]
        bitmap = None
        free_slot = None
        for c in chain:
            data = read(at(c), cluster)
            for i in range(0, cluster, 32):
                if data[i] == 0x81 and bitmap is None:
                    bitmap = struct.unpack_from("<IQ", data, i + 20)
                if data[i] == 0:
                    if i + 96 <= cluster:
                        free_slot = at(c) + i
                    break
            if free_slot:
                break
        if not bitmap or not free_slot:
            raise ValueError("no allocation bitmap or no room in the exFAT root directory")
        bits = read(at(bitmap[0]), bitmap[1])
        free = [k for k in range(count) if not bits[k // 8] >> (k % 8) & 1]
        keep = math.ceil(free_mib * 1048576 / cluster)
        take = free[keep:]
        if not take:
            return {"cluster": cluster, "free_bytes": len(free) * cluster, "filler_bytes": 0}
        for k in take:
            bits[k // 8] |= 1 << (k % 8)
        table = read(fat * sector, (count + 2) * 4)
        for k, following in zip(take, take[1:] + [None]):
            struct.pack_into("<I", table, (k + 2) * 4, 0xffffffff if following is None else following + 2)
        size = len(take) * cluster
        units = name.encode("utf-16-le")
        if len(name) > 15:
            raise ValueError("filler name longer than 15 characters")
        entry = bytearray(96)
        stamp = (46 << 25) | (12 << 21) | (1 << 16) | (12 << 11)
        entry[0], entry[1] = 0x85, 2
        struct.pack_into("<H", entry, 4, 0x20)
        struct.pack_into("<III", entry, 8, stamp, stamp, stamp)
        entry[32], entry[33], entry[35] = 0xc0, 1, len(name)
        h = 0
        for b in name.upper().encode("utf-16-le"):
            h = (((h >> 1) | ((h & 1) << 15)) + b) & 0xffff
        struct.pack_into("<H", entry, 36, h)
        struct.pack_into("<Q", entry, 40, 0)                 # valid data: none, stays sparse
        struct.pack_into("<IQ", entry, 52, take[0] + 2, size)
        entry[64] = 0xc1
        entry[66:66 + len(units)] = units
        cs = 0
        for i, b in enumerate(entry):
            if i not in (2, 3):
                cs = (((cs >> 1) | ((cs & 1) << 15)) + b) & 0xffff
        struct.pack_into("<H", entry, 2, cs)
        write(fat * sector, table)
        write(at(bitmap[0]), bits)
        write(free_slot, entry)
        used = round(100 * (count - keep) / count)
        for start in (0, 12 * sector):                        # PercentInUse, not checksummed
            write(start + 112, bytes([used]))
    return {"cluster": cluster, "free_bytes": min(keep, len(free)) * cluster, "filler_bytes": size}


class SdFault:
    def __init__(self, machine):
        self.m = machine
        self.removed_ns = {}        # slot property -> guest time of the removal

    def _require_cfe_standby(self):
        # C2.00 only. See tests/live_short_rec.py and server.REC_FLAGS_ADDR.
        # Separate HMP reads and qom-set cannot exclude a concurrent REC.
        def word(addr):
            reply = self.m.hmp(f"xp /1wx {addr:#x}")
            match = re.fullmatch(r"\s*([0-9a-fA-F]+):\s*0x([0-9a-fA-F]{8})\s*", reply)
            if not match or int(match[1], 16) != addr:
                raise RuntimeError("cannot verify CFexpress standby")
            return int(match[2], 16)

        if (self.m.ai.recording() or word(0xa0544ea6c) or
                word(0xa03ee2718) & 0x10 or word(0xa02830f88)):
            raise RuntimeError("the CFexpress card can only be exchanged in standby: stop REC first")

    def _prop(self, value=None, prop="zr-sd-fault"):
        m = self.m
        if not m.qmp or m.state not in ("running", "paused"):
            raise RuntimeError("the emulator is not running")
        if value is None:
            return json.loads(m.qmp.cmd("qom-get", {"path": "/machine", "property": prop}))
        if prop == "zr-cfe-media":
            self._require_cfe_standby()  # after any reinsertion delay
        return m.qmp.cmd("qom-set", {"path": "/machine", "property": prop, "value": value})

    def _exchange(self, value, prop="zr-sd-fault"):
        """remove / insert. The firmware polls the slots, so a card put back too soon is
        taken for the old one (cached allocation bitmap): keep it out for 3 s of guest time."""
        now = self._prop()["guest_ns"]
        if value == "remove":
            self._prop(value, prop)
            self.removed_ns[prop] = now
            return
        end = time.monotonic() + 90
        while now - self.removed_ns.get(prop, 0) < 3_000_000_000:
            if time.monotonic() > end:
                raise RuntimeError("the guest did not run for 3 s since the removal")
            time.sleep(0.2)
            now = self._prop()["guest_ns"]
        self._prop(value, prop)

    def status(self) -> dict:
        if not enabled() or not self.m.sd_inserted:
            return {"enabled": False, "hint": "start zrui with ZRUI_SD_CARD=1 ZRUI_SD_FAULT=1"}
        return {**self._prop(), "image": str(self.m.sd_path)}

    def run(self, body: dict) -> dict:
        action = str(body.get("action", "status"))
        if action == "status":
            return self.status()
        if not self.status()["enabled"]:
            raise RuntimeError("sd-fault is off; start zrui with ZRUI_SD_CARD=1 ZRUI_SD_FAULT=1")
        extra = {}
        if action == "remove":
            self._exchange("remove")
        elif action == "insert":
            self._insert(body.get("image"))
        elif action == "io-error":
            kind, count = str(body.get("kind", "crc")), int(body.get("count", 0))
            if kind not in ("crc", "timeout") or count < 0:
                raise ValueError("io-error needs kind crc|timeout and count >= 0 (0 = until clear)")
            after, lba = int(body.get("after_writes", 0)), body.get("lba") or [0, 0xffffffff]
            if after < 0 or len(lba) != 2 or not 0 <= int(lba[0]) <= int(lba[1]) <= 0xffffffff:
                raise ValueError("after_writes must be >= 0 and lba a [first, last] sector pair")
            self._prop(f"write-error:{kind}:{count}:{after}:{int(lba[0])}:{int(lba[1])}")
        elif action == "slow":
            self._prop(f"slow:{int(body.get('kib_s', 0))}:{int(body.get('latency_us', 0))}")
        elif action == "disk-full":
            if self.m.ai.recording():
                raise RuntimeError("disk-full exchanges the card contents: standby only, stop REC first")
            if self._prop()["present"]:
                self._exchange("remove")
            extra["filled"] = fill_card(self.m.sd_path, float(body.get("free_mib", 8)))
            self._insert(None)
        elif action == "clear":
            self._prop("clear")
        else:
            raise ValueError(f"unknown sd-fault action {action}")
        return {**self.status(), **extra}

    def _insert(self, image):
        if image:
            path = self._own(image)
            self._exchange(f"insert:{path}")
            self.m.sd_path = path
        else:
            self._exchange("insert")

    def _own(self, image) -> Path:
        path = Path(str(image)).resolve()
        if path.parent != self.m.runs_root.resolve() or not path.is_file():
            raise ValueError("only images inside this instance's own runs dir can be inserted")
        if path in (self.m.card_path.resolve(), self.m.sd_path.resolve()):
            raise ValueError("this image belongs to the other slot or is the current card")
        return path

    def cfe(self, body: dict) -> dict:
        """Standby exchange of the CFexpress medium (file numbering across cards)."""
        action = str(body.get("action", "status"))
        if not self.status()["enabled"] or not self.m.card_inserted:
            if action == "status":
                return {"enabled": False}
            raise RuntimeError("cfe-media is off; start zrui with ZRUI_SD_CARD=1 ZRUI_SD_FAULT=1")
        if action == "remove":
            self._exchange("remove", "zr-cfe-media")
        elif action == "insert":
            path = self._own(body["image"]) if body.get("image") else None
            self._require_cfe_standby()  # reject before waiting as well
            self._exchange(f"insert:{path}" if path else "insert", "zr-cfe-media")
            if path:
                self.m.card_path = path
        elif action != "status":
            raise ValueError(f"unknown cfe-media action {action}")
        return {**self._prop(prop="zr-cfe-media"), "image": str(self.m.card_path)}


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("card", type=Path)
    p.add_argument("--free-mib", type=float, required=True)
    a = p.parse_args()
    print(json.dumps(fill_card(a.card, a.free_mib)))
