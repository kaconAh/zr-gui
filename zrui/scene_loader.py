"""Convert real media (PNG/JPG/DNG/MOV/MP4/R3D/NEV or image sequences) into
NZ9RAW1 14-bit RGGB Bayer frames for QEMU's zr-scene property.

Pure Python stdlib + ffmpeg/ffprobe (works under `python3.12 -I`).
"""
from __future__ import annotations

import array
import hashlib
import os
import shutil
import struct
import subprocess
from pathlib import Path

MODE_RASTERS: dict[str, tuple[int, int]] = {
    "3:2": (6048, 4032),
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
    "underexposed", "solid:", "motion", "noise", "flash", "faces",
)

# Exact inverse of nikon-raw-pixels.h sRGB tone LUT -> 14-bit linear [0..16383]
_SRGB_TO_LIN14: tuple[int, ...] = tuple(
    max(0, min(16383, round(
        ((i / 255.0) / 12.92 if (i / 255.0) <= 0.04045
         else (((i / 255.0) + 0.055) / 1.055) ** 2.4) * 16383.0
    )))
    for i in range(256)
)


def is_nz9raw(path: Path) -> bool:
    try:
        with path.open("rb") as f:
            return f.read(8) == b"NZ9RAW1\x00"
    except OSError:
        return False


def write_nz9raw_from_rgb24(rgb: bytes, width: int, height: int, out_path: Path) -> Path:
    """Pack an RGB24 buffer (width x height, even dimensions) as RGGB 14-bit NZ9RAW1."""
    if width < 60 or height < 24 or (width & 1) or (height & 1):
        raise ValueError(f"invalid even dimensions {width}x{height}")
    expected = width * height * 3
    if len(rgb) < expected:
        raise ValueError(f"short rgb24 buffer: got {len(rgb)}, need {expected}")
    lut = _SRGB_TO_LIN14
    samples = array.array("H", [0]) * (width * height)
    row_stride = width * 3
    for y in range(0, height, 2):
        r0_off = y * row_stride
        r1_off = r0_off + row_stride
        d0_off = y * width
        d1_off = d0_off + width
        # Row 0: R, G, R, G ...
        for x in range(0, width, 2):
            p0 = r0_off + x * 3
            p1 = r1_off + x * 3
            samples[d0_off + x] = lut[rgb[p0]]          # R
            samples[d0_off + x + 1] = lut[rgb[p0 + 4]]  # Gr
            samples[d1_off + x] = lut[rgb[p1 + 1]]      # Gb
            samples[d1_off + x + 1] = lut[rgb[p1 + 5]]  # B
    header = struct.pack("<8s6I", b"NZ9RAW1\x00", width, height, 14, 0, 0, 16383)
    tmp = out_path.with_suffix(out_path.suffix + ".tmp")
    with tmp.open("wb") as f:
        f.write(header)
        if os.sys.byteorder != "little":
            samples.byteswap()
        samples.tofile(f)
    os.replace(tmp, out_path)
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


def _ffmpeg_extract_rgb24(src: Path, w: int, h: int, max_frames: int) -> list[bytes]:
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        raise RuntimeError("ffmpeg not found in PATH")
    vf = f"scale={w}:{h}:force_original_aspect_ratio=increase,crop={w}:{h}"
    cmd = [
        ffmpeg, "-v", "error", "-i", str(src),
        "-vf", vf, "-frames:v", str(max(1, max_frames)),
        "-f", "rawvideo", "-pix_fmt", "rgb24", "pipe:1",
    ]
    raw = subprocess.check_output(cmd, timeout=120)
    frame_bytes = w * h * 3
    n = len(raw) // frame_bytes
    if n == 0:
        raise RuntimeError(f"ffmpeg produced 0 frames for {src}")
    return [raw[i * frame_bytes:(i + 1) * frame_bytes] for i in range(n)]


