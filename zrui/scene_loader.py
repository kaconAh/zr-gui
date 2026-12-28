"""Convert real media (PNG/JPG/DNG/MOV/MP4/R3D/NEV or image sequences) into
NZ9RAW1 14-bit RGGB Bayer frames for QEMU's zr-scene property.

Pure Python stdlib + ffmpeg/ffprobe (works under `python3.12 -I`).
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
import threading
from pathlib import Path

MODE_RASTERS: dict[str, tuple[int, int]] = {
    "open-gate": (6048, 4032),
    "og": (6048, 4032),
    "6k": (6016, 3384),
    "6k-16:9": (6016, 3384),
    "5.4k": (5376, 3024),
    "5k4": (5376, 3024),
    "uhd": (3840, 2160),
    "4k": (3840, 2160),
    "fhd": (1920, 1080),
    "lv": (1200, 800),
}

SYNTHETIC_PREFIXES = (
    "fixture", "gray-wedge", "ramp", "color-bars", "clip-",
    "underexposed", "solid:", "motion", "noise", "flash", "faces", "sweep", "lutchart",
)

# Exact inverse of nikon-raw-pixels.h sRGB tone LUT -> 14-bit linear [0..16383]
_SRGB_TO_LIN14: tuple[int, ...] = tuple(
    max(0, min(16383, round(
        ((i / 255.0) / 12.92 if (i / 255.0) <= 0.04045
         else (((i / 255.0) + 0.055) / 1.055) ** 2.4) * 16383.0
    )))
    for i in range(256)
)
_LOW = bytes(x & 255 for x in _SRGB_TO_LIN14)
_HIGH = bytes(x >> 8 for x in _SRGB_TO_LIN14)


def _validate_dims(width: int, height: int) -> None:
    # Match the raw input limits in nikon-raw-pixels.h before allocating a frame.
    if (width < 60 or height < 24 or (width | height) & 1 or max(width, height) > 16384
            or width * height > (64 << 20)):
        raise ValueError(f"unsupported scene dimensions {width}x{height}")


def is_nz9raw(path: Path) -> bool:
    try:
        with path.open("rb") as f:
            return f.read(8) == b"NZ9RAW1\x00"
    except OSError:
        return False


def _validate_raw(path: Path) -> None:
    # QEMU opens later sequence frames lazily. Reject a bad member before
    # switching the camera, so a failed load cannot leave the prior picture up.
    with path.open("rb") as stream:
        header = stream.read(32)
        size = os.fstat(stream.fileno()).st_size
    if len(header) != 32:
        raise ValueError(f"incomplete scene header: {path}")
    magic, w, h, bits, cfa, black, white = struct.unpack("<8s6I", header)
    _validate_dims(w, h)
    if (magic != b"NZ9RAW1\0" or not 1 <= bits <= 16 or cfa or not black < white < (1 << bits)
            or size != 32 + 2 * w * h):
        raise ValueError(f"invalid or incomplete scene frame: {path}")


def write_nz9raw_from_rgb24(rgb: bytes, width: int, height: int, out_path: Path) -> Path:
    """Pack an RGB24 buffer (width x height, even dimensions) as RGGB 14-bit NZ9RAW1."""
    _validate_dims(width, height)
    expected = width * height * 3
    if len(rgb) < expected:
        raise ValueError(f"short rgb24 buffer: got {len(rgb)}, need {expected}")
    header = struct.pack("<8s6I", b"NZ9RAW1\x00", width, height, 14, 0, 0, 16383)
    fd, name = tempfile.mkstemp(dir=out_path.parent, prefix=".frame-")
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(header)
            row = bytearray(width * 2)
            for y in range(height):
                start = y * width * 3
                # RG then GB. Translate each byte plane in C and interleave u16 LE.
                for dest, offset in enumerate((1, 5) if y & 1 else (0, 4)):
                    channel = rgb[start + offset:start + width * 3:6]
                    row[dest * 2::4] = channel.translate(_LOW)
                    row[dest * 2 + 1::4] = channel.translate(_HIGH)
                f.write(row)
        os.replace(name, out_path)
    finally:
        Path(name).unlink(missing_ok=True)
    return out_path


def _probe_dimensions(src: Path) -> tuple[int, int]:
    ffprobe = shutil.which("ffprobe")
    if not ffprobe:
        raise RuntimeError("ffprobe not found in PATH")
    cmd = [
        ffprobe, "-v", "error", "-select_streams", "v:0",
        "-show_entries", "stream=width,height",
        "-of", "csv=p=0:s=x", str(src),
    ]
    out = subprocess.check_output(cmd, stderr=subprocess.STDOUT, timeout=30).decode().strip()
    parts = out.splitlines()[0].split("x")
    w, h = int(parts[0]) & ~1, int(parts[1]) & ~1
    if w < 60 or h < 24:
        raise ValueError(f"unsupported source dimensions {w}x{h}")
    return w, h


def _target_dims(src: Path, mode: str) -> tuple[int, int]:
    m = (mode or "native").strip().lower()
    if m in MODE_RASTERS:
        return MODE_RASTERS[m]
    if "x" in m:
        a, b = m.split("x", 1)
        w, h = int(a) & ~1, int(b) & ~1
        if w >= 60 and h >= 24:
            return w, h
    return _probe_dimensions(src)


def _ffmpeg_extract_rgb24(src: Path, w: int, h: int, max_frames: int):
    """Keep only one decoded frame in memory and reject a partial last frame."""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg not found in PATH")
    vf = f"scale={w}:{h}:force_original_aspect_ratio=increase,crop={w}:{h}"
    cmd = [
        ffmpeg, "-v", "error", "-i", str(src),
        "-vf", vf, "-frames:v", str(max(1, max_frames)),
        "-f", "rawvideo", "-pix_fmt", "rgb24", "pipe:1",
    ]
    frame_bytes = w * h * 3
    with subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE) as proc:
        timeout = threading.Timer(120, proc.kill)
        timeout.start()
        try:
            count = 0
            while frame := proc.stdout.read(frame_bytes):
                if len(frame) != frame_bytes:
                    raise RuntimeError(f"ffmpeg returned a partial frame for {src}")
                count += 1
                yield frame
                del frame
            if proc.wait():
                raise subprocess.CalledProcessError(proc.returncode, cmd)
            if not count:
                raise RuntimeError(f"ffmpeg produced 0 frames for {src}")
        finally:
            timeout.cancel()
            if proc.poll() is None:
                proc.kill()


_SCENE_LOCK = threading.Lock()
_CACHE_STATS = dict(hits=0, misses=0, evictions=0)
_CACHE_ENTRIES = 8
_IMAGES = (".png", ".jpg", ".jpeg", ".tif", ".tiff", ".dng", ".bmp", ".ppm")
_VIDEO = (".mov", ".mp4", ".r3d", ".nev", ".mkv", ".avi", ".mxf")


def cache_info() -> dict:
    return {**_CACHE_STATS, "enabled": os.environ.get("ZR_PERF_CACHE") != "0",
            "limit_mb": int(os.environ.get("ZRUI_SCENE_CACHE_MB", "5120")), "limit": _CACHE_ENTRIES}


def _version(path: Path) -> list[int]:
    st = path.stat()
    return [st.st_dev, st.st_ino, st.st_size, st.st_mtime_ns, st.st_ctime_ns]


def _inputs(src, mode, limit):
    files = [src]
    if src.is_dir():
        files = sorted(p for p in src.iterdir() if p.suffix.lower() in _IMAGES and p.is_file())[:limit]
        if not files:
            raise ValueError(f"no supported image or .raw files in {src}")
    versions = [(str(path), _version(path)) for path in files]
    tools = [(path, _version(Path(path))) for tool in ("ffmpeg", "ffprobe") if (path := shutil.which(tool))]
    key = hashlib.sha256(json.dumps([mode, limit, versions, tools]).encode()).hexdigest()[:32]
    return files, key


def _complete(folder: Path) -> bool:
    # Only a published receipt for the exact, still intact list is a hit.
    try:
        recorded = json.loads((folder / "frames.json").read_text())
        actual = {p.name: _version(p) for p in folder.iterdir() if p.name.endswith(".raw")}
        return bool(actual) and recorded == actual
    except (OSError, ValueError):
        return False


def _reservation(root: Path, active: str, budget: int):
    # QEMU reopens sequence frames by name on every tick. Keep its active directory
    # until qom-set has accepted the next scene. Only prune this writer's own format.
    protected = active.partition(":")[2]
    candidates = []
    total = 0
    count = 0
    for folder in root.glob("scene-v2-*"):
        if (not re.fullmatch(r"scene-v2-[0-9a-f]{32}-[a-z0-9_]+", folder.name)
                or folder.is_symlink() or not (folder / "frames.json").is_file()):
            continue
        entries = list(folder.iterdir())
        if any(p.is_symlink() or not p.is_file() or not re.fullmatch(r"frames\.json|frame_\d+\.raw", p.name)
               for p in entries):
            continue
        size = sum(p.stat().st_size for p in entries)
        total += size
        count += 1
        if not protected or not Path(protected).is_relative_to(folder):
            candidates.append((folder.stat().st_mtime_ns, folder, size))
    candidates.sort(reverse=True)

    def reserve(size):
        nonlocal total, count
        while total + size > budget or count >= _CACHE_ENTRIES:
            if not candidates:
                raise ValueError("the active and requested scenes exceed ZRUI_SCENE_CACHE_MB")
            _, folder, old_size = candidates.pop()
            shutil.rmtree(folder)
            total -= old_size
            count -= 1
            _CACHE_STATS["evictions"] += 1
        total += size
    return reserve


def prepare_media_scene(source: str, cache_root: Path, mode: str = "native",
                        max_frames: int = 16, *, active: str = "") -> str:
    """Convert a media file or directory into a QEMU zr-scene spec ('file:...' or 'seq:...')."""
    src = Path(source).expanduser().resolve()
    if not src.exists():
        raise FileNotFoundError(f"scene source not found: {src}")
    if src.is_file() and is_nz9raw(src):
        _validate_raw(src)
        return f"file:{src}"
    if src.is_dir():
        raws = sorted(p for p in src.iterdir() if len(p.name) > 4 and p.name.endswith(".raw"))
        if any(is_nz9raw(p) for p in raws):
            for path in raws:
                _validate_raw(path)
            return f"seq:{src}"

    cache_root = cache_root.resolve()
    limit = max(1, max_frames) if src.is_dir() or src.suffix.lower() in _VIDEO else 1
    sequence = src.is_dir() or limit > 1

    def spec(folder):
        return f"seq:{folder}" if sequence else f"file:{folder / 'frame_0000.raw'}"

    with _SCENE_LOCK:
        options = cache_info()
        files, key = _inputs(src, mode, limit)
        cache_root.mkdir(parents=True, exist_ok=True)
        if options["enabled"]:
            for folder in cache_root.glob(f"scene-v2-{key}-*"):
                if not folder.is_symlink() and _complete(folder):
                    os.utime(folder)
                    _CACHE_STATS["hits"] += 1
                    return spec(folder)

        _CACHE_STATS["misses"] += 1
        w, h = _target_dims(files[0], mode)
        _validate_dims(w, h)
        reserve = _reservation(cache_root, active, options["limit_mb"] << 20)
        with tempfile.TemporaryDirectory(dir=cache_root, prefix=".scene-") as name:
            temp = Path(name)
            receipt = {}
            digits = max(4, len(str(limit - 1)))
            for file in files:
                for frame in _ffmpeg_extract_rgb24(file, w, h, 1 if src.is_dir() else limit):
                    reserve(32 + 2 * w * h)
                    out = temp / f"frame_{len(receipt):0{digits}d}.raw"
                    write_nz9raw_from_rgb24(frame, w, h, out)
                    del frame
                    receipt[out.name] = _version(out)
            if not receipt or (src.is_dir() and len(receipt) != len(files)):
                raise RuntimeError(f"incomplete scene conversion: {src}")
            if _inputs(src, mode, limit)[1] != key:
                raise RuntimeError(f"scene changed during conversion: {src}")
            manifest = json.dumps(receipt).encode()
            reserve(len(manifest))
            (temp / "frames.json").write_bytes(manifest)
            folder = cache_root / f"scene-v2-{key}-{temp.name[7:]}"
            temp.rename(folder)
            return spec(folder)


def resolve_scene_spec(spec: str, cache_root: Path, mode: str = "native",
                       max_frames: int = 16, *, active: str = "") -> str:
    """Resolve either a synthetic scene spec or a media file/directory path."""
    s = (spec or "fixture").strip()
    if s == "mountains":
        return "file:" + str(Path(__file__).resolve().parent / "scenes" / "mountains.nz9raw")
    if not s or any(s == p or s.startswith(p) for p in SYNTHETIC_PREFIXES):
        return s or "fixture"
    if s.startswith("file:") or s.startswith("seq:"):
        s = s.split(":", 1)[1]
    return prepare_media_scene(s, cache_root, mode=mode, max_frames=max_frames, active=active)
