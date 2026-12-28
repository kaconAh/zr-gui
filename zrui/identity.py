# SPDX-License-Identifier: GPL-2.0-or-later
"""Identity of one emulator run: what is really executing, and what it should be.

server.py stores the report as <run_dir>/identity.json after every power-on and shows its
status in /api/status. "mismatch" is evidence of a wrong input, "unproven" is a check that
could not be made. An unproven check is never reported as a match.

    identity.py report RUNS_DIR                    print the report of the newest run
    identity.py manifest BINARY QEMU_TREE [--source ROOT] [--output FILE]
        after a plain ninja build: write BINARY.build-manifest.json or FILE, refused when the
        overlay in QEMU_TREE/hw/arm differs from ROOT/qemu or is newer than the binary
"""
from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
STOCK = {"3816aedfb282d43a789621a7ace741ef3c2696ea318c35a29f2fdac214682978": "stock C2.00"}
CODECS = ("libavcodec", "libavutil", "libx264", "libx265", "libjpeg", "libhe", "libSvt", "libdav1d", "libz")
FLAG_PREFIXES = ("ZR_", "ZRUI_", "WL_ZR_", "QEMU_")
SIDECARS = (".rec.json", ".osd.json")


def sha256(path: Path) -> str:
    """Re-read every byte for reports, manifests and ready-state snapshots."""
    path = Path(path)
    with path.open("rb") as f:
        before = os.fstat(f.fileno())
        digest = hashlib.file_digest(f, "sha256").hexdigest()
        after = path.stat()
        if (not os.path.samestat(before, after) or before.st_size != after.st_size
                or before.st_mtime_ns != after.st_mtime_ns or before.st_ctime_ns != after.st_ctime_ns):
            raise OSError(f"{path} changed during identity verification")
    return digest


def process_path(pid: int) -> str | None:
    """Executable of a live process as the kernel sees it, not argv[0]."""
    link = Path(f"/proc/{pid}/exe")
    if link.exists():
        return os.readlink(link)
    try:
        buf = ctypes.create_string_buffer(4096)
        n = ctypes.CDLL("/usr/lib/libproc.dylib").proc_pidpath(int(pid), buf, len(buf))
        return buf.value.decode() if n > 0 else None
    except OSError:
        return None


def loaded_libraries(pid: int, binary: Path) -> tuple[list[str], str]:
    """Non-system libraries mapped by the process, else the ones the binary asks for."""
    for command, source in ((["lsof", "-a", "-p", str(pid), "-d", "txt", "-Fn"], "process"),
                            (["lsof", "-a", "-p", str(pid), "-d", "mem", "-Fn"], "process"),
                            (["otool", "-L", str(binary)], "linked"), (["ldd", str(binary)], "linked")):
        try:
            text = subprocess.run(command, capture_output=True, text=True, timeout=20).stdout
        except (OSError, subprocess.SubprocessError):
            continue
        names = {os.path.realpath(m) for m in re.findall(r"(/\S+?\.(?:dylib|so)(?:\.[0-9.]+)?)(?=\s|$)", text, re.M)
                 if not m.startswith(("/usr/lib/", "/System/"))}
        if names:
            return sorted(names), source
    return [], "unavailable"


def library_row(path: str) -> dict:
    row = {"path": path, "version": None, "sha256": None}
    cellar = re.search(r"/Cellar/[^/]+/([^/]+)/", path)
    so = re.search(r"\.so\.([0-9.]+)$", path)
    if cellar or so:
        row["version"] = (cellar or so)[1]
    try:
        row["sha256"] = sha256(Path(path))
    except OSError:
        pass
    return row


def find_manifest(binary: Path, root: Path = ROOT) -> Path | None:
    """The manifest next to the binary, or the one tools/build.py writes for this checkout."""
    for path in (Path(str(binary) + ".build-manifest.json"), binary.parent / "build-manifest.json",
                 root / ".local/build-manifest.json"):
        if path.is_file():
            return path
    return None


def current_sources(root: Path) -> dict[str, str]:
    return {p.relative_to(root).as_posix(): sha256(p) for p in sorted((root / "qemu").rglob("*"))
            if p.is_file() and "__pycache__" not in p.parts}