def prepare_media_scene(source: str, cache_root: Path, mode: str = "native",
                        max_frames: int = 16) -> str:
    """Convert a media file or directory into a QEMU zr-scene spec ('file:...' or 'seq:...')."""
    src = Path(source).expanduser().resolve()
    if not src.exists():
        raise FileNotFoundError(f"scene source not found: {src}")

    if src.is_file() and is_nz9raw(src):
        return f"file:{src}"

    if src.is_dir():
        raws = sorted(src.glob("*.raw"))
        if raws and is_nz9raw(raws[0]):
            return f"seq:{src}"
        imgs = sorted(
            p for p in src.iterdir()
            if p.is_file() and p.suffix.lower() in (".png", ".jpg", ".jpeg", ".tif", ".tiff", ".dng", ".bmp", ".ppm")
        )[:max_frames]
        if not imgs:
            raise ValueError(f"no supported image or .raw files in {src}")
        key = hashlib.sha256(
            f"dir:{src}:{mode}:{len(imgs)}:{imgs[0].stat().st_mtime_ns}".encode()
        ).hexdigest()[:16]
        out_dir = cache_root / f"seq-{key}"
        if out_dir.is_dir() and list(out_dir.glob("*.raw")):
            return f"seq:{out_dir}"
        out_dir.mkdir(parents=True, exist_ok=True)
        w, h = _target_dims(imgs[0], mode)
        for idx, img in enumerate(imgs):
            frames = _ffmpeg_extract_rgb24(img, w, h, 1)
            write_nz9raw_from_rgb24(frames[0], w, h, out_dir / f"frame_{idx:04d}.raw")
        return f"seq:{out_dir}"

    # Single image or video clip (PNG, JPG, DNG, MOV, MP4, R3D, NEV)
    st = src.stat()
    key = hashlib.sha256(
        f"file:{src}:{st.st_size}:{st.st_mtime_ns}:{mode}:{max_frames}".encode()
    ).hexdigest()[:16]
    is_video = src.suffix.lower() in (".mov", ".mp4", ".r3d", ".nev", ".mkv", ".avi", ".mxf")
    w, h = _target_dims(src, mode)
    if is_video and max_frames > 1:
        out_dir = cache_root / f"seq-{key}"
        if out_dir.is_dir() and list(out_dir.glob("*.raw")):
            return f"seq:{out_dir}"
        out_dir.mkdir(parents=True, exist_ok=True)
        frames = _ffmpeg_extract_rgb24(src, w, h, max_frames)
        for idx, frame in enumerate(frames):
            write_nz9raw_from_rgb24(frame, w, h, out_dir / f"frame_{idx:04d}.raw")
        return f"seq:{out_dir}"

    cache_root.mkdir(parents=True, exist_ok=True)
    out_file = cache_root / f"frame-{key}.raw"
    if not out_file.is_file():
        frames = _ffmpeg_extract_rgb24(src, w, h, 1)
        write_nz9raw_from_rgb24(frames[0], w, h, out_file)
    return f"file:{out_file}"


def resolve_scene_spec(spec: str, cache_root: Path, mode: str = "native",
                       max_frames: int = 16) -> str:
    """Resolve either a synthetic scene spec or a media file/directory path."""
    s = (spec or "fixture").strip()
    if s == "mountains":
        return "file:" + str(Path(__file__).resolve().parent / "scenes" / "mountains.nz9raw")
    if not s or any(s == p or s.startswith(p) for p in SYNTHETIC_PREFIXES):
        return s or "fixture"
    if s.startswith("file:") or s.startswith("seq:"):
        raw_path = s.split(":", 1)[1]
        p = Path(raw_path).expanduser()
        if p.is_file() and is_nz9raw(p):
            return f"file:{p.resolve()}"
        if p.is_dir() and any(is_nz9raw(x) for x in p.glob("*.raw")):
            return f"seq:{p.resolve()}"
        return prepare_media_scene(raw_path, cache_root, mode=mode, max_frames=max_frames)
    return prepare_media_scene(s, cache_root, mode=mode, max_frames=max_frames)