def check_build(binary: Path, digest: str, root: Path = ROOT) -> dict:
    out: dict = {"manifest": None, "mismatch": [], "unproven": []}
    path = find_manifest(binary, root)
    if not path:
        out["unproven"].append("no build manifest: the source of this binary is unknown")
        return out
    out["manifest"] = str(path)
    try:
        manifest = json.loads(path.read_text())
        expected, sources = manifest["binary_sha256"], dict(manifest["sources"])
    except (OSError, ValueError, KeyError, TypeError) as e:
        out["mismatch"].append(f"unreadable build manifest: {e!r}")
        return out
    if digest != expected:
        out["mismatch"].append(f"binary {digest[:12]} is not the manifest's {str(expected)[:12]}")
        return out          # its source list says nothing about this binary
    now = current_sources(root)
    changed = sorted(n for n in set(now) | set(sources) if now.get(n) != sources.get(n))
    if changed:
        out["mismatch"].append("source changed since the build: " + ", ".join(changed[:12])
                               + (f" and {len(changed) - 12} more" if len(changed) > 12 else ""))
    return out


def check_main(kernel: str | None) -> dict:
    out: dict = {"path": kernel, "sha256": None, "known_as": None, "sidecars": {}, "mismatch": [], "unproven": []}
    if not kernel or not Path(kernel).is_file():
        out["mismatch"].append("MAIN image missing")
        return out
    out["sha256"] = sha256(Path(kernel))
    out["bytes"] = Path(kernel).stat().st_size
    out["known_as"] = STOCK.get(out["sha256"])
    for suffix in SIDECARS:
        path = Path(kernel + suffix)
        if not path.is_file():
            out["sidecars"][suffix] = None
            if not out["known_as"]:
                out["unproven"].append(f"custom MAIN without {suffix}")
            continue
        row = {"sha256": sha256(path)}
        try:
            body = json.loads(path.read_text())
            if not isinstance(body, dict):
                raise ValueError("not an object")
            row["main_sha256"] = body.get("sha256")
            if body.get("sha256") and body["sha256"] != out["sha256"]:
                out["mismatch"].append(f"{suffix} belongs to another MAIN {str(body['sha256'])[:12]}")
        except (OSError, ValueError) as e:
            row["error"] = str(e)
            out["mismatch"].append(f"unreadable {suffix}: {e}")
        out["sidecars"][suffix] = row
    return out


def card_row(path: Path | None, inserted: bool) -> dict:
    """Size and boot region only. The image is tens of GB and changes while running."""
    row: dict = {"path": str(path) if path else None, "inserted": inserted}
    if inserted and path and path.is_file():
        st = path.stat()
        with path.open("rb") as f:
            f.seek(1024 * 1024)
            head = f.read(12 * 512)
        row.update(bytes=st.st_size, allocated_bytes=st.st_blocks * 512, inode=st.st_ino,
                   boot_region_sha256=hashlib.sha256(head).hexdigest())
    return row


def machine_flags(argv: list[str]) -> dict[str, str]:
    """Keep the last value across machine options and unescape QEMU's doubled commas."""
    flags: dict[str, str] = {}
    for arg, options in zip(argv, argv[1:]):
        if arg not in ("-M", "-machine"):
            continue
        for item in options.replace(",,", "\0").split(","):
            name, sep, value = item.partition("=")
            if sep:
                flags[name] = value.replace("\0", ",")
    return flags


def effective(argv: list[str], env: dict) -> dict:
    """The launch options that matter to a test, read back from the child's argv and environment."""
    flags = machine_flags(argv)
    on = {k: flags.get(k) == "on" for k in ("zr-boot-video", "zr-pdaf-model", "zr-lens-af", "zr-rgb-zone-model",
                                            "zr-lv-ae-model")}
    return {"boot": "direct" if on["zr-boot-video"] else "sequential", "rtc_tick": "ZR_RTC_TICK" in env,
            "pdaf": on["zr-pdaf-model"], "lens_af": on["zr-lens-af"], "scene": flags.get("zr-scene", "fixture"),
            "rgb_zones": on["zr-rgb-zone-model"], "lv_ae": on["zr-lv-ae-model"],
            "exact_cntfrq_requested": str(env.get("ZR_EXACT_CNTFRQ", "")).startswith("1"),
            "perf_cache_requested": env.get("ZR_PERF_CACHE") != "0",
            "wave5_trace": str(env.get("ZR_WAVE5_TRACE", "")).startswith("1"),
            "log": env.get("ZR_LOG", "verbose")}


def collect(*, pid: int, argv: list[str], env: dict, source_binary: str, card: Path | None, card_inserted: bool,
            sd: Path | None = None, sd_inserted: bool = False, root: Path = ROOT, timing: dict | None = None) -> dict:
    running = process_path(pid)
    report: dict = {"schema": 1, "time": time.strftime("%Y-%m-%dT%H:%M:%S"), "pid": pid, "mismatch": [], "unproven": []}
    binary = Path(running or argv[0])
    row: dict = {"running": running, "argv0": argv[0], "source": source_binary, "sha256": None}
    if not running:
        report["unproven"].append("process path unavailable, argv[0] used")
    elif os.path.realpath(running) != os.path.realpath(argv[0]):
        report["mismatch"].append(f"process runs {running}, not {argv[0]}")
    if binary.is_file():
        row["sha256"] = sha256(binary)
        source = Path(source_binary)
        if source.is_file():
            row["source_sha256"] = sha256(source)
            if row["source_sha256"] != row["sha256"]:
                report["mismatch"].append("the source binary was replaced after this run started")
        # The copy in the binary store has no manifest: use the one of the file it came from.
        row["build"] = check_build(source if source.is_file() else binary, row["sha256"], root)
    else:
        report["mismatch"].append(f"running binary is gone: {binary}")
    report["qemu"] = row
    libs, source_of = loaded_libraries(pid, binary)
    report["libraries"] = {"source": source_of, "codecs": [library_row(p) for p in libs
                                                         if Path(p).name.startswith(CODECS)],
                           "other": [p for p in libs if not Path(p).name.startswith(CODECS)]}
    if not report["libraries"]["codecs"]:
        report["unproven"].append("codec libraries not identified")
    report["main"] = check_main(argv[argv.index("-kernel") + 1] if "-kernel" in argv else None)
    report["effective"] = effective(argv, env)
    if timing:
        report["timing"] = timing
    report["environment"] = {k: env[k] for k in sorted(env) if k.startswith(FLAG_PREFIXES)}
    report["argv"] = argv
    report["card"] = card_row(card, card_inserted)
    report["sd_card"] = card_row(sd, sd_inserted)
    for part in (row.get("build"), report["main"], timing):
        for key in ("mismatch", "unproven"):
            report[key] += (part or {}).get(key, [])
    return grade(report)


def grade(report: dict) -> dict:
    report["status"] = "mismatch" if report["mismatch"] else "unproven" if report["unproven"] else "ok"
    return report


def add_timing(report: dict, timing: dict) -> dict:
    """The clocks QEMU itself reported, known only after its monitor answered."""
    old = report.get("timing") or {}
    for key in ("mismatch", "unproven"):
        kept = [x for x in report[key] if x not in old.get(key, [])]
        report[key] = kept + timing.get(key, [])
    report["timing"] = timing
    return grade(report)


def write(report: dict, path: Path) -> None:
    # A writer must never publish another writer's partially filled temporary file.
    fd, name = tempfile.mkstemp(dir=path.parent, prefix=f".{path.name}.")
    tmp = Path(name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(json.dumps(report, indent=1, ensure_ascii=False) + "\n")
        tmp.replace(path)
    finally:
        tmp.unlink(missing_ok=True)


def write_manifest(binary: Path, tree: Path, root: Path, out: Path | None = None) -> Path:
    overlays = [p for p in sorted((root / "qemu").glob("nikon-*")) if p.suffix in (".c", ".h")]
    for p in overlays:
        built = tree / "hw/arm" / p.name
        if not built.is_file() or sha256(built) != sha256(p):
            raise SystemExit(f"{p.name} in the QEMU tree differs from the source")
        if built.stat().st_mtime_ns > binary.stat().st_mtime_ns:
            raise SystemExit(f"{p.name} is newer than the binary: build first")
    out = out or Path(str(binary) + ".build-manifest.json")
    write({"schema": 1, "binary": binary.name, "binary_sha256": sha256(binary), "sources": current_sources(root)}, out)
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="command", required=True)
    show = sub.add_parser("report")
    show.add_argument("runs_dir", type=Path)
    make = sub.add_parser("manifest")
    make.add_argument("binary", type=Path)
    make.add_argument("tree", type=Path)
    make.add_argument("--source", type=Path, default=ROOT)
    make.add_argument("--output", type=Path)
    args = ap.parse_args()
    if args.command == "manifest":
        print(write_manifest(args.binary.resolve(), args.tree.resolve(), args.source.resolve(), args.output))
        return
    reports = sorted(args.runs_dir.glob("zr-*/identity.json"), key=lambda p: p.stat().st_mtime)
    if not reports:
        sys.exit("no identity report in this runs directory")
    report = json.loads(reports[-1].read_text())
    print(json.dumps({k: report[k] for k in ("status", "mismatch", "unproven", "qemu", "main", "effective", "libraries",
                                            "card")}, indent=1))
    sys.exit(report["status"] == "mismatch")


if __name__ == "__main__":
    main()
