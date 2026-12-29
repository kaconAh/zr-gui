#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""zrui — desktop web frontend backend for native free-running Nikon ZR QEMU.

Launches `nikon-zr-lab` natively (QMP only, no qtest/GDB, no Python peers),
streams the live 1280x800 scanout to the browser canvas, delivers button/dial
inputs over QMP (`zr-mcu-key-input`), and exposes HMP monitor + logs.
"""
import argparse
import atexit
import collections
from contextlib import contextmanager, nullcontext
import datetime
import fcntl
import json
import math
import os
import shlex
import re
import shutil
import signal
import socket
import struct
import urllib.parse
import subprocess
import sys
import tempfile
import threading
import time
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse
if str(Path(__file__).resolve().parent) not in sys.path:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
from frame_inspector import FrameInspectorRing
import rec_health
from rec_health import REC_ACTIVE_ADDR, REC_BTN_ADDR, REC_FLAGS_ADDR, RecHealthTracker
import scan_watch
import timing_profile

# Shortest time of one key state in guest ms (measured: MENU from 50 ms, REC missed at 122 ms
# while recording) and the longest wait for it in host seconds.
# A click on the shutter lasts until the camera has focused; let go earlier, it takes no picture.
KEY_MIN_MS = {"": 80, "movie": 200, "full": 700}
# The two contacts of the shutter button close one after the other. The firmware
# takes no picture when it sees both of them for the first time in one report.
SHUTTER_STAGE_MS = 250
# Sensors of the camera in the order of the board property zr-temperature, degrees Celsius
TEMPERATURES = {"processor": 45.0, "wifi": 40.0, "card": 35.0, "sensor": 35.0}
TEMPERATURE_RANGE = (-20.0, 120.0)
# Body fields of POST /api/power that change the simulated supply. Without any of
# them the request is the power button.
POWER_FIELDS = frozenset(("enabled", "pct", "external_pd", "thermal_step", "cutout",
                          "interlock_ram_write", "enforce_clean_stop"))
KEY_WAIT_MAX_S = 30.0
ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))  # -I drops the script dir
from ai_control import AIControl, Unsupported  # noqa: E402
import identity  # noqa: E402
import startup_inputs  # noqa: E402
import sd_fault  # noqa: E402
import wifi_sim  # noqa: E402
import ltc_sim  # noqa: E402
from p2_peripherals import P2PeripheralController  # noqa: E402
import snapshot  # noqa: E402
from log_writer import LogWriter  # noqa: E402
from settings_save import SHUTDOWN_STATE_ADDR, SHUTDOWN_STATE_SIZE, SettingsSave, switched_off  # noqa: E402
from scanout_shm import FrameHistory, ScanoutShm  # noqa: E402
from qmp_transport import QMPClient, Observation, parse_xp  # noqa: E402
from decoder_log import DecoderLog  # noqa: E402
WEB_DIR = Path(__file__).resolve().parent / "web"
PRESETS = Path(os.environ.get("ZRUI_PRESETS", str(Path(__file__).resolve().parent / "presets.json")))


def load_presets() -> dict:
    data = json.loads(PRESETS.read_text())
    return {k: v for k, v in data.items() if not k.startswith("_")}


def preset_menu() -> list[dict]:
    """Short names for the GUI Setup list ("_menu" in presets.json); every preset stays in the developer tools."""
    data = json.loads(PRESETS.read_text())
    return [{"group": g, "label": label, "presets": names} for g, label, *names in data.get("_menu", [])
            if names and all(n in data for n in names)]


# Launch command written by tools/prepare_firmware.py: MAIN, resource ROM loaders and
# the -M models. ZRUI_RUN_RECORD overrides.
RUN_RECORD = Path(os.environ.get("ZRUI_RUN_RECORD") or ROOT / "firmware/launch.json")
BINARY_STORE_KEEP = 8
SHARED_BIN = ROOT / ".local/build/build/qemu-system-aarch64"

DESKTOP_RUNS = Path("/tmp/zr-gui")


C200_MAIN_SIZE = 89067221


def check_firmware(path: Path) -> dict:
    """Size and SHA-256 of a MAIN to boot. ValueError for a file that is no finished build."""
    path = path.resolve()
    if not path.is_file() or path.stat().st_size < 1 << 20:
        raise ValueError(f"no firmware image: {path}")
    digest = startup_inputs.sha256(path)
    receipt = path.with_name(path.name + ".rec.json")
    if receipt.is_file():
        try:
            verified = json.loads(receipt.read_text())["sha256"]
        except (ValueError, KeyError, TypeError):
            raise ValueError(f"the build of {path} has not finished its checks") from None
        if verified != digest:
            raise ValueError(f"{path} is not the image that its build checked")
    return {"path": str(path), "bytes": path.stat().st_size, "sha256": digest}


def boot_firmware() -> str | None:
    return os.environ.get("ZRUI_FIRMWARE") or None



# ZR family=2 124-byte key body offsets (from tools/zr/zr_key_sequence.py)
# Real Nikon ZR has no physical body[0x43] (67) MENU button; the rear button
# above PLAY is i/MENU at body[0x48] (72). Keep "menu-legacy" (67) only for
# stock-FW native menu helpers.
KEY_OFFSETS = {
    "menu": 67,
    "i": 72,
    "up": 36,
    "down": 37,
    "left": 35,
    "right": 34,
    "center": 42,
    "half": 7,
    "full": 8,
    "movie": 9,
    "liveview": 88,     # ID_SW1_LIVEVIEW 0x10 (not the ZR playback button)
    # Original C2.00 decoder 0x41212d20 (body byte -> SW word bit, names from the
    # firmware ID_SW* table): ZR playback button is ID_SW1_PLAY = body 0x44.
    "play": 68,         # ID_SW1_PLAY 0x2
    "delete": 69,       # ID_SW1_DELETE 0x4000
    "info": 71,         # ID_SW1_INFO 0x80
    "protect": 73,      # ID_SW1_PROTECT 0x20
    "ok": 74,           # ID_SW1_OK 0x1
    "zoom-in": 75,      # ID_SW1_ZOOM 0x8
    "thumbnail": 76,    # ID_SW1_THUMBNAIL 0x4 (zoom out / index)
    "disp": 83,         # ID_SW2_DISP 0x100000
    "af-on": 27,        # ID_SW0_AF_ON 0x200000
    "exp-mode": 14,
    "release-mode": 16,
    "fn1": 59,          # SW0 0x4000, C2.00 decoder 0x41212d20
    "fn2": 60,
    "fn3": 61,
    "fn4": 62,
}


class _OffsetStream:
    """File view starting at a byte offset (the exFAT partition inside the MBR card)."""
    def __init__(self, f, base):
        self.f, self.base = f, base
    def seek(self, pos, whence=0):
        return self.f.seek(self.base + pos if whence == 0 else pos, whence) - self.base
    def read(self, n=-1):
        return self.f.read(n)
    def write(self, b):
        return self.f.write(b)


def add_card_root_files(card: Path, files: list[Path]) -> list[str]:
    """Copy small host files into the card root (partition at 1 MiB)."""
    sys.path.insert(0, str(ROOT / "tools"))
    from exfat_files import add_root_file
    done = []
    with card.open("r+b") as f:
        for p in files:
            add_root_file(_OffsetStream(f, 1024 * 1024), p.name.upper(), p.read_bytes())
            done.append(p.name.upper())
    return done



def binary_store() -> Path:
    """Shared by all runs directories: macOS checks a new executable file once per inode."""
    return Path(os.environ.get("ZRUI_BINARY_STORE") or ROOT / ".local/bin-store")


def private_binary_copy(binary: str, runs_root: Path) -> str:
    """Immutable copy of the binary, one file per content, executed in place by every run.

    The build may overwrite its output while a run is open, so the output is never executed.
    A new inode costs a system check at its first exec (28-89 s measured for a 13 MB binary on
    a loaded Mac, clones included), later starts of the same inode 0.05 s. Therefore the file
    is not copied per run and never replaced while its content is right.
    """
    src = Path(binary)
    if os.environ.get("ZRUI_NO_BINARY_COPY") or not src.is_file():
        return binary
    store = binary_store()
    try:
        store.mkdir(parents=True, exist_ok=True)
        lock = (store / ".lock").open("w")
    except OSError as e:
        print(f"zrui: no binary store {store}: {e}; using {runs_root / 'bin'}", file=sys.stderr, flush=True)
        store = runs_root / "bin"
        store.mkdir(parents=True, exist_ok=True)
        lock = (store / ".lock").open("w")
    with lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        digest = startup_inputs.sha256(src)
        dst = store / f"qemu-system-aarch64-{digest[:32]}"
        if not dst.is_file() or startup_inputs.sha256(dst) != digest:
            tmp = store / f"{dst.name}.tmp{os.getpid()}"
            try:
                shutil.copyfile(src, tmp)
                tmp.chmod(0o555)
                if identity.sha256(tmp) != digest:
                    raise RuntimeError(f"{src} changed while it was copied, is a build running?")
                tmp.replace(dst)
            finally:
                tmp.unlink(missing_ok=True)
        # The time of use lives beside the binary: the executed file itself is never touched.
        Path(f"{dst}.used").touch()
        used = sorted(store.glob("qemu-system-aarch64-*.used"), key=lambda p: p.stat().st_mtime, reverse=True)
        for old in used[BINARY_STORE_KEEP:]:
            old.with_suffix("").unlink(missing_ok=True)     # a running QEMU keeps its open inode
            old.unlink(missing_ok=True)
    return str(dst)


QMP_CONNECT_S = 300.0


def speed_limit() -> int:
    """Percent of real time the camera clock may reach (ZRUI_SPEED_LIMIT, 0 = unlimited, default 100)."""
    raw = os.environ.get("ZRUI_SPEED_LIMIT", "").strip()
    if raw.isdecimal() and int(raw) <= 10000:
        return int(raw)
    if raw:
        print(f"zrui: ZRUI_SPEED_LIMIT={raw!r} is not a percentage, using 100", file=sys.stderr, flush=True)
    return 100


def qmp_connect_limit() -> float:
    """Seconds a living QEMU gets to open QMP (ZRUI_QMP_CONNECT_S). An unusable value never stops a start."""
    raw = os.environ.get("ZRUI_QMP_CONNECT_S", "").strip()
    if not raw:
        return QMP_CONNECT_S
    try:
        value = float(raw)
        if math.isfinite(value) and value > 0:
            return value
    except ValueError:
        pass
    print(f"zrui: ZRUI_QMP_CONNECT_S={raw!r} is not a positive number of seconds, using {QMP_CONNECT_S:g}",
          file=sys.stderr, flush=True)
    return QMP_CONNECT_S


SERVER_BOOT_ID = os.urandom(12).hex()
CARD_WRITE_STALL_S = 180.0      # an ending QEMU still writes its card: give up without progress for this long


def unwritten_mark(card) -> Path:
    """This file exists while QEMU holds card data that is not in the image yet (nikon-zr-card-cache.h)."""
    return Path(f"{card}.unwritten")


def card_problem(state: dict) -> str:
    """Why the host disk does not take the card's data, "" when it does."""
    if state.get("error"):
        return (f"The disk with the card image failed: {os.strerror(state['error'])}. "
                f"{state.get('unwritten', 0) / 1e6:.1f} MB are only in memory and the camera sees a card error.")
    waits = max(state.get("writing_ms", 0), state.get("holding_ms", 0))
    if waits > 15000:
        return f"The disk with the card image has not answered for {waits // 1000} s."
    return ""


class CardWait:
    """How long an ending QEMU gets: `grace` seconds, and while it writes its card as long as that goes on.
    False only after CARD_WRITE_STALL_S without progress: SIGKILL loses the data that is still in RAM."""

    def __init__(self, card, grace: float) -> None:
        self.card, self.seen, self.end = card, None, time.monotonic() + grace

    def __call__(self) -> bool:
        if self.card and unwritten_mark(self.card).exists():
            try:
                now = Path(self.card).stat().st_mtime_ns
            except OSError:
                now = self.seen
            if now != self.seen:
                self.seen, self.end = now, time.monotonic() + CARD_WRITE_STALL_S
                if os.environ.get("ZRUI_APP_DRAIN"):
                    print("zrui: card drain progress", file=sys.stderr, flush=True)
        return time.monotonic() < self.end


def card_writer(card) -> int:
    """pid of a living QEMU that still has data for this card image, 0 when there is none."""
    try:
        pid = int(unwritten_mark(card).read_text())
        if pid <= 1:
            return 0
    except (OSError, ValueError):
        return 0
    command = subprocess.run(["ps", "-ww", "-p", str(pid), "-o", "command="], capture_output=True, text=True).stdout
    # A live swap changes the mounted image without updating argv.
    if re.search(r"(?:^|/)qemu-system-aarch64(?:-[a-f0-9]+)?\s", command) and re.search(
            r"\s(?:-M|-machine)\s+nikon-zr-lab(?:,|\s)", command):
        return pid
    return pid if str(card).replace(",", ",,") in command else 0


def end_child(proc: subprocess.Popen, card=None) -> bool:
    """Stop and reap our own QEMU child. poll() keeps the pid ours until it is reaped."""
    for send, limit in ((proc.terminate, 3.0), (proc.kill, 10.0)):
        if proc.poll() is not None:
            break
        send()
        wait = CardWait(card if send == proc.terminate else None, limit)
        while proc.poll() is None and wait():
            try:
                proc.wait(timeout=min(1.0, limit))
            except subprocess.TimeoutExpired:
                pass
    return proc.poll() is not None


def default_qemu_binary() -> str:
    # An explicit missing executable must fail at launch. Quietly picking
    # another build would invalidate every observation from the run.
    return os.environ.get("ZR_QEMU_BINARY") or str(SHARED_BIN)


def lens_af_enabled() -> bool:
    """Synthetic AF lens model (zr-lens-af): default on, ZRUI_LENS_AF=0 disables."""
    return os.environ.get("ZRUI_LENS_AF", "1") != "0"


def pdaf_enabled() -> bool:
    """PDAF / AF-stats model (zr-pdaf-model): default on, ZRUI_PDAF=0 disables."""
    return os.environ.get("ZRUI_PDAF", "1") != "0"

def decoder_log_enabled() -> bool:
    """Structured decoder event log (decoder_log.py): default off, ZRUI_DECODER_LOG=1 enables."""
    return os.environ.get("ZRUI_DECODER_LOG", "0") not in ("", "0")


# The graphics engine refused a command and stands still. QEMU, QMP and the video layer go on, but the
# camera UI no longer changes: this is a gap in the emulator, not a firmware fault.
GRAPHICS_STOP = re.compile(r"Z9_GRAPHICS_(?:SECONDARY_|DMA_)?REJECT\b.*")


def create_exfat_card(path: Path, size_mib: int = int(os.environ.get("ZRUI_CARD_MIB", "65536"))) -> Path:
    """Create a fresh sparse MBR + exFAT virtual CFexpress card image (macOS)."""
    path = path.resolve()
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp_card = path.with_suffix(".tmp.raw")
    part = path.with_suffix(".part.raw")
    for p in (tmp_card, part):
        try:
            p.unlink()
        except OSError:
            pass
    size = size_mib * 1024 * 1024
    offset = 1024 * 1024
    part_len = size - offset
    with part.open("wb") as f:
        f.truncate(part_len)
    node = None
    try:
        out = subprocess.run(
            ["hdiutil", "attach", "-nomount", "-imagekey", "diskimage-class=CRawDiskImage", str(part)],
            check=True, text=True, capture_output=True,
        ).stdout
        m = re.search(r"/dev/disk\d+", out)
        if not m:
            raise RuntimeError("hdiutil did not return a disk node")
        node = m.group(0)
        subprocess.run(
            ["/sbin/newfs_exfat", "-v", "WONDERLNTRN", "-c", "256", "/dev/r" + Path(node).name],
            check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
    finally:
        if node:
            r = subprocess.run(["hdiutil", "detach", node], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if r.returncode != 0:
                subprocess.run(["hdiutil", "detach", "-force", node], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    # Fix PartitionOffset (offset//512) and boot-region checksum in both boot copies
    with part.open("r+b") as f:
        for boot_start in (0, 12 * 512):
            f.seek(boot_start)
            region = bytearray(f.read(11 * 512))
            if region[3:11] != b"EXFAT   ":
                raise RuntimeError("exFAT header missing after newfs_exfat")
            struct.pack_into("<Q", region, 64, offset // 512)
            csum = 0
            for idx, val in enumerate(region):
                if idx not in (106, 107, 112):
                    csum = (((csum >> 1) | ((csum & 1) << 31)) + val) & 0xFFFFFFFF
            f.seek(boot_start)
            f.write(region)
            f.write(struct.pack("<I", csum) * 128)
    # Assemble sparse MBR + exFAT partition (copying only non-zero 1 MiB chunks)
    mbr = bytearray(512)
    struct.pack_into("<B3sB3sII", mbr, 446, 0, b"\x20\x21\x00", 7, b"\xfe\xff\xff", offset // 512, part_len // 512)
    mbr[510:] = b"\x55\xaa"
    with tmp_card.open("wb") as dst, part.open("rb") as src:
        if os.fstat(src.fileno()).st_size != part_len:
            raise ValueError("short partition image")
        dst.truncate(size)
        dst.seek(0)
        dst.write(mbr)
        pos = 0
        chunk_sz = 1024 * 1024
        zeros = bytes(chunk_sz)
        # Metadata lives in the first 32 MiB of a fresh exFAT volume
        end = min(part_len, 32 * 1024 * 1024)
        while pos < end:
            length = min(chunk_sz, end - pos)
            buf = src.read(length)
            if len(buf) != length:
                raise ValueError("short partition image")
            if buf != zeros[:length]:
                dst.seek(offset + pos)
                dst.write(buf)
            pos += len(buf)
    part.unlink(missing_ok=True)
    tmp_card.replace(path)
    return path


SOCKET_PATH_MAX = 103     # sun_path of macOS holds 104 bytes with the final NUL, Linux 108


def qmp_socket_path(run_dir: Path) -> Path:
    """Where QEMU puts its QMP socket: the run directory if the path fits. A path of 104 bytes can
    be bound and connected on macOS, but QEMU never sees the client and the start hangs.
    Network-backed runs may not support Unix sockets at all: ZRUI_SOCKET_ROOT. A private directory
    per run keeps the socket identity of the reaper unique."""
    root = os.environ.get("ZRUI_SOCKET_ROOT")
    path = run_dir / "qmp.sock"
    if not root and len(os.fsencode(path)) <= SOCKET_PATH_MAX:
        return path
    for place in [root] if root else [tempfile.gettempdir(), "/tmp"]:
        folder = Path(tempfile.mkdtemp(prefix="zrui-", dir=place))
        path = folder / "qmp.sock"
        if len(os.fsencode(path)) <= SOCKET_PATH_MAX:
            atexit.register(shutil.rmtree, folder, ignore_errors=True)
            return path
        folder.rmdir()
    raise RuntimeError(f"the QMP socket path is longer than {SOCKET_PATH_MAX} bytes: {path}. "
                       "Set ZRUI_SOCKET_ROOT to a short directory.")


class GenerationChanged(RuntimeError):
    """The operation names a previous instance or child."""


class LogBuffer:
    def __init__(self, maxlen: int = 4000):
        self.lock = threading.Lock()
        self.lines: collections.deque[tuple[int, str]] = collections.deque(maxlen=maxlen)
        self.seq = 0

    def append(self, line: str) -> None:
        with self.lock:
            self.seq += 1
            self.lines.append((self.seq, line))

    def since(self, after: int) -> tuple[int, list[str]]:
        with self.lock:
            out = [txt for n, txt in self.lines if n > after]
            return self.seq, out

    def clear(self) -> None:
        with self.lock:
            self.lines.clear()


class ZRNativeMachine:
    """Manages the free-running native Nikon ZR QEMU child process."""
    mcu_noise_inject = False
    power_switch = True

    def __init__(self, binary: str, runs_root: Path, *, english: bool = True,
                 lens_attached: bool = True, card_path: Path | None = None,
                 card_inserted: bool = True):
        self.binary = binary
        self.runs_root = runs_root
        self.url: str | None = None
        self.boot_mode = "video"
        self.boot_preset: str | None = None
        # VIDEO boots straight into VIDEO (selector already on VIDEO at power-on,
        # zr-boot-video). ZRUI_DIRECT_VIDEO=0 or empty: old start, PHOTO boot and
        # a selector flip ~30 s later.
        self.direct_video = os.environ.get("ZRUI_DIRECT_VIDEO", "1") not in ("", "0")
        self.ai = AIControl(self)
        self.sd_fault = sd_fault.SdFault(self)
        self.wifi_sim = wifi_sim.WifiSim(self)
        self._links = ("", {})   # run id and the simulated connections made in that run
        self.ltc_sim = ltc_sim.LtcSim(self)
        self.preset_status: dict = {}
        self.card_state: dict = {}
        self.composed_frames = 0      # every LCD frame the model composed (frame_seq: only changed ones)
        self.composed_times: collections.deque[tuple[float, int]] = collections.deque(maxlen=60)
        self.persist_settings = True
        self.snapshot: dict = {}      # {} unless ZRUI_SNAPSHOT=1
        self.inputs = 0               # POST requests since the start: a touched machine is not the ready state
        self.c200 = False
        self.nor_log = runs_root / "nor-settings.log"
        if os.environ.get("ZRUI_FRESH"):
            # factory-fresh camera settings (no replay of earlier menu changes)
            self.nor_log.unlink(missing_ok=True)
        seed = os.environ.get("ZRUI_NOR_SEED")
        if seed:
            # start from a NOR log saved by /api/settings/save (e.g. R3D + zoom rocker = ISO);
            # replaces whatever is in the runs dir, ZRUI_FRESH or not
            if not Path(seed).is_file():
                raise FileNotFoundError(f"ZRUI_NOR_SEED: no such file {seed}")
            runs_root.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(seed, self.nor_log)
        self._nor_changed = threading.Event()
        self._transition_lock = threading.RLock()
        self.media_generation = 0
        self._startup_errors = []
        self._unreaped = None
        self._closing = False
        self.save_status: dict = {}
        self._save_thread: threading.Thread | None = None
        self._going_off: threading.Thread | None = None
        self.english = english
        self.lens_attached = lens_attached
        self._lens_lock = threading.Lock()
        # Emulated battery charge (%) and synthetic microphone signal (board zr-battery / zr-audio-sim)
        self._battery_suffix = ""
        self.battery_pct: int = int(os.environ.get("ZRUI_BATTERY", "87"))
        # What the camera's own temperature sensors measure (board zr-temperature)
        self.temperatures: dict[str, float] = dict(TEMPERATURES)
        self.p2_periph = P2PeripheralController()
        self.p2_periph.hdmi_enabled = os.environ.get("ZRUI_HDMI_MODEL", "0") not in ("", "0")
        self.p2_periph.usb_enabled = os.environ.get("ZRUI_USB_MODEL", "0") not in ("", "0")
        self.p2_periph.power_enabled = os.environ.get("ZRUI_POWER_MODEL", "0") not in ("", "0")
        # shift 8: 24-bit samples left-justified in the 32-bit I2S words (what the DSP
        # "PCM 32->24" job packs: the top 3 bytes); shift 0 put them 48 dB too low in R3D
        # Still scene (P5.5, board zr-still-scene): quiet room -> constant audio meter
        # (segment-held level registers, steady tone), so the LV is not redrawn by the meter.
        self.still_scene: bool = os.environ.get("ZRUI_STILL_SCENE", "0") not in ("", "0")
        self._scene_lock = threading.Lock()
        self._active_scene = ""
        self.scene_max_frames = 16
        self._pending_mountains = False
        self.scene: str = os.environ.get("ZRUI_SCENE", "mountains")
        self.scene_mode: str = os.environ.get("ZRUI_SCENE_MODE", "native")
        self.faces: str = os.environ.get("ZRUI_FACES", "off")
        self.audio_sim: str = os.environ.get(
            "ZRUI_AUDIO", self.STILL_AUDIO if self.still_scene else "speech:-12:0:8")
        cards = runs_root
        self.card_path = card_path or (cards / "cfexpress-card.raw")
        self.card_inserted = card_inserted
        # Optional microSD (slot 2): ZRUI_SD_CARD=1 attaches an exFAT image to the SDHCI model
        # (machine zr-sd-card=on) instead of the empty-slot card-detect fixture.
        self.sd_inserted = os.environ.get("ZRUI_SD_CARD", "0") not in ("", "0")
        self.sd_path = Path(os.environ.get("ZRUI_SD_CARD_PATH") or (cards / "microsd-card.raw"))
        # sleep=off: when every vCPU idles, QEMU warps virtual time straight to
        # the next timer deadline instead of sleeping in real time. The ZR
        # firmware spends most UI transitions idle-waiting on its own timers,
        # so this cuts boot (~24s -> ~8s) and first MENU (~5s -> ~1.4s).
        self.icount = "shift=0,sleep=off"
        self.runs_root.mkdir(parents=True, exist_ok=True)
        self.lock = threading.Lock()
        self.last_activity = time.time()  # see idle_watchdog()

        self.state = "off"  # off | starting | running | paused | stopped
        self.detail = ""
        self.proc: subprocess.Popen | None = None
        self.qmp: QMPClient | None = None
        self._telemetry = {}
        self._telemetry_lock = threading.Lock()
        self.ai_clock = None
        self.boot_id = SERVER_BOOT_ID
        self.run_id = ""
        self.run_dir: Path | None = None
        self.cmdline: list[str] = []
        self.identity: dict = {}
        self.timing: dict = {}                    # requested and read back clocks of this run
        self._identity_lock = threading.Lock()
        self._identity_report: tuple | None = None      # (child, report), written again after the readback
        self.scan_watch: scan_watch.ScanWatch | None = None
        self.diag_capture = scan_watch.DiagCapture()
        self.http_skipped = 0                     # changed pictures that /api/frame readers jumped over
        self.server_serialized_frames = 0         # changed frames serialized/published by server this run
        self.server_sent_frames = 0               # frames successfully written to /api/frame clients this run
        self.started_at = 0.0
        self.inspector = FrameInspectorRing(capacity=32)

        self.stderr_log = LogBuffer()
        self.serial_log = LogBuffer()

        # Live scanout frame state
        self.frame_cond = threading.Condition()
        self.frame_history = FrameHistory()
        self.frame_seq = 0
        self.frame_w = 1280
        self.frame_h = 800
        self.frame_rgb = b""
        self.frame_times: collections.deque[float] = collections.deque(maxlen=30)
        self.fps = 0.0

        # Cached QOM telemetry
        self.mcu_state: dict = {}
        self.scanout_state: dict = {}
        self.lens_state: dict = {}
        self.touch_state: dict = {}
        self.wave5_state: dict = {}
        self.raw_pipeline_state: dict = {}
        self.timer_state: dict = {}
        self.rec_health = RecHealthTracker()
        self.rec_state = ""
        self.rec_phase = "unknown"
        self.preview_health = "unknown"
        self.rec_fault = ""
        self.input_ready = False
        self.rec_stop_allowed = False
        self.rec_words: dict = {}
        self.preview_fps: float | None = None
        self.speed_percent: float | None = None   # camera clock against the host clock
        self.speed_limit = 0                      # what QEMU holds now, 0 = unlimited
        self._live_seen = False

        # Active held buttons & persistent Photo/Video selector (real ZR HW: 0=photo, 1=video)
        self.held_keys: set[str] = set()
        # Key states go to the guest in order from one worker; see _key_worker.
        self._key_cv = threading.Condition()
        self._key_queue: collections.deque[tuple[frozenset[str], float | None]] = collections.deque()
        self._key_sent: frozenset[str] = frozenset()
        self._key_changed: dict[str, int | None] = {}   # key -> guest ns of its last change
        self._key_thread: threading.Thread | None = None
        self.key_reports_sent = 0
        self._key_active = False
        self._key_error = ""
        self.selector57: int = 0
        # Zoom rocker, MCU key body[0x12]: 0 released, 1..8 W (1 = full, speed -8 .. 8 = -1),
        # 9..16 T (9 = light, speed +1 .. 16 = +8). Held like the selector; the firmware
        # only reacts to changes of the byte.
        self.zoom_lever: int = 0
        self.firmware_fault = ""
        self.card_notice = ""           # card data that never reached the image
        self.encoder_fault = ""
        self.graphics_fault = ""
        self.recovery_lens = False
        self.lens_af_active: bool = False
        self.focus_state: dict = {}
        self._lever_timer: threading.Timer | None = None
        # Fingers now down and the controller's report count at the last change, see set_touch.
        self._touch_lock = threading.Lock()
        self._touch_owner = threading.local()
        self._touch_token = None
        self._touch_down = False
        self._touch_mark: int | None = None
        self._touch_since = 0
        self._stop_evt = threading.Event()
        self._threads: list[threading.Thread] = []

    def _build_argv(self, run_dir: Path, *, binary: str | None = None) -> tuple[list[str], Path, Path, Path]:
        if not RUN_RECORD.is_file():
            raise FileNotFoundError(f"Missing {RUN_RECORD}. See docs/firmware-files.md")
        argv = startup_inputs.command(RUN_RECORD)
        argv[0] = binary or self.binary
        caps = startup_inputs.capabilities(argv[0])
        firmware = boot_firmware()
        if firmware:
            argv[argv.index("-kernel") + 1] = firmware
        try:        # fixed guest addresses are only valid on this MAIN
            self.c200 = Path(argv[argv.index("-kernel") + 1]).stat().st_size == C200_MAIN_SIZE
        except (OSError, ValueError):
            self.c200 = False
        qmp_sock = qmp_socket_path(run_dir)
        serial_file = run_dir / "serial.log"
        scanout_ppm = run_dir / "scanout.ppm"
        self.card_notice = ""
        self._check_card_loss()
        self.card_state = {}
        unwritten_mark(self.card_path).unlink(missing_ok=True)
        if self.card_inserted and not self.card_path.is_file():
            create_exfat_card(self.card_path)
            files = [Path(x) for x in os.environ.get("ZRUI_CARD_FILES", "").split(";") if x]
            if files:
                add_card_root_files(self.card_path, files)
        if self.sd_inserted and not self.sd_path.is_file():
            create_exfat_card(self.sd_path, int(os.environ.get("ZRUI_SD_CARD_MIB", "65536")))
            files = [Path(x) for x in os.environ.get("ZRUI_SD_CARD_FILES", "").split(";") if x]
            if files:
                add_card_root_files(self.sd_path, files)
        extra = (
            ",zr-serial-autoclock-model=on,zr-mcu-peer-model=on,"
            "zr-sensor-selfdrive-model=on,zr-lens-model=on,"
            f"zr-lens-attached={'on' if self.lens_attached else 'off'},"
            "zr-touch-model=on,zr-nonstop-unknown=on,"
            "serial5-audio-config-model=on,serial5-audio-idle-drain-model=on"
        )
        # Framing of the per-camera live view NOR section the lab does not have; without it the first
        # LV start waits out a 3 s firmware timeout and starts with every FRONTEND header taken.
        if os.environ.get("ZRUI_NOR_LV_SECTION", "1") != "0":
            extra += ",zr-nor-lv-section-model=on"
        # AF lens model (focus motor, distance scale, focus ring) and PDAF model are on by
        # default; ZRUI_LENS_AF=0 / ZRUI_PDAF=0 turn them off.
        self.lens_af_active = lens_af_enabled() and not self.recovery_lens
        self.focus_state = {}
        if self.lens_af_active:
            extra += ",zr-lens-af=on"
        if pdaf_enabled() and not self.recovery_lens:
            extra += ",zr-pdaf-model=on"
        if self.english:
            extra += ",zr-ui-english-model=on"
        self.no_standby_model_active = False
        if (
            not os.environ.get("ZRUI_KEEP_STANDBY")
            and os.environ.get("ZRUI_NO_STANDBY_MODEL", "1") != "0"
            and b"zr-no-standby-model" in caps
        ):
            extra += ",zr-no-standby-model=on"
            self.no_standby_model_active = True
        if self.boot_mode == "video" and self.direct_video:
            extra += ",zr-boot-video=on"
        # P8: RAW pipeline keeps pace with the source clock (every sensor event gets its
        # output), so the R3D frontend header pool (20) no longer fills. ZRUI_PROMPT_RETRY=0: off.
        if os.environ.get("ZRUI_PROMPT_RETRY", "1") != "0":
            extra += ",raw-pipeline-prompt-retry-model=on"
        # P11/photo2: PHOTO still capture completions (DSPS0 opcode 6 ...,
        # PHOTO-only IMPRSZ stop-ack for LV return on 2nd+ shots) and
        # 1540 lossless14 NEF encoding for RAW+JPEG. ZRUI_PHOTO_CAPTURE=0: off.
        if os.environ.get("ZRUI_PHOTO_CAPTURE", "1") != "0":
            extra += ",zr-photo-capture-model=on,engine1540-lossless14-model=on"
            if os.environ.get("ZRUI_PHOTO_DELAY_MS"):
                extra += f",zr-photo-capture-delay-ms={os.environ['ZRUI_PHOTO_DELAY_MS']}"
        # P10: movie (H.265/UHD) frames also complete the companion LV source stream (1518 #2);
        # without it the frame graph never releases FRONTEND headers and LV stops after 20 frames.
        # ZRUI_COMPANION_STREAM=0: off.
        if os.environ.get("ZRUI_COMPANION_STREAM", "1") != "0":
            extra += ",video-companion-stream-model=on"
        # P10b: hold the sensor source clock while the host-thread HEVC/AVC encoder is busy, so
        # the firmware muxer backlog does not overflow ("Recording interrupted", 5.4K H.265).
        # ZRUI_ENCODER_BACKPRESSURE=0: off.
        if os.environ.get("ZRUI_ENCODER_BACKPRESSURE", "1") != "0":
            extra += ",encoder-source-backpressure-model=on"
        # One source cycle per delivered frame: without it the primary movie route loses inputs
        # and each lost one keeps a frontend header (pool of 20) until live view restarts; a REC
        # start then meets an empty pool. ZRUI_SOURCE_PACING=0: off (A/B). Older binaries lack it.
        if (os.environ.get("ZRUI_SOURCE_PACING", "1") != "0"
                and b"raw-source-pacing-model" in caps):
            extra += ",raw-source-pacing-model=on"
        # A busy host disk must not look like a slow CFexpress card: guest time waits for
        # the host write (qemu/nikon-zr-card-time.h). ZRUI_CARD_GUEST_TIME=0: off (A/B).
        # An older binary without the property keeps running without it.
        if (self.card_inserted and os.environ.get("ZRUI_CARD_GUEST_TIME", "1") != "0"
                and b"zr-card-guest-time" in caps):
            extra += ",zr-card-guest-time=on"
        # P12: audio capture (serial5 PCM) follows produced video frames x the encoder
        # frame period, so a slower-than-real-time emulator does not overflow the
        # firmware's audio buffer ("Recording interrupted" after ~6 s of A/V skew).
        if os.environ.get("ZRUI_PCM_SOURCE_CLOCK", "1") != "0":
            extra += ",serial5-pcm-source-clock=on"
        # P13: the lab sensor clock follows the movie encoder frame period (Wave5 VUI), so
        # the MP4 proxy gets its last frame + EOS within the firmware's 100 ms stop wait
        # (no MOVCS_E crash in the next REC, MP4 = R3D). ZRUI_EVENT_PERIOD_FROM_ENCODER=0: off.
        if os.environ.get("ZRUI_EVENT_PERIOD_FROM_ENCODER", "1") != "0":
            extra += ",event-period-from-encoder=on"
        # By default the model holds the guest clock while a picture is encoded.
        # Keep explicit on/off usable for A/B diagnostics.
        sync = timing_profile.resolve(os.environ)["wave5_sync"]
        if sync:
            extra += f",wave5-sync-completion={sync}"
        if os.environ.get("ZRUI_MACHINE_EXTRA"):
            extra += "," + os.environ["ZRUI_MACHINE_EXTRA"].lstrip(",")
        # Audio capture blocks for VIDEO (rates of the R3D harness profile), filled by the audio simulator
        extra += ",serial5-pcm-selfdrive=0:48000/1:96000"
        extra += f",zr-audio-sim={self.audio_sim.replace(':', '/')}"
        extra += ",zr-audio-meter=on"   # simulator peak -> serial5 RX registers -> LV/OSD audio meter
        extra += f",zr-battery={self.battery_pct}{self._battery_suffix}"
        extra += f",zr-temperature={self._temperature_value()}"
        extra += self.p2_periph.machine_extra_flags()
        if self.still_scene:
            extra += ",zr-still-scene=on"
        if os.environ.get("ZRUI_DISPLAY_LAYERS", "0") == "1":
            extra += ",zr-display-layers-model=on"
        if os.environ.get("ZRUI_EXTENDED_SHUTTER", "0") == "1":
            extra += ",zr-extended-shutter-model=on"
        # On the synthetic AF lens, starting both models on a file-backed
        # scene can leave the native selector stuck after the next MENU.
        # Start on the built-in fixture and switch only after the video preset.
        with self._scene_lock:
            self._active_scene = ""
            self._pending_mountains = (
                self.scene == "mountains" and self.boot_mode == "video"
                and not self.direct_video and self.lens_af_active and pdaf_enabled()
                and os.environ.get("ZRUI_LATE_MOUNTAINS", "1") == "1"
            )
            if self.scene and self.scene != "fixture" and not self._pending_mountains:
                from scene_loader import resolve_scene_spec
                resolved_scene = resolve_scene_spec(self.scene, self.runs_root / "scene-cache",
                                                    mode=self.scene_mode, max_frames=self.scene_max_frames)
                self._active_scene = resolved_scene
                # -machine uses doubled commas for literals (solid:R,G,B and file names).
                # Runtime QOM updates receive the original string.
                extra += ",zr-scene=" + str(resolved_scene).replace(",", ",,")
        if self.faces and self.faces != "off":
            extra += ",zr-faces=" + self.faces.replace(",", ",,")
        # Functional LV statistics for AE (P9): 150d layout 0x13 of the video LV, every
        # frame, scaled by the sensor shutter (SHR) and the P3 gain. ZRUI_LV_AE=0 = off.
        if os.environ.get("ZRUI_LV_AE", "1") != "0":
            extra += ",zr-lv-ae-model=on"
            # R, G, B zone means of the sensor signal, before white balance (150d lanes
            # 0x410/0x510/0x610). Feeds auto WB and the RAW clip lights. ZRUI_RGB_ZONES=0 = off.
            if (os.environ.get("ZRUI_RGB_ZONES", "1") != "0" and b"zr-rgb-zone-model" in caps):
                extra += ",zr-rgb-zone-model=on"
        # Functional audio DSP (core1b) mailbox peer: needed for REC with the microphone on
        # (PCM 32->24 for R3D/NEV, AAC frames for the MP4 proxy). ZRUI_AUDIO_DSP=0 turns it off.
        if os.environ.get("ZRUI_AUDIO_DSP", "1") != "0":
            extra += ",zr-audio-dsp-model=on"
        # zr-audio-dsp-handshake=on: ready word only; without a functional audio DSP the REC start then hangs
        if os.environ.get("ZRUI_AUDIO_DSP_HANDSHAKE"):
            extra += ",zr-audio-dsp-handshake=on"
        out = []
        i = 0
        drop2 = {"-qtest", "-qtest-log", "-gdb", "-trace"}
        while i < len(argv):
            a = argv[i]
            if a == "-S":
                i += 1
                continue
            if a in drop2:
                i += 2
                continue
            if a == "-drive" and i + 1 < len(argv):
                if self.card_inserted:
                    out += ["-drive", self.card_drive(caps)]
                i += 2
                continue
            if a == "-device" and i + 1 < len(argv) and argv[i + 1].startswith("nvme,"):
                if self.card_inserted:
                    out += ["-device", argv[i + 1]]
                i += 2
                continue
            if a == "-serial":
                out += ["-serial", f"file:{serial_file}"]
                i += 2
                continue
            if a == "-qmp":
                out += ["-qmp", f"unix:{qmp_sock},server=on,wait=off"]
                i += 2
                continue
            if a == "-M" and i + 1 < len(argv):
                m_props = argv[i + 1]
                if not self.card_inserted:
                    # The recorded CFexpress controller requires a live port 2.
                    # Keep the empty PCIe fixture, drop the controller and its
                    # dependent DMA and interrupt inputs with the NVMe drive.
                    cf_props = {"pcie-link-diagnostic-mask", "pcie-dbi-model",
                                "pcie-ram-dma-input", "pcie-image-ram-dma-input",
                                "pcie-intx-model"}
                    m_props = ",".join(opt for opt in m_props.split(",")
                                       if opt.partition("=")[0] not in cf_props)
                if self.sd_inserted:
                    m_props = m_props.replace(",zr-sd-empty-fixture=on", "") + ",zr-sd-card=on,zr-sd-drive=zrsd"
                    m_props += sd_fault.machine_option()
                    out += ["-drive", f"file={self.sd_path},if=none,id=zrsd,format=raw"]
                extra += wifi_sim.machine_option()
                extra += ltc_sim.machine_option()
                out += ["-M", m_props + extra]
                i += 2
                continue
            if a == "-icount" and i + 1 < len(argv):
                if os.environ.get("ZRUI_MTTCG", "0") == "1":
                    out += ["-accel", "tcg,thread=multi"]
                else:
                    out += ["-icount", os.environ.get("ZRUI_ICOUNT", self.icount)]
                i += 2
                continue
            out.append(a)
            i += 1
        if os.environ.get("ZRUI_EXTRA_ARGS"):
            import shlex
            # e.g. a trace -plugin for debugging; {run_dir} expands to this boot's run directory,
            # so plugins that refuse an existing out file (fopen "wx") survive a restart
            out += [x.replace("{run_dir}", str(run_dir)) for x in shlex.split(os.environ["ZRUI_EXTRA_ARGS"])]
        return out, qmp_sock, serial_file, scanout_ppm

    def _check_card_loss(self) -> None:
        """After QEMU has ended: tell the user when card data was still in its RAM."""
        gone = not self.card_path.exists() and self.card_state.get("unwritten", 0) > 0
        if (gone or unwritten_mark(self.card_path).exists()) and not self.card_notice:
            self.card_notice = ("The emulator ended before all card data was in the card image. The last clip "
                                "may be damaged. Format the card if the camera reports a card error.")
            print(f"zrui: {self.card_notice} ({self.card_path})", file=sys.stderr, flush=True)

    def _await_card(self) -> bool:
        """A QEMU of an earlier server may still write this card (its window was closed). False: stopped meanwhile."""
        if not card_writer(self.card_path):
            return True
        with self.lock:
            if self.proc and self.proc.poll() is None:
                return True
            self._stop_evt.clear()
            self.state, self.started_at = "starting", time.monotonic()
            self.detail = "The previous run still writes the card image."
        wait = CardWait(self.card_path, CARD_WRITE_STALL_S)
        while pid := card_writer(self.card_path):
            if self._stop_evt.wait(0.5):
                return False
            if not wait():
                raise RuntimeError(f"an earlier QEMU (pid {pid}) still holds data for the card image and "
                                   f"has not written any for {CARD_WRITE_STALL_S:.0f} s")
        return True

    def start(self, *, recovery_lens: bool = False) -> None:
        with self._transition_lock:
            self._start_locked(recovery_lens)

    def _start_locked(self, recovery_lens: bool) -> None:
        if self._closing:
            raise RuntimeError("the server is shutting down")
        if self._unreaped is not None and self._unreaped.poll() is None:
            raise RuntimeError(f"previous QEMU (pid {self._unreaped.pid}) has not exited")
        self._unreaped = None
        try:
            if not self._await_card() or self._closing:
                return
            self._start_child(recovery_lens)
        except BaseException as e:
            with self.lock:
                if not (self.proc and self.proc.poll() is None):    # "starting" would never end
                    self.state, self.detail = "stopped", f"QEMU was not started: {e}"
            raise

    def _start_child(self, recovery_lens: bool) -> None:
        with self.lock:
            if self.proc and self.proc.poll() is None:
                return
            self.state, self.started_at = "starting", time.monotonic()
            self.firmware_fault = ""
            self.encoder_fault = ""
            self.graphics_fault = ""
            self.mcu_noise_inject = False
            self.recovery_lens = recovery_lens
            self.preset_status = {}
            self._stop_evt.clear()
            self.stderr_log.clear()
            self.serial_log.clear()
            self._reset_keys()
            self._touch_token = None
            self._touch_down, self._touch_mark = False, None
            self.identity = {}
            self.timing, self._identity_report = {}, None
            self.power_switch = True
            self.selector57 = 1 if self.boot_mode == "video" and self.direct_video else 0
            with self._telemetry_lock:
                self.mcu_state, self.scanout_state, self.lens_state = {}, {}, {}
                self.touch_state, self.wave5_state, self.focus_state = {}, {}, {}
                self.raw_pipeline_state, self.timer_state = {}, {}
                self.rec_health.reset()
                self.rec_state = ""
                self.rec_phase = "unknown"
                self.preview_health = "unknown"
                self.rec_fault = ""
                self.input_ready = False
                self.rec_stop_allowed = False
                self.rec_words = {}
                self.preview_fps = None
                self.speed_percent, self.speed_limit = None, 0
                self._live_seen = False
                self._telemetry = {}
                self._startup_errors = []
                self.ai_clock = None
            self.detail = ""
            stamp = datetime.datetime.now().strftime("zr-%Y%m%d-%H%M%S")
            run_dir = self.runs_root / stamp
            suffix = 0
            while True:
                try:
                    run_dir.mkdir(parents=True)
                    break
                except FileExistsError:
                    # Never consume a previous run's PPM on a fast restart.
                    suffix += 1
                    run_dir = self.runs_root / f"{stamp}-{suffix}"
            self._begin_scanout(run_dir)
            (self.run_dir / "screenshots").mkdir(exist_ok=True)

            # Select all options from the same executable we will actually launch.
            binary = private_binary_copy(self.binary, self.runs_root)
            argv, qmp_sock, serial_file, scanout_ppm = self._build_argv(self.run_dir, binary=binary)
            self.cmdline = argv
            env = dict(os.environ, ZR_SCANOUT_LIVE=str(scanout_ppm))
            timing = timing_profile.resolve(os.environ)
            env.update(timing.pop("env"))
            if os.environ.get("ZRUI_WAVE5_HW", "0") == "1":
                env["ZR_WAVE5_HW"] = "1"
            if os.environ.get("ZRUI_WAVE5_THREADS"):
                env["ZR_WAVE5_THREADS"] = os.environ["ZRUI_WAVE5_THREADS"]
            if os.environ.get("ZRUI_MTTCG", "0") == "1":
                env["ZR_ALLOW_MTTCG"] = "1"
            if self.persist_settings:
                # Camera settings survive restarts: every NOR erase/program the
                # firmware makes is appended here and replayed at the next boot.
                env["WL_ZR_NOR_PERSIST"] = str(self.nor_log)
            if not os.environ.get("ZRUI_VERBOSE_LOG"):
                env["ZR_LOG"] = "quiet"  # drop the ~3000 lines/s Z9_ trace; faults stay
            # Free Run and Current time need the MCU's periodic RTC status.
            # QEMU tests getenv() for presence, so "0" must be removed.
            if env.get("ZR_RTC_TICK", "1") == "1":
                env["ZR_RTC_TICK"] = "1"
            else:
                env.pop("ZR_RTC_TICK", None)
            if os.environ.get("ZR_MCU_VERBOSE"):
                env["ZR_MCU_VERBOSE"] = os.environ["ZR_MCU_VERBOSE"]
            decoder_trace = decoder_log_enabled()
            if decoder_trace:
                env["ZR_WAVE5_TRACE"] = "1"
            timing.pop("wave5_sync")
            timing["requested"] = timing_profile.requested(timing, argv, env, identity.machine_flags(argv))
            timing["state"] = "requested"       # until QEMU has confirmed it, see _verify_timing
            self._publish_timing(timing)
            self.inputs = 0
            plan = self._snapshot_plan(argv, env, qmp_sock)     # before the names of this run's channels
            shm = self._scanout_channel()
            if shm:       # a binary that does not know it writes ZR_SCANOUT_LIVE
                env["ZR_SCANOUT_SHM"] = shm.env
            try:
                self.proc = subprocess.Popen(
                    argv,
                    env=env,
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    bufsize=1,
                    text=True,
                    errors="replace",
                    pass_fds=shm.child_fds if shm else (),
                )
            except BaseException:
                if shm:
                    shm.close()
                raise
            if shm:
                shm.started()
            self.qmp = QMPClient(qmp_sock)
            reap_with_parent(self.proc, str(qmp_sock), self.card_path, self.runs_root)

            t_err = threading.Thread(target=self._pump_stderr,
                                     args=(self.proc, self.run_dir, self.qmp if decoder_trace else None), daemon=True)
            t_ser = threading.Thread(target=self._tail_serial, args=(serial_file, self.proc), daemon=True)
            t_frm = threading.Thread(target=self._watch_scanout, args=(scanout_ppm, shm), daemon=True)
            t_qmp = threading.Thread(target=self._snapshot_lifecycle, args=(self.proc, self.qmp, plan, recovery_lens),
                                     daemon=True)
            self._threads = [t_err, t_ser, t_frm, t_qmp]
            self._pump = t_err
            # P11: PHOTO boots also get no-standby (the 1 min standby/power-save
            # cycle leaves the shooting state machine in 0xa/0xb, where a shutter
            # press crashes CAPSVC). ZRUI_PHOTO_NO_STANDBY=0: old behaviour.
            if self._boot_recipe():
                self._threads.append(threading.Thread(target=self._run_boot_preset,
                                                      args=(self.proc,), daemon=True))
            self._threads.append(threading.Thread(target=self._record_identity,
                                                  args=(self.proc, argv, env, self.run_dir), daemon=True))
            for t in self._threads:
                t.start()

    # ---- ready-state snapshot (ZRUI_SNAPSHOT=1, docs/snapshot.md) ----------

    def _boot_recipe(self) -> bool:
        """True when the server itself operates the camera after the boot."""
        return bool(self.boot_preset or (self.boot_mode == "video" and not self.direct_video) or
                    (self.boot_mode == "photo" and os.environ.get("ZRUI_PHOTO_NO_STANDBY", "1") != "0"))

    def _snapshot_plan(self, argv: list[str], env: dict, qmp_sock: Path) -> dict | None:
        """Restore arguments when an equal machine was saved, else what a later save needs.
        A problem here costs the snapshot, never the start."""
        self.snapshot = {}
        if not snapshot.enabled():
            return None
        try:
            if self.sd_inserted:
                raise snapshot.Refused("microSD and Bluetooth state is not part of a snapshot")
            if identity.machine_flags(argv).get("zr-scene", "").startswith("seq:"):
                raise snapshot.Refused("image sequence state is not part of a snapshot")
            if self._boot_recipe():
                raise snapshot.Refused("a boot preset operates the camera, the command line does not show it")
            card = self.card_path if self.card_inserted else None
            if card and (card.is_symlink() or not card.is_file()):
                raise snapshot.Refused("the card is not a plain image file")
            nor = self.nor_log if self.persist_settings else None
            t0 = time.monotonic()
            places = {str(self.run_dir): "run", str(qmp_sock.parent): "run"}
            places.update({str(card): "card"} if card else {})
            places.update({str(nor): "nor"} if nor else {})
            parts = snapshot.boot_parts(argv, env, places)
            parts["server"] = {**{k: getattr(self, k) for k in snapshot.SERVER},
                               **{k: v for k, v in sorted(os.environ.items()) if snapshot.server_option(k)}}
            boot = snapshot.digest(parts)
            store = snapshot.Store(Path(os.environ.get("ZRUI_SNAPSHOT_STORE") or self.runs_root / "snapshots"))
            plan = {"store": store, "parts": parts, "card": card, "nor": nor, "start": None,
                    "nor_hash": snapshot.nor_hash(nor)}
            plan["found"] = store.restore(boot, card, nor, plan["nor_hash"])
            if plan["found"]:
                ran = json.loads((plan["found"] / "meta.json").read_text()).get("ran_s", 0)
                argv += snapshot.restore_args(plan["found"])
                self.snapshot = {"state": "restored", "name": plan["found"].name, "ran_s": ran}
            else:
                if card:
                    plan["start"] = self.run_dir / "card-at-start.raw"
                    snapshot.clone(card, plan["start"])
                self.snapshot = {"state": "waiting for the ready state"}
            self.snapshot["prepare_s"] = round(time.monotonic() - t0, 2)
            return plan
        except (OSError, ValueError, snapshot.Refused) as e:
            self.snapshot = {"state": "off", "detail": str(e)}
            return None

    def _snapshot_lifecycle(self, proc, qmp, plan: dict | None, recovery_lens: bool) -> None:
        if plan:
            work = self._snapshot_continue if plan["found"] else self._snapshot_save
            threading.Thread(target=work, args=(proc, qmp, plan), daemon=True).start()
        self._qmp_lifecycle(proc, qmp)
        if not (plan and plan["found"]):
            return
        with self._transition_lock:
            if (self.proc is not proc or self.state != "stopped" or self.composed_frames
                    or self._stop_evt.is_set()):
                return
            # QEMU could not take the saved state. The state is of no use, the user wants a camera.
            detail = f"snapshot {plan['found'].name} not restored, cold start: {self.detail}"
            print(f"zrui: {detail}", file=sys.stderr, flush=True)
            plan["store"].drop(plan["found"])
            self.start(recovery_lens=recovery_lens)
            self.snapshot["detail"] = detail

    def _snapshot_continue(self, proc, qmp, plan: dict) -> None:
        """The saved machine was stopped, so the restored one is stopped too."""
        while self.proc is proc and self.state == "starting":
            time.sleep(0.02)
        try:
            if self.proc is proc and self.state == "running":
                # The counters of the saved machine, before it goes on.
                watch, end = getattr(self, "scan_watch", None), time.monotonic() + 5
                while (watch and isinstance(qmp, QMPClient) and watch.baseline is None and watch.props != ()
                       and not watch.failed_polls and self.proc is proc and time.monotonic() < end):
                    self._poll_scans(qmp)
                    time.sleep(0 if watch.baseline else 0.05)
                qmp.cmd("cont")
        except Exception as e:  # noqa: BLE001 - reported in status
            with self.lock:
                if self.proc is proc:
                    self.snapshot = dict(self.snapshot, detail=f"the restored machine did not continue: {e}")

    def _snapshot_ready(self) -> bool:
        s = self.scanout_state
        return (self.state == "running" and self.rec_state == "ready" and not self.firmware_fault
                and self.preset_status.get("state", "done") == "done"
                and (self.boot_mode != "video" or (s.get("last_frame_has_video") and s.get("video_frames", 0) >= 30))
                and time.monotonic() - self.started_at >= float(os.environ.get("ZRUI_SNAPSHOT_AFTER_S", "30")))

    def _snapshot_save(self, proc, qmp, plan: dict) -> None:
        try:
            while self.proc is proc and proc.poll() is None and not self.inputs and not self._snapshot_ready():
                time.sleep(0.25)
            if self.proc is not proc or proc.poll() is not None:
                return
            if self.inputs:
                raise snapshot.Refused("the camera was used before the ready state was saved")
            with self.lock:
                if self.proc is not proc:
                    return
                self.snapshot = {"state": "saving"}
            path = plan["store"].save(qmp, plan["parts"], plan["card"], plan["nor"],
                                      plan["start"], plan["nor_hash"], lambda: self.proc is proc and proc.poll() is None,
                                      ran_s=time.monotonic() - self.started_at)
            if self.inputs or self.proc is not proc:
                plan["store"].drop(path)
                raise snapshot.Refused("the camera was used or restarted during the save")
            result = {"state": "saved", "name": path.name,
                      **{k: v for k, v in json.loads((path / "meta.json").read_text()).items()
                         if k in ("paused_s", "written_s", "ram_bytes")}}
        except Exception as e:  # noqa: BLE001 - reported in status, the run goes on
            result = {"state": "not saved", "detail": str(e)}
        finally:
            if plan["start"]:
                plan["start"].unlink(missing_ok=True)
        with self.lock:
            if self.proc is proc:
                self.snapshot = result

    def _record_identity(self, proc, argv: list[str], env: dict, run_dir: Path) -> None:
        """Store what this run really executes. A failure here is reported, never fatal."""
        try:
            time.sleep(0.5)       # let the child finish exec and map its libraries
            report = identity.collect(pid=proc.pid, argv=argv, env=env, source_binary=self.binary,
                                      card=self.card_path, card_inserted=self.card_inserted,
                                      sd=self.sd_path, sd_inserted=self.sd_inserted)
        except Exception as e:  # noqa: BLE001
            report = {"schema": 1, "status": "unproven", "mismatch": [], "unproven": [f"identity check failed: {e!r}"]}
        with self._identity_lock:
            if self.proc is proc:
                self._identity_report = proc, report
                if self.timing:
                    identity.add_timing(report, self.timing)
            self._store_identity(proc, report, run_dir)
        for text in report["mismatch"]:
            print(f"zrui: IDENTITY MISMATCH: {text}", file=sys.stderr, flush=True)

    def _store_identity(self, proc, report: dict, run_dir: Path) -> None:
        """Write the report and keep its short form for the status. Held by _identity_lock."""
        try:
            identity.write(report, run_dir / "identity.json")
        except OSError as e:
            report["unproven"].append(f"identity.json not written: {e}")
        current = {k: report.get(k) for k in ("status", "mismatch", "unproven", "effective")}
        current["running_binary"] = (report.get("qemu") or {}).get("running")
        current["running_sha256"] = (report.get("qemu") or {}).get("sha256")
        current["main_sha256"] = (report.get("main") or {}).get("sha256")
        current["main_path"] = (report.get("main") or {}).get("path")
        with self.lock:
            if self.proc is proc:
                self.identity = current

    # ---- clocks and scan supervision ---------------------------------------

    def _publish_timing(self, timing: dict) -> None:
        """Into the status, and into server.json of this server for tools that only read files."""
        self.timing = timing
        path = self.runs_root / "server.json"
        try:
            row = json.loads(path.read_text())
            if row.get("pid") == os.getpid():
                identity.write(dict(row, run_id=self.run_id, timing=timing), path)
        except (OSError, ValueError, AttributeError):
            pass        # not written yet: main() adds the timing itself

    def _verify_timing(self, proc, qmp) -> None:
        """Ask QEMU which clocks it really runs. Needs its monitor, so it comes after the start."""
        timing = getattr(self, "timing", None)
        if not timing or not isinstance(qmp, QMPClient):
            return
        try:
            names = self._machine_properties(qmp)
            obs = qmp.read([p for p in timing_profile.PROPS if p in names], deadline=time.monotonic() + 10.0)
            timing = dict(timing, state="verified", **timing_profile.verify(timing["requested"], obs.qom))
        except (OSError, EOFError, RuntimeError, ValueError) as exc:
            timing = dict(timing, state="unverified", unproven=[f"timing not read back: {exc}"])
        with self._identity_lock:
            if self.proc is not proc:
                return
            self._publish_timing(timing)
            if self._identity_report and self._identity_report[0] is proc:
                identity.add_timing(self._identity_report[1], timing)
                self._store_identity(proc, self._identity_report[1], self.run_dir)
        for text in timing.get("mismatch", []):
            print(f"zrui: IDENTITY MISMATCH: {text}", file=sys.stderr, flush=True)

    @staticmethod
    def _machine_properties(qmp) -> set[str]:
        return {row["name"] for row in qmp.cmd("qom-list", {"path": "/machine"})}

    def _poll_scans(self, qmp, timeout: float = 5.0, *, final: bool = False) -> None:
        """Hand QEMU's scan counters to the supervisor. Never raises: the next poll catches up."""
        watch = getattr(self, "scan_watch", None)
        if watch is None or not isinstance(qmp, QMPClient):
            return
        end = time.monotonic() + timeout
        # An older sample fed after a newer one would look like a machine reset.
        if not watch.polling.acquire(timeout=timeout):
            return
        try:
            if watch.props is None:
                watch.select(self._machine_properties(qmp))
            if not watch.props:
                return
            watch.restored = self.snapshot.get("state") == "restored"
            begin = watch.restored and watch.baseline is None
            if begin and qmp.cmd("query-status", deadline=end).get("status") == "inmigrate":
                return                  # still empty, the saved counters are not loaded yet
            started = time.monotonic()
            obs = qmp.read(watch.props, deadline=end)
            watch.took((time.monotonic() - started) * 1e3)
            if obs.errors:
                raise RuntimeError("; ".join(f"{k}: {v}" for k, v in obs.errors.items()))
            if watch.restored:
                watch.delivery.aligned = False
            if begin and watch.recorder:
                watch.recorder_base(qmp.read(watch.recorder, deadline=end).qom)
                self._rearm_recorder(qmp, watch, end)
            for row in watch.feed(obs.qom):
                if row["severity"] == "error" and row["id"] > watch.announced:
                    watch.announced = row["id"]
                    print(f"zrui: LCD scan incident {row['type']} {row['kind']}: scans "
                          f"{row['first_scan'] or row.get('between_scans')}..{row['last_scan'] or ''}",
                          file=sys.stderr, flush=True)
            due = watch.recorder_due(final)
            if due:
                obs = qmp.read(due, deadline=end)
                if obs.errors:
                    raise RuntimeError("; ".join(f"{k}: {v}" for k, v in obs.errors.items()))
                watch.record(obs.qom)
                self._rearm_recorder(qmp, watch, end)
        except Exception as exc:  # noqa: BLE001 - supervision must not end the run
            watch.failed(str(exc))
        finally:
            watch.polling.release()

    @staticmethod
    def _rearm_recorder(qmp, watch, end: float) -> None:
        """Free the few incident stores of QEMU. Its running event ring stays."""
        for prop in watch.recorder:
            if prop == "lut-ring":
                qmp.cmd("qom-set", {"path": "/machine", "property": prop, "value": "rearm"}, deadline=end)
                watch.rearmed()

    def _clip_name(self, qmp) -> str | None:
        """C2.00 name of the object PLAY shows (0xa035cb640 + 20), None outside playback."""
        where = (0xA035CB640 + 20, 40)
        obs, sample = self._observe(qmp, (), [where])
        if not sample["valid"]:
            return None
        raw = obs.memory[where].split(b"\0")[0]
        return raw.decode("ascii") if raw and all(32 < c < 127 for c in raw) else None

    def _run_boot_preset(self, proc) -> None:
        # Only for a boot preset, a PHOTO boot, or the old VIDEO start
        # (ZRUI_DIRECT_VIDEO=0: PHOTO boot + selector flip). The default VIDEO
        # start is direct and needs no preset.
        name = self.boot_preset or ("video" if self.boot_mode == "video" else "")
        def publish(state, **fields):
            with self.lock:
                if self.proc is proc:
                    self.preset_status = {"name": name, "state": state, **fields}
                    return True
                return False

        if not publish("waiting for boot"):
            return
        # API presets/recipes sent during boot queue behind the whole boot preset
        # (no-standby + preset + live view revive) instead of interleaving with it
        limit = time.monotonic() + AIControl.RECIPE_WAIT_S
        if not self.ai.recipe_lock.acquire(timeout=AIControl.RECIPE_WAIT_S):
            publish("failed", error="boot preset queue timeout")
            return
        self.ai.recipe_owner = f"boot preset {name}"
        try:
            # A slow exec is limited by ZRUI_QMP_CONNECT_S, the 180 s are for the boot.
            while self.proc is proc and self.state == "starting":
                if self._stop_evt.wait(.25):
                    return
            if self.proc is not proc:
                return
            self.ai.ready(timeout=180)
            # Changing settings during the first 30 s leaves VIDEO REC unable
            # to start. A stopped child has no uptime and never becomes ready.
            while self.proc is proc:
                if self.state not in ("running", "paused"):
                    raise RuntimeError("camera stopped during boot preset")
                left = 30. - self.status_dict().get("uptime_s", 0)
                if left <= 0:
                    break
                if time.monotonic() >= limit:
                    raise TimeoutError("boot preset timeout")
                if self._stop_evt.wait(min(.5, left)):
                    return
            if not publish("running"):
                return
            operation = self.ai.operation(timeout=limit-time.monotonic()) if isinstance(self.ai, AIControl) else nullcontext()
            with operation:
                if self.proc is not proc:
                    return
                presets = load_presets()
                # Standby timer (1 min default) would power the main CPU off for good:
                # the emulator has no MCU wake-up path. When zr-no-standby-model is active
                # in QEMU, c3 Power off delay (Playback=10m, Menus=10m, Standby=No limit)
                # is already set in firmware defaults without clicking through the menu.
                if (
                    not os.environ.get("ZRUI_KEEP_STANDBY")
                    and not getattr(self, "no_standby_model_active", False)
                    and "no-standby" in presets
                ):
                    self.ai.run_recipe(presets["no-standby"]["steps"], "no-standby")
                res = self.ai.run_preset(name, presets[name]) if name else {}
                revived = self._revive_black_liveview(presets, proc)
                if self._apply_boot_scene(proc):
                    # Allow queued fixture frames to clear before clients see
                    # preset completion. Never block boot on a static scene.
                    with self.frame_cond:
                        start = self.composed_frames
                        self.frame_cond.wait_for(lambda: self.proc is not proc or self.composed_frames-start >= 6,
                                                 min(2., max(0., limit-time.monotonic())))
                publish("done", result=res, **({"liveview_revived": revived} if revived else {}))
        except Exception as e:  # noqa: BLE001 - reported in status
            # The scene waits only for the selector change, not for the menu steps
            # behind it. Status must not name a scene the sensor never got.
            try:
                self._apply_boot_scene(proc)
            except Exception as scene_error:  # noqa: BLE001
                e = f"{e}; scene: {scene_error}"
            publish("failed", error=str(e))
        finally:
            self.ai.recipe_owner = ""
            self.ai.recipe_lock.release()

    def _lv_is_black(self) -> bool:
        _, rgb = self.ai._frame()
        if not rgb:
            return False
        total = n = 0
        for y in range(200, 600, 20):        # picture area, away from OSD text
            row = y * 1280 * 3
            for x in range(150, 1000, 25):
                i = row + x * 3
                total += rgb[i] + rgb[i + 1] + rgb[i + 2]
                n += 3
        return n > 0 and total / n < 6

    def _revive_black_liveview(self, presets, proc) -> str:
        """Emulator limit: booting with a RAW video file type (R3D/N-RAW) replayed from
        nor-settings.log leaves the VIDEO live view black (stock C2.00 too). Switching the
        file type to H.265 and back restarts the pipeline. Assumes R3D (the usual case)."""
        if (self.boot_mode != "video" or os.environ.get("ZRUI_NO_LV_REVIVE")
                or os.environ.get("ZRUI_AI_STRICT") == "1"):
            return ""
        end = time.monotonic() + 5.
        while self.proc is proc and not self._stop_evt.is_set():
            seq = self.frame_seq
            if not self._lv_is_black():
                return ""
            left = end-time.monotonic()
            if left <= 0:
                break
            with self.frame_cond:
                self.frame_cond.wait_for(lambda: self.proc is not proc or self.frame_seq != seq, left)
        for n in ("h265", "r3d"):
            if self.proc is not proc or self._stop_evt.is_set() or self.state != "running":
                return ""
            if n in presets:
                self.ai.run_preset(n, presets[n])
        return "black live view at boot: H.265 -> R3D NE" + (" (still black)" if self._lv_is_black() else "")

    def stop(self) -> None:
        self._stop_evt.set()     # interrupt _await_card before waiting for its lock
        self._nor_changed.set()
        with self._transition_lock:
            self._stop_locked()

    def _stop_locked(self) -> None:
        if self.state in ("running", "paused"):
            self._poll_scans(self.qmp, 1.0, final=True)     # the scans since the last poll
        with self.lock:
            self._stop_evt.set()        # a start() that just finished has cleared it
            proc = self.proc or self._unreaped
            qmp = self.qmp
            self._unreaped = proc
            self.proc = None
            self.qmp = None
            self.ai_clock = None
            with self.frame_cond:
                self.frame_cond.notify_all()
            self._reset_keys()
        if proc and unwritten_mark(self.card_path).exists():
            self.detail = "Writing the card image."
        # The child first: close() waits for a command that a hung QEMU never answers.
        ended = end_child(proc, self.card_path) if proc else True
        if ended:
            self._unreaped = None
        watch = getattr(self, "scan_watch", None)
        if watch is not None:
            watch.finish(self.composed_frames)
        if proc:
            self._check_card_loss()
        if qmp:
            self._drop_qmp(qmp)
        with self.lock:
            if self.proc is None:       # not when another request has started the next run
                self.state = "off"
                self.detail = "" if ended else f"QEMU (pid {proc.pid}) has not exited after SIGKILL"
                self.fps = 0.0

    def card_drive(self, caps: frozenset[bytes] | None = None) -> str:
        """QEMU drive of the CFexpress card: written through a bounded layer in RAM.
        ZRUI_CARD_CACHE_MB: size in MiB, 0 = off. An older binary without the layer runs without it."""
        path = str(self.card_path).replace(",", ",,")
        size = int(os.environ.get("ZRUI_CARD_CACHE_MB", "1024"))
        if caps is None:
            caps = startup_inputs.capabilities(self.binary)
        if size > 0 and b"zr-card-cache-sync" in caps:
            return (f"driver=zr-card-cache,limit-mb={size},file.driver=file,file.filename={path},"
                    "file.cache.no-flush=on,if=none,id=card")
        return f"file={path},if=none,id=card,format=raw"

    def card_cache(self, *, deadline=None) -> dict:
        """What the card layer of the running QEMU still holds in RAM ("unwritten" bytes)."""
        qmp = self.qmp
        if not qmp or self.state not in ("running", "paused") or not self.card_inserted:
            return {"enabled": False, "unwritten": 0}
        try:
            props = ("zr-card-cache-state", "zr-card-host-state")
            if isinstance(qmp, QMPClient):
                obs = qmp.read(props, deadline=deadline)
                if obs.errors:
                    raise RuntimeError(str(obs.errors))
                cache, host = (obs.qom[k] for k in props)
            else:
                cache, host = (json.loads(qmp.cmd("qom-get", {"path": "/machine", "property": k}))
                               for k in props)
            if self.qmp is not qmp:
                raise RuntimeError("Card changed while reading QMP")
            return {**cache, "holding_ms": host.get("holding_ms", 0)}
        except RuntimeError as e:
            if "not found" in str(e):       # older binary
                return {"enabled": False, "unwritten": 0}
            raise

    def card_sync(self, timeout: float = 120.0) -> dict:
        """Bring the card image up to date before something outside QEMU reads it."""
        end = time.monotonic() + timeout
        qmp, media = self.qmp, self._media_identity()
        while True:
            state = self.card_cache(deadline=end)
            if self.qmp is not qmp or media != self._media_identity() or self._unreaped is not None:
                raise RuntimeError("camera or card changed during card sync")
            if state.get("error"):
                raise RuntimeError(card_problem(state))
            if not state.get("unwritten"):
                if not state.get("enabled") and unwritten_mark(self.card_path).exists():
                    raise RuntimeError("the card image still has an unwritten marker")
                return state
            if time.monotonic() >= end:
                raise TimeoutError(f"the card image is not up to date after {timeout:.0f} s: "
                                   f"{state['unwritten'] >> 20} MiB still in RAM")
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-card-cache-sync", "value": True},
                    deadline=end)
            if self._stop_evt.wait(max(0, min(0.05, end - time.monotonic()))):
                raise RuntimeError("camera stopped during card sync")

    def _drop_qmp(self, qmp: QMPClient) -> None:
        """Close QMP of an ended child and remove its socket (SIGKILL leaves it behind)."""
        qmp.close()
        try:
            qmp.sock_path.unlink(missing_ok=True)
            folder = qmp.sock_path.parent
            roots = (os.environ["ZRUI_SOCKET_ROOT"],) if os.environ.get("ZRUI_SOCKET_ROOT") else (
                tempfile.gettempdir(), "/tmp")
            if folder.name.startswith("zrui-") and any(folder.parent.resolve() == Path(r).resolve() for r in roots):
                folder.rmdir()
        except OSError:
            pass

    def _exit_detail(self, what: str, rc: int) -> str:
        """Exit code or signal, and the last lines QEMU wrote (all of them are in qemu.log)."""
        pump = getattr(self, "_pump", None)
        if pump:
            pump.join(1.0)
        code = f"signal {-rc}" if rc < 0 else f"exit code {rc}"
        if rc < 0:
            try:
                code = signal.Signals(-rc).name
            except ValueError:
                pass
        tail = " | ".join([x.strip() for x in self.stderr_log.since(0)[1] if x.strip()][-3:])
        return f"{what} ({code})" + (f": {tail[-400:]}" if tail else "")

    def restart(self, *, recovery_lens: bool = False) -> None:
        # Reaping the old child and closing its socket are the barriers.
        with self._transition_lock:
            self.stop()
            self.start(recovery_lens=recovery_lens)

    def boot_new_firmware(self, path: str, *, expected: dict | None = None) -> dict:
        """Boot another MAIN on the same card and settings. A refused file leaves the camera running."""
        found = check_firmware(Path(path))
        with self._transition_lock:
            if expected is not None:
                self.check_generation(expected)
            os.environ["ZRUI_FIRMWARE"] = found["path"]
            self.restart()
        return found

    # ---- settings across power off ---------------------------------------
    def save_settings(self, *, restart: bool = True, name: str = "", timeout: float = 300.0,
                      wait: bool = False, expected: dict | None = None) -> dict:
        """Save the settings that the camera writes when it is switched off."""
        with self.lock:
            if expected is not None:
                self.check_generation(expected)
            if self.state != "running" or self.proc is None:
                raise RuntimeError(f"camera is {self.state}; settings require a running camera")
            if self._save_thread and self._save_thread.is_alive():
                raise RuntimeError("a settings save is already running")
            job = SettingsSave(self, restart, name, timeout)
            if expected is not None:
                self.check_generation(expected)  # The job has now captured its own media generation.
            self.save_status = job.status
            self._save_thread = worker = threading.Thread(target=job.run, daemon=True)
            worker.start()
        if wait:
            worker.join(max(0, job.end - time.monotonic()))
            if worker.is_alive() and "ok" not in job.status:
                return dict(job.status, state="failed", ok=False, timeout=True,
                            elapsed_s=round(time.monotonic() - job.start, 3), error="settings save timeout")
        return dict(job.status)

    def toggle_pause(self) -> str:
        if not self.qmp:
            raise RuntimeError("QEMU not running")
        qmp = self.qmp
        if self.state in ("running", "paused"):
            resume = self.state == "paused"
            qmp.cmd("cont" if resume else "stop")
            with self._key_cv:
                if self.qmp is not qmp:
                    raise GenerationChanged("camera restarted during pause")
                self.state = "running" if resume else "paused"
                self._key_cv.notify_all()
        return self.state

    def _pump_stderr(self, proc: subprocess.Popen, run_dir=None, decoder_qmp=None) -> None:
        assert proc.stdout is not None
        run_dir = run_dir or self.run_dir
        log_file = LogWriter(run_dir / "qemu.log") if run_dir else None
        decoder_log = (DecoderLog(run_dir / "decoder-events.jsonl", lambda: self._clip_name(decoder_qmp))
                       if decoder_qmp else None)
        fault_lines = 0
        try:
            for line in proc.stdout:
                txt = line.rstrip("\r\n")
                if self.run_dir == run_dir:
                    self.stderr_log.append(txt)
                if txt.startswith("ZRUI_NOR_COMMIT ") and self.proc is proc:
                    self._nor_changed.set()
                if decoder_log:
                    decoder_log.feed(txt)
                # A guest exception can leave QEMU, QMP and LCD composition alive.
                # Match the exception header, never the task list in a normal dump.
                if "**** !! exception !! ****" in txt:
                    fault_lines = 40
                if txt.startswith("wave5: encoder failure") and not self.encoder_fault:
                    with self.lock:
                        if self.proc is proc:
                            self.encoder_fault = txt
                if fault_lines:
                    fault_lines -= 1
                    task = re.fullmatch(r"\s*task\s*:\s*\[([A-Za-z0-9_]+)\]\s*", txt)
                    if task:
                        with self.lock:
                            if self.proc is proc:
                                self.firmware_fault = task[1]
                        fault_lines = 0
                stop = GRAPHICS_STOP.search(txt)
                if stop:
                    with self.lock:
                        if self.proc is proc and not self.graphics_fault:
                            self.graphics_fault = stop[0]
                if log_file:
                    log_file.write(txt)
        finally:
            if decoder_log:
                decoder_log.close()
            if log_file:
                log_file.close()

    def _tail_serial(self, serial_file: Path, proc: subprocess.Popen) -> None:
        """Follow the guest console until QEMU has ended, including its last lines."""
        pos = 0
        while self.run_dir == serial_file.parent:
            ended = proc.poll() is not None
            try:
                with serial_file.open("rb") as f:
                    f.seek(pos)
                    data = f.read()
                pos += len(data)
                if self.run_dir != serial_file.parent:
                    return
                for line in data.decode("utf-8", "replace").splitlines():
                    self.serial_log.append(line)
            except OSError:
                pass
            if ended:
                return
            time.sleep(0.15)

    def _begin_scanout(self, run_dir: Path) -> None:
        with self.frame_cond:
            if hasattr(self, "inspector"):
                self.inspector = FrameInspectorRing(capacity=self.inspector.status()["capacity"])
            self.run_dir = run_dir
            self.run_id = run_dir.name
            self.frame_history = FrameHistory()
            # Keep frame_seq monotonic for outstanding /api/frame?after= requests.
            self.frame_rgb = b""
            self.frame_times.clear()
            self.composed_times.clear()
            if getattr(self, "scan_watch", None):
                self.scan_watch.finish(getattr(self, "composed_frames", 0))
            self.composed_frames = self.shm_changed = self.shm_skipped = self.http_skipped = 0
            self.server_serialized_frames = self.server_sent_frames = 0
            if getattr(self, "diag_capture", None) is not None:
                self.diag_capture.reset()
            self.scan_watch = scan_watch.ScanWatch(self.run_id, run_dir / "lcd-incidents.jsonl")
            self.fps = 0.0
            self.frame_cond.notify_all()

    @staticmethod
    def _scanout_channel() -> ScanoutShm | None:
        """Shared memory for the LCD frames. ZRUI_SCANOUT_FILE=1: only run_dir/scanout.ppm, for
        tools that compare the file (3 MB of disk writes per LCD frame)."""
        if os.environ.get("ZRUI_SCANOUT_FILE", "0") not in ("", "0"):
            return None
        try:
            return ScanoutShm()
        except (ImportError, OSError) as e:
            print(f"zrui: no shared memory for the LCD, using a file: {e}", file=sys.stderr, flush=True)
            return None

    def _watch_scanout(self, ppm_path: Path, shm: ScanoutShm | None = None) -> None:
        if shm:
            try:
                if self._watch_scanout_shm(ppm_path.parent, shm):
                    return
            finally:
                shm.close()
        self._watch_scanout_file(ppm_path)

    def _watch_scanout_shm(self, run_dir: Path, shm: ScanoutShm) -> bool:
        """Follow the shared memory until QEMU has ended, so the last frame before a stop is
        kept. False when this binary writes the file instead."""
        while self.run_dir == run_dir:
            if not shm.wait(0.5):
                if not shm.attached and (run_dir / "scanout.ppm").exists():
                    return False
                continue
            frame = shm.read()
            self._publish_scanout(run_dir, *(frame or (0, 0, None)), composed=shm.composed, shm=shm)
            if shm.closed:
                break
        return True

    def _watch_scanout_file(self, ppm_path: Path) -> None:
        last_file = None
        while not self._stop_evt.is_set() and self.run_dir == ppm_path.parent:
            try:
                # QEMU publishes by rename. Stat the same file we read, even
                # if another frame arrives between open and read.
                with ppm_path.open("rb") as stream:
                    st = os.fstat(stream.fileno())
                    key = (st.st_ino, st.st_mtime_ns)
                    if key != last_file and stream.readline(4) == b"P6\n":
                        w, h = map(int, stream.readline(64).split())
                        if w > 0 and h > 0 and stream.readline(5) == b"255\n":
                            px = stream.read()
                            if len(px) == w * h * 3:
                                last_file = key
                                self._publish_scanout(ppm_path.parent, w, h, px)
            except (OSError, ValueError):
                pass
            time.sleep(0.012)

    def _publish_scanout(self, run_dir: Path, w: int, h: int, px: bytes | None,
                         composed: int | None = None, shm: ScanoutShm | None = None) -> None:
        """A new LCD frame, or px=None when only the count of composed frames went on."""
        with self.frame_cond:
            if self.run_dir != run_dir:
                return
            watch = getattr(self, "scan_watch", None)
            diag = getattr(self, "diag_capture", None)
            prev_shm_changed = getattr(self, "shm_changed", 0)
            prev_composed = getattr(self, "composed_frames", 0)
            if watch is not None and shm is not None:
                if shm.changed != prev_shm_changed:
                    watch.delivery.note(shm.changed, shm.published_at, shm.composed)
                else:
                    watch.delivery.progress(shm.composed)
            if diag is not None and diag.enabled and shm is not None and shm.changed > prev_shm_changed + 1:
                missed = shm.changed - prev_shm_changed - 1
                to_scan = (shm.published_at or shm.composed or prev_composed + missed) - 1
                from_scan = prev_composed + 1
                diag.record_gap(from_scan, max(from_scan, to_scan), "shm", missed=missed)
            # C compares RGB before incrementing changed. A gap can still
            # mean A -> B -> A, so keep comparing on skipped publications.
            consecutive = shm is not None and shm.changed == prev_shm_changed + 1
            if shm is not None:
                self.shm_changed, self.shm_skipped = shm.changed, shm.skipped
            now = time.monotonic()
            total = self.composed_frames + 1 if composed is None else composed
            progressed = total > self.composed_frames
            if progressed:
                self.composed_frames = total
                self.composed_times.append((now, total))
            if px is None or (not consecutive and (w, h) == (self.frame_w, self.frame_h) and px == self.frame_rgb):
                if progressed:
                    self.frame_cond.notify_all()  # Even a static menu still composes.
                return
            self.frame_seq += 1
            self.server_serialized_frames = getattr(self, "server_serialized_frames", 0) + 1
            self.frame_w, self.frame_h = w, h
            self.frame_rgb = px
            self.frame_times.append(now)
            if len(self.frame_times) >= 2:
                dt = self.frame_times[-1] - self.frame_times[0]
                self.fps = (len(self.frame_times) - 1) / dt if dt > 0 else 0.0
            if diag is not None and diag.enabled:
                diag.record_frame(seq=self.frame_seq, composed=self.composed_frames, stage="serialized",
                                  serialized=self.server_serialized_frames,
                                  sent=getattr(self, "server_sent_frames", 0))
            # The first publication may carry an already observed composed count.
            self.frame_cond.notify_all()
            inspector = getattr(self, "inspector", None)
            seq = self.frame_seq
            media = getattr(self, "media_generation", 0)
            if hasattr(self, "frame_history"):
                self.frame_history.publish(now, media, seq, w, h, px, self.composed_frames)
        if inspector is not None and inspector.enabled and not inspector.paused:
            epoch = inspector.epoch
            meta = self._collect_inspector_meta()
            sample = meta.get("telemetry")
            if sample and (sample["start_frame"] != seq or sample["end_frame"] != seq
                           or self.run_dir != run_dir or sample.get("media_generation") != media
                           or (shm is not None and not shm.still_current())):
                sample.update(valid=False, error=sample.get("error") or "LCD or medium changed during the inspector read")
            inspector.record_frame(seq, w, h, px, meta, epoch=epoch)

    def _qmp_lifecycle(self, proc: subprocess.Popen, qmp: QMPClient) -> None:
        try:
            # Ends early when the child exits or the user stops it.
            qmp.connect(timeout_s=qmp_connect_limit(),
                        alive=lambda: proc.poll() is None and not self._stop_evt.is_set())
            startup_errors = []
            audio = [("serial-audio-register-retention", True)]
            audio.extend(("serial5-audio-sample-input", f"{ch}:0:0:0:0") for ch in range(5))
            for prop, value in audio:
                try:
                    qmp.cmd("qom-set", {"path": "/machine", "property": prop, "value": value})
                except RuntimeError as exc:
                    # Older models lack these properties. Make that visible;
                    # transport failures still abort the unconfirmed startup.
                    startup_errors.append(f"{prop}={value}: {exc}")
                    print(f"zrui: QMP startup: {startup_errors[-1]}", file=sys.stderr, flush=True)
            with self.lock:
                if self.proc is proc and self.qmp is qmp:
                    self._startup_errors = startup_errors
                    self.state = "running"
                    self.started_at = time.monotonic()  # boot waits count from here, not from the exec
        except Exception as e:
            rc = proc.poll()            # before our own signal
            # "stopped" must be true: a child nobody can control would run on as an orphan.
            end_child(proc, self.card_path)
            self._check_card_loss()
            self._drop_qmp(qmp)
            detail = str(e) if rc is None else self._exit_detail("QEMU ended before QMP was ready", rc)
            with self.lock:
                if self.proc is proc:
                    self.state = "stopped"
                    self.detail = detail
            return

        self._verify_timing(proc, qmp)
        limit = speed_limit()
        clock: collections.deque[tuple[float, int]] = collections.deque(maxlen=9)
        while self.qmp is qmp and not self._stop_evt.is_set() and proc.poll() is None:
            self._refresh_telemetry(qmp)
            if self.qmp is not qmp:
                break
            self._poll_scans(qmp)
            limit = self._watch_speed(qmp, limit, clock)
            self._stop_evt.wait(.5)

        rc = proc.poll()
        if self.qmp is qmp and rc is not None and not self._stop_evt.is_set():
            if getattr(self, "scan_watch", None):
                self.scan_watch.finish(self.composed_frames)
            self._drop_qmp(qmp)
            self._check_card_loss()
            detail = self._exit_detail("QEMU exited", rc)
            with self.lock:
                if self.proc is proc:
                    self.state = "stopped"
                    self.detail = detail

    def _media_identity(self):
        # The guest normally writes its own card. mtime/content changes on
        # REC are not an exchange. Detect replaced files by inode and device.
        def image(path):
            try:
                st = path.stat()
                return path, st.st_dev, st.st_ino
            except OSError:
                return path, None, None
        return (getattr(self, "media_generation", 0),
                image(self.card_path) if getattr(self, "card_inserted", False) else None,
                image(self.sd_path) if getattr(self, "sd_inserted", False) else None)

    @contextmanager
    def _media_change(self, action, *, expected: dict | None = None):
        """Odd generations mark an in-progress exchange, even when reusing one image."""
        with self._transition_lock:
            # A queued format must not target the card installed by the
            # previous caller. Reject it before advancing the generation.
            if expected is not None:
                self.check_generation(expected)
            change = action in ("attach", "eject", "format", "remove", "insert", "disk-full")
            if change:
                self.media_generation += 1
            try:
                yield
            finally:
                if change:
                    self.media_generation += 1

    def _observe(self, qmp, props, ranges=(), *, timeout=15.0):
        """One QMP batch, tagged with the run and the LCD interval it spanned.

        The guest keeps running. An interval crossing a frame boundary must
        not be used as evidence for one particular set of pixels.
        """
        start = time.monotonic()
        run = getattr(self, "run_id", "")
        media = self._media_identity()
        frame = getattr(self, "frame_seq", 0)
        obs = Observation(0, {}, {}, {}, start, start)
        try:
            if not qmp or self.qmp is not qmp or self.state not in ("running", "paused"):
                raise RuntimeError("QEMU is not running")
            if isinstance(qmp, QMPClient):
                obs = qmp.read(props, ranges, deadline=start + timeout)
            else:  # alternate monitor implementations
                obs.qom = {p: self._qom_json(p) for p in dict.fromkeys(props)}
                obs.memory = {r: self.mem_read(*r) for r in dict.fromkeys(ranges)}
                obs.finished = time.monotonic()
        except (OSError, EOFError, RuntimeError, ValueError) as exc:
            obs.errors["monitor"] = str(exc)
            obs.finished = time.monotonic()
        if not obs.errors:
            if not obs.seq:
                obs.errors["monitor"] = "missing QMP sequence number"
            for r in ranges:
                if r not in obs.memory or len(obs.memory[r]) != r[1]:
                    obs.errors[f"xp {r[0]:#x}"] = "incomplete RAM read"
        if (self.qmp is not qmp or getattr(self, "run_id", "") != run
                or self.state not in ("running", "paused")):
            obs.errors["generation"] = "run changed during observation"
        if media[0] % 2 or media != self._media_identity():
            obs.errors["card"] = "medium changed during observation"
        if getattr(self, "_startup_errors", None):
            obs.errors["startup"] = ", ".join(self._startup_errors)
        meta = dict(seq=obs.seq, boot_id=SERVER_BOOT_ID, run_id=run,
                    media_generation=media[0], start_frame=frame,
                    end_frame=getattr(self, "frame_seq", 0), age_s=0.,
                    elapsed_ms=round((obs.finished - start) * 1000, 3),
                    valid=not obs.errors and bool(obs.seq), error="; ".join(
                        f"{key}: {value}" for key, value in obs.errors.items()))
        return obs, meta

    def diag_read(self, body: dict) -> dict:
        """A fresh read-only set of QOM properties and work RAM spans."""
        props, mem = body.get("qom", []), body.get("mem", [])
        if (not isinstance(props, list) or not isinstance(mem, list) or not 1 <= len(props)+len(mem) <= 64
                or not all(isinstance(p, str) and re.fullmatch(r"[a-zA-Z0-9_.-]{1,128}", p) for p in props)):
            raise ValueError("invalid QOM or RAM read list")
        ranges = []
        for r in mem:
            addr = int(r["addr"], 16) if isinstance(r["addr"], str) else int(r["addr"])
            n = int(r.get("len", 4))
            if n < 1 or n > 4096 or addr < self.MEM_LO or addr+n > self.MEM_HI:
                raise ValueError("outside guest work RAM or invalid length")
            ranges.append((addr, n))
        timeout = float(body.get("timeout", QMPClient.CMD_TIMEOUT_S))
        if not 0 < timeout <= 600 or sum(n for _, n in ranges) > 8192:
            raise ValueError("invalid read size or timeout")
        qmp = self.qmp
        self.check_generation(body)
        obs, meta = self._observe(qmp, props, ranges, timeout=timeout)
        return {"telemetry": meta, "qom": {p: obs.qom.get(p) for p in props},
                "mem": [obs.memory[r].hex() if r in obs.memory else None for r in ranges]}

    def _wave5_encoder_progress(self) -> tuple[bool, int | None]:
        w5 = self.wave5_state or {}
        instances = w5.get("instances") or ()
        enc = [i for i in instances if isinstance(i, dict) and i.get("created") and not i.get("is_dec")]
        if not enc:
            return False, None
        return True, sum(int(i.get("pictures") or 0) for i in enc)

    def _apply_rec_health(self, snap: dict) -> None:
        self.rec_state = snap["rec"]
        self.rec_phase = snap["rec_phase"]
        self.preview_health = snap["preview_health"]
        self.rec_fault = snap["rec_fault"]
        self.input_ready = snap["input_ready"]
        self.rec_stop_allowed = snap["rec_stop_allowed"]
        self.rec_words = snap["rec_words"]
        self.preview_fps = snap["preview_fps"]

    def _camera_went_off(self, qmp) -> None:
        """The firmware has switched the camera off by itself: heat, or a power-off delay.
        Nothing runs any more; a real camera has no power now. A settings save waits for the
        same state and ends the run on its own."""
        saver, going = self._save_thread, self._going_off
        if (saver and saver.is_alive()) or (going and going.is_alive()):
            return

        def run() -> None:
            with self._transition_lock:
                if self.qmp is qmp:
                    self.stop()
                    self.detail = "The camera switched itself off."
        self._going_off = threading.Thread(target=run, daemon=True)
        self._going_off.start()

    def _refresh_telemetry(self, qmp) -> dict:
        props = {"mcu_state": "zr-mcu-state", "scanout_state": "engine1548-scanout-state",
                 "lens_state": "zr-lens-state", "touch_state": "zr-touch-state",
                 "wave5_state": "wave5-vpu-state", "raw_pipeline_state": "raw-pipeline-state",
                 "timer_state": "zr-timer-state"}
        if self.lens_af_active:
            props["focus_state"] = "zr-lens-focus-state"
        card = self.card_inserted and self.state in ("running", "paused")
        if card:
            props.update(card_state="zr-card-cache-state", card_host="zr-card-host-state")
        ranges = [
            (AIControl.SHOOT_STATE_ADDR, 4),
            (REC_BTN_ADDR, 4),
            (REC_ACTIVE_ADDR, 4),
            (REC_FLAGS_ADDR, 4),
        ]
        if self.c200:
            ranges.append((SHUTDOWN_STATE_ADDR, SHUTDOWN_STATE_SIZE))
        obs, meta = self._observe(qmp, list(props.values()), ranges)
        if meta["valid"]:
            for name in props.values():
                if not isinstance(obs.qom.get(name), dict):
                    meta.update(valid=False, error=f"{name}: expected an object")
                    break
        # The client lock protects the wire only. A slower JSON decoder or
        # a worker from before restart must never overwrite a newer sample.
        with self.lock, self._telemetry_lock:
            if self.qmp is not qmp or self.run_id != meta["run_id"] or self.state not in ("running", "paused"):
                return dict(meta, valid=False, error="run changed before telemetry publication")
            if self.media_generation != meta["media_generation"]:
                return dict(meta, valid=False, error="card changed before telemetry publication")
            if obs.started < self._telemetry.get("started", 0):
                return meta
            tracker = getattr(self, "rec_health", None)
            if tracker is None:
                tracker = self.rec_health = RecHealthTracker()
            if meta["valid"]:
                states = {field: obs.qom[name] for field, name in props.items()}
                if card:
                    states["card_state"]["holding_ms"] = states.pop("card_host").get("holding_ms", 0)
                else:
                    states["card_state"] = {"enabled": False, "unwritten": 0}
                self.__dict__.update(states)
                shoot = obs.word(AIControl.SHOOT_STATE_ADDR)
                btn = obs.word(REC_BTN_ADDR)
                active = obs.word(REC_ACTIVE_ADDR)
                flags = obs.word(REC_FLAGS_ADDR)
                vns = self.timer_state.get("virtual_ns")
                vns = vns if type(vns) is int else None
                raw_frames = self.raw_pipeline_state.get("frames")
                raw_frames = raw_frames if type(raw_frames) is int else None
                video_frames = self.scanout_state.get("video_frames")
                video_frames = video_frames if type(video_frames) is int else None
                w5_active, w5_frames = self._wave5_encoder_progress()
                playback_active = bool(self._playback_status().get("active")
                                       or getattr(getattr(self, "ai", None), "in_playback", False))
                mode = "photo" if getattr(self, "selector57", 1) == 0 else "video"
                photo_shutter = (mode == "photo"
                                 and (bool(getattr(self, "held_keys", set()) & {"half", "full"})
                                      or (self._live_seen and shoot in (1, 2, 3, 4, 5, 7))))
                tracker.live_seen = self._live_seen
                snap = tracker.update(
                    running=self.state == "running",
                    telemetry_valid=True,
                    shoot=shoot,
                    btn=btn,
                    active=active,
                    flags=flags,
                    virtual_ns=vns,
                    raw_frames=raw_frames,
                    video_frames=video_frames,
                    wave5_enc_frames=w5_frames,
                    wave5_enc_active=w5_active,
                    playback_active=playback_active,
                    mode_selector=mode,
                    photo_shutter_active=photo_shutter,
                    firmware_fault=self.firmware_fault,
                    encoder_fault=self.encoder_fault,
                    graphics_fault=self.graphics_fault,
                )
                self._live_seen = tracker.live_seen
                self._apply_rec_health(snap)
                if self.c200 and switched_off(obs.word(SHUTDOWN_STATE_ADDR, SHUTDOWN_STATE_SIZE)):
                    self._camera_went_off(qmp)
            else:
                # Keep the last known card debt for shutdown diagnostics.
                # Neither the UI nor automation may use a partial REC sample.
                self.mcu_state, self.scanout_state, self.lens_state = {}, {}, {}
                self.touch_state, self.wave5_state, self.focus_state = {}, {}, {}
                self.raw_pipeline_state, self.timer_state = {}, {}
                snap = tracker.update(
                    running=self.state == "running",
                    telemetry_valid=False,
                    telemetry_error=meta["error"],
                )
                self._apply_rec_health(snap)
                if meta["error"] != self._telemetry.get("error"):
                    print(f"zrui: QMP telemetry unavailable: {meta['error']}", file=sys.stderr, flush=True)
            self._telemetry = dict(meta, started=obs.started, finished=obs.finished)
        return meta

    def _watch_speed(self, qmp: QMPClient, limit: int, clock: collections.deque) -> int:
        """Measures the camera clock over the last 4 s and sets the speed limit once.

        Power on runs as fast as the host can. From the first live view on an idle
        camera would else play a clip several times too fast. Returns the limit
        that still has to be set, 0 when there is nothing left to do."""
        try:
            if self.state != "running":
                clock.clear()
                self.speed_percent = 0.0 if self.state == "paused" else None
                return limit
            before = time.monotonic()
            raw = qmp.cmd("qom-get", {"path": "/machine", "property": "zr-timer-state"})
            clock.append(((before + time.monotonic()) / 2, json.loads(raw)["virtual_ns"]))
            (t0, v0), (t1, v1) = clock[0], clock[-1]
            with self.lock:
                if isinstance(qmp, QMPClient) and self.qmp is not qmp:
                    return limit
                self.ai_clock = (self.run_id, t1, v1)
                if t1 - t0 >= 1:
                    self.speed_percent = round((v1 - v0) / (t1 - t0) / 1e7, 1)
        except (RuntimeError, ValueError, OSError, EOFError, KeyError, TypeError) as exc:
            if self.qmp is qmp and self.ai_clock is not None:
                self.ai_clock, self.speed_percent = None, None
                print(f"zrui: QMP timer unavailable: {exc}", file=sys.stderr, flush=True)
            return limit
        # The last condition is for a machine that never shows a live view.
        if limit and (self.rec_state == "ready" or self.scanout_state.get("video_frames", 0) >= 30
                      or time.monotonic() - self.started_at > 180):
            try:
                qmp.cmd("qom-set", {"path": "/machine", "property": "zr-speed-limit", "value": limit})
                with self.lock:
                    if not isinstance(qmp, QMPClient) or self.qmp is qmp:
                        self.speed_limit = limit
            except Exception as e:  # noqa: BLE001 - a binary without the property
                print(f"zrui: no speed limit: {e}", file=sys.stderr, flush=True)
            clock.clear()
            return 0
        return limit

    def _read_rec_state(self) -> str:
        """What the REC button does now (C2.00 movie flags, REC_BTN, REC_ACTIVE, and shooting state).
        The firmware drops a REC press while live view or recording is starting (state 6). After power on
        the state is 0..7 until live view runs for the first time (8), and keys are lost."""
        def word(addr: int) -> int:
            return int(self.hmp(f"xp /1wx {addr:#x}").split(":")[1], 16)
        return self._rec_from_words(
            word(AIControl.SHOOT_STATE_ADDR),
            word(REC_FLAGS_ADDR),
            word(REC_BTN_ADDR),
            word(REC_ACTIVE_ADDR),
        )

    def _rec_from_words(self, shoot: int, flags: int, btn: int = 0, active: int = 0) -> str:
        flag_rec = bool(flags & 0x10)
        if flag_rec or btn != 0 or active != 0:
            if btn == 6 and active == 1 and flag_rec:
                return "recording"
            if btn >= 7 or (active == 1 and not flag_rec):
                return "stopping"
            return "starting"
        self._live_seen = self._live_seen or shoot == 8
        if getattr(self, "rec_phase", "") == "fault" or getattr(self, "preview_health", "") in ("frozen", "degraded"):
            return "fault"
        return "ready" if self._live_seen and shoot != 6 else "wait"

    def _send_key_body(self, dial: int | None = None, delta: int = 0, *, qmp=None, target=None) -> None:
        if qmp is None:
            qmp = self.qmp
        with qmp.controls() if isinstance(qmp, QMPClient) else nullcontext():
            if not qmp or self.qmp is not qmp or self.state not in ("running", "paused"):
                raise RuntimeError("QEMU not running")
            body = bytearray(124)
            body[0] = 1
            body[4] = self.power_switch
            body[0x57] = self.selector57
            body[0x12] = self.zoom_lever & 0xFF
            if self.mcu_noise_inject:
                # Opt-in body-parity stress: real MCU packets can carry non-zero non-1
                # status bytes in idle slots; catches bugs checking `k[i]` instead of `k[i]==1`.
                for off in (7, 8, 9, 68):
                    body[off] = 2
            sent = self._key_sent if target is None else target
            for k in sent:
                off = KEY_OFFSETS.get(k)
                if off is not None:
                    body[off] = 1
            if "full" in sent:
                body[7] = 1  # full shutter always holds half contact
            if dial in (0, 1) and delta != 0:
                body[11 + dial] = delta & 0xFF
            try:
                qmp.cmd("qom-set", {"path": "/machine", "property": "zr-mcu-key-input", "value": body.hex()})
            except TimeoutError as exc:
                # The guest may already have seen a submitted contact. Keep
                # its release paired, but never replay a queue-expired press.
                if target is not None and getattr(exc, "submitted", False) and self.qmp is qmp:
                    self._key_sent = target
                raise
            if target is not None and self.qmp is qmp:
                self._key_sent = target

    def set_lever(self, value: int, secs: float | None = None) -> dict:
        """Zoom rocker byte (0..16); with secs it returns to 0 (released) afterwards."""
        value = int(value)
        if not 0 <= value <= 16:
            raise ValueError("lever needs 0..16 (0 released, 1..8 W full..light, 9..16 T light..full)")
        qmp = self.qmp
        if not qmp:
            raise RuntimeError("QEMU not running")

        def release():
            try:
                with qmp.controls() if isinstance(qmp, QMPClient) else nullcontext():
                    if self.qmp is not qmp or self._lever_timer is not timer:
                        return
                    self._lever_timer = None
                    self.zoom_lever = 0
                    self._send_key_body(qmp=qmp)
            except (OSError, EOFError, RuntimeError) as exc:
                if self.qmp is qmp:
                    print(f"zrui: lever release failed: {exc}", file=sys.stderr, flush=True)

        with qmp.controls() if isinstance(qmp, QMPClient) else nullcontext():
            if self.qmp is not qmp:
                raise GenerationChanged("camera restarted before lever movement")
            previous = self.zoom_lever
            self.zoom_lever = value
            try:
                self._send_key_body(qmp=qmp)
            except Exception:
                if self.qmp is qmp:
                    self.zoom_lever = previous
                raise
            if self.qmp is not qmp:
                raise GenerationChanged("camera restarted during lever movement")
            if self._lever_timer:
                self._lever_timer.cancel()
                self._lever_timer = None
            if secs and value:
                timer = threading.Timer(max(0.05, min(float(secs), 600.0)), release)
                self._lever_timer = timer
                timer.daemon = True
                timer.start()
            return {"zoom_lever": value, "release_after_s": secs if value else None}

    @staticmethod
    def lever_value(direction: str, speed: int) -> int:
        """T/W + speed 1 (light) .. 8 (full) -> body[0x12] value."""
        speed = int(speed)
        if not 1 <= speed <= 8:
            raise ValueError("speed needs 1..8")
        d = (direction or "").strip().upper()
        if d == "T":
            return 8 + speed          # 9 light .. 16 full
        if d == "W":
            return 9 - speed          # 8 light .. 1 full
        raise ValueError("dir needs T or W")

    def set_lens(self, attached: bool, *, expected: dict | None = None) -> dict:
        """Publish a hot-plug only after the MCU has accepted its notification."""
        value = bool(attached)
        qmp, run = self.qmp, self.run_id
        # Keep concurrent hot-plugs in acknowledgement order, without
        # holding the lifecycle lock during QMP I/O and blocking shutdown.
        with self._lens_lock:
            with self.lock:
                if expected is not None:
                    self.check_generation(expected)
                if self.qmp is not qmp or self.run_id != run:
                    raise GenerationChanged("camera restarted before lens change")
                if self.state in ("off", "stopped"):
                    self.lens_attached = value  # Next boot's configuration.
                    return {"attached": value}
                if not qmp or self.state not in ("running", "paused"):
                    raise RuntimeError("QEMU is not ready for a lens change")
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-lens-attached", "value": value})
            with self.lock:
                if self.qmp is not qmp or self.run_id != run or self.state not in ("running", "paused"):
                    raise GenerationChanged("camera restarted during lens change")
                self.lens_attached = value
        return {"attached": value}

    MEM_LO, MEM_HI = 0xA00000000, 0xA40000000   # zr.work-ram only (never code/ROM 0x41a00000-0x44ffffff)

    def mem_read(self, addr: int, n: int) -> bytes:
        """Read n bytes of guest physical RAM (HMP xp, 32-bit words)."""
        if not self.qmp or self.state not in ("running", "paused"):
            raise RuntimeError("not running")
        a0 = addr & ~3
        words = (addr + n - a0 + 3) // 4
        txt = self.hmp(f"xp /{words}wx {a0:#x}")
        return parse_xp(txt, a0, words * 4)[addr-a0:addr-a0+n]

    def card_capacity(self, rate: int | None = None, files: int = 1, overhead: int = 0) -> dict:
        """Free space and state of both cards from stock RAM, read only (ZRUI_CARD_DIAG=1)."""
        from card_capacity import CardCapacity
        reader = getattr(self, "_card_capacity", None)
        if reader is None or reader[0] != self.run_id:
            reader = self._card_capacity = (self.run_id, CardCapacity(self.mem_read))
        return dict(reader[1].sample(rate, files, overhead), run_id=self.run_id, state=self.state)

    def mem_write(self, addr: int, data: bytes) -> dict:
        """Write bytes into guest work RAM 0xa00000000..0xa3fffffff through zr-ram-poke
        (aligned 32-bit words; unaligned edges read-modify-write)."""
        addr = int(addr)
        if not data or addr < self.MEM_LO or addr + len(data) > self.MEM_HI:
            raise ValueError("addr/len outside guest work RAM 0xa00000000..0xa3fffffff")
        a0 = addr & ~3
        a1 = (addr + len(data) + 3) & ~3
        buf = bytearray(self.mem_read(a0, a1 - a0))
        buf[addr - a0:addr - a0 + len(data)] = data
        for off in range(0, len(buf), 4):
            w = int.from_bytes(buf[off:off + 4], "little")
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-ram-poke",
                                     "value": f"{a0 + off:x}:{w:08x}"})
        return {"addr": hex(addr), "len": len(data), "now": self.mem_read(addr, len(data)).hex()}

    def set_lens_replies(self, replies: str) -> dict:
        """A1: synthetic lens reply overrides (qom zr-lens-replies; '' = built-in table)."""
        if self.qmp and self.state in ("running", "paused"):
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-lens-replies",
                                     "value": replies or "0x0:"})
        return {"replies": replies}

    def set_focus(self, delta: int | None = None, pos: int | None = None,
                  mf_switch: bool | None = None) -> dict:
        """Focus ring of the synthetic AF lens: delta = ring clicks (+ = towards infinity,
        200 clicks = full travel), pos = absolute 0 (closest) .. 1000 (infinity)."""
        if not self.lens_af_active:
            raise RuntimeError("AF lens model is off (ZRUI_LENS_AF=0)")
        qmp = self.qmp
        if not qmp or self.state not in ("running", "paused"):
            raise RuntimeError("QEMU not running")
        if mf_switch is not None:
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-lens-mf-switch",
                                     "value": bool(mf_switch)})
        if pos is not None:
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-lens-focus",
                                     "value": max(0, min(1000, int(pos)))})
        if delta:
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-lens-focus-ring",
                                     "value": max(-1000, min(1000, int(delta)))})
        raw = qmp.cmd("qom-get", {"path": "/machine", "property": "zr-lens-focus-state"})
        if self.qmp is not qmp:
            raise GenerationChanged("camera restarted during focus selection")
        # Only the telemetry publisher may update the cached focus.
        return {"focus": json.loads(raw) if isinstance(raw, str) else raw}

    def set_battery(self, pct: int) -> dict:
        pct = int(pct)
        if not 0 <= pct <= 100:
            raise ValueError("battery needs 0..100 %")
        if self.qmp and self.state in ("running", "paused"):
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-battery", "value": f"{pct}{self._battery_suffix}"})
            if self.p2_periph.power_enabled:
                self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-power-control", "value": f"pct={pct}"})
        self.battery_pct = pct
        return {"battery_pct": self.battery_pct}

    def _link(self, qmp, **values) -> None:
        """Remember a simulated connection. A new run starts with nothing connected."""
        if qmp is not None:
            run, links = self._links
            self._links = (self.run_id, {**(links if run == self.run_id else {}), **values})

    def simulation_state(self) -> dict:
        run, links = self._links
        wifi = os.environ.get("ZRUI_WIFI_SIM", "off")
        timecode = os.environ.get("ZRUI_LTC_SIM", "off")
        return {"hdmi": False, "usb": "none", "external_power": False,
                **(links if run == self.run_id else {}),
                "temperatures": dict(self.temperatures),
                "wifi": wifi.split("/")[0].removeprefix("preset=") if wifi_sim.enabled() else "off",
                "timecode": timecode.split(";")[0].removeprefix("fps=") if ltc_sim.enabled() else "off"}

    def set_hdmi(self, params: dict) -> dict:
        qmp = self.qmp if self.state in ("running", "paused") else None
        out = self.p2_periph.hdmi_command(
            qmp, params, rec_active=(self.rec_state in ("recording", "starting")))
        if "attached" in params:
            self._link(qmp, hdmi=bool(params["attached"]))
        return out

    def set_usb(self, params: dict) -> dict:
        qmp = self.qmp if self.state in ("running", "paused") else None
        out = self.p2_periph.usb_command(
            qmp, params, rec_active=(self.rec_state in ("recording", "starting")))
        if "attached" in params:
            self._link(qmp, usb=str(params.get("mode", "data")).lower() if params["attached"] else "none")
        return out

    def _temperature_value(self) -> str:
        return ":".join(f"{self.temperatures[name]:.4f}" for name in TEMPERATURES)

    def set_temperature(self, params: dict) -> dict:
        """Give the camera's sensors other temperatures; the firmware decides what follows."""
        wanted = {name: params[name] for name in TEMPERATURES if name in params}
        if not wanted:
            raise ValueError("Expected processor, wifi, card or sensor")
        low, high = TEMPERATURE_RANGE
        for name, value in wanted.items():
            if type(value) not in (int, float) or not low <= value <= high:
                raise ValueError(f"{name} must be {low:.0f} to {high:.0f} degrees Celsius")
        with self.lock:
            old = dict(self.temperatures)
            self.temperatures.update({name: float(value) for name, value in wanted.items()})
            if self.qmp is not None and self.state in ("running", "paused"):
                try:
                    self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-temperature",
                                             "value": self._temperature_value()})
                except Exception:
                    self.temperatures = old
                    raise
            return dict(self.temperatures)

    def set_power(self, params: dict) -> dict:
        if "thermal_step" in params:
            raise ValueError("thermal_step is gone: give the sensors a temperature with /api/temperature")
        qmp = self.qmp if self.state in ("running", "paused") else None
        unw = int(self.card_state.get("unwritten", 0))
        def _stop_rec() -> None:
            self.handle_key("movie")
        def _poll() -> tuple[bool, int]:
            rec = self._read_rec_state() in ("recording", "starting", "stopping")
            return rec, int(self.card_state.get("unwritten", 0))
        st = self.p2_periph.power_command(
            qmp, params,
            rec_active=(self.rec_state in ("recording", "starting")),
            card_unwritten=unw,
            stop_recording_fn=_stop_rec if qmp is not None else None,
            poll_status_fn=_poll if qmp is not None else None,
        )
        if "pct" in params:
            self.battery_pct = int(params["pct"])
            if qmp is not None:
                qmp.cmd("qom-set", {"path": "/machine", "property": "zr-battery",
                                    "value": f"{self.battery_pct}{self._battery_suffix}"})
        if "external_pd" in params:
            self._link(qmp, external_power=bool(params["external_pd"]))
        return st

    def set_wifi(self, params: dict) -> dict:
        """Simulated Wi-Fi answers; kept for the next start when the camera is off."""
        preset = str(params.get("preset", "off"))
        config = wifi_sim.build_config(preset, str(params.get("band", "both")))
        if self.qmp and self.state in ("running", "paused"):
            self.wifi_sim._qom("zr-wifi-sim", config)
        os.environ["ZRUI_WIFI_SIM"] = config
        return {"preset": preset}

    def set_timecode(self, params: dict) -> dict:
        """Timecode signal (LTC) on the microphone input."""
        fps = str(params.get("fps", "off"))
        extra = {k: params[k] for k in ("tc", "drift_ppm", "level_db", "channel", "mute") if k in params}
        config = ltc_sim.build_config(fps, **extra)
        if self.qmp and self.state in ("running", "paused"):
            self.ltc_sim._qom("zr-ltc-sim", config)
        os.environ["ZRUI_LTC_SIM"] = config
        return {"fps": fps}

    AUDIO_TYPES = ("off", "tone", "noise", "pink", "sweep", "clip", "mix", "speech", "impulse", "ltc")
    # quiet-room level for the still scene: 2 steady meter segments
    STILL_AUDIO = "tone:-36:0:8"

    def set_still_scene(self, on: bool, audio: str | None = None) -> dict:
        """Toggle the still scene at run time (board property zr-still-scene + quiet audio).
        Off restores the default speech simulator unless `audio` names another type."""
        self.still_scene = bool(on)
        if self.qmp and self.state in ("running", "paused"):
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-still-scene", "value": self.still_scene})
        spec = audio or (self.STILL_AUDIO if self.still_scene else "speech:-12:0:8")
        parts = (spec.split(":") + ["", "", ""])[:3]
        self.set_audio(parts[0], float(parts[1]) if parts[1] else None, float(parts[2]) if parts[2] else None)
        return self.still_state()

    def still_state(self) -> dict:
        st: dict = {"still_scene": self.still_scene, "audio_sim": self.audio_sim}
        if self.qmp and self.state in ("running", "paused"):
            try:
                st["model"] = json.loads(self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-still-scene-state"}))
                st["meter"] = json.loads(self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-audio-meter"}))
            except Exception:
                pass
        return st

    def _apply_boot_scene(self, proc) -> bool:
        from scene_loader import resolve_scene_spec
        with self._scene_lock:
            if self.proc is not proc or not self._pending_mountains:
                return False
            resolved = resolve_scene_spec("mountains", self.runs_root / "scene-cache")
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-scene", "value": resolved})
            self._active_scene = resolved
            self._pending_mountains = False
            return True

    def set_scene(self, spec: str, mode: str = "native", max_frames: int = 16) -> dict:
        """Select a synthetic test scene or real media source (PNG/DNG/MOV/R3D/NEV/NZ9RAW1)."""
        from scene_loader import resolve_scene_spec
        with self._scene_lock:
            proc = self.proc
            if self.state == "starting":
                raise RuntimeError("wait for boot to finish before changing the scene")
            resolved = resolve_scene_spec(spec, self.runs_root / "scene-cache", mode=mode,
                                          max_frames=max_frames, active=self._active_scene)
            if self.proc is not proc or self.state == "starting":
                raise RuntimeError("the camera restarted while preparing the scene")
            if self.qmp and self.state in ("running", "paused"):
                self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-scene", "value": resolved})
            self._active_scene = resolved
            self.scene_max_frames = max_frames
            self.scene = spec or "fixture"
            self.scene_mode = mode or "native"
            self._pending_mountains = False
        return self.scene_state()

    def scene_state(self) -> dict:
        from scene_loader import cache_info
        st: dict = {"scene": self.scene, "mode": self.scene_mode, "max_frames": self.scene_max_frames,
                    "cache": cache_info()}
        if self.qmp and self.state in ("running", "paused"):
            try:
                st["model"] = json.loads(self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-scene-state"}))
            except Exception:
                pass
        return st

    def set_faces(self, spec: str) -> dict:
        """Faces the simulated detector finds: off, scene (those the test scene draws), top, mid,
        bottom or x,y,w,h;... (centre and size in 1/1000 of the scene). The camera draws the frames."""
        faces = (spec or "off").strip()
        qmp = self.qmp
        if qmp and self.state in ("running", "paused"):
            qmp.cmd("qom-set", {"path": "/machine", "property": "zr-faces", "value": faces})
            if qmp is not self.qmp:
                raise GenerationChanged("camera restarted during face selection")
        self.faces = faces
        return self.faces_state()

    def faces_state(self) -> dict:
        st: dict = {"faces": self.faces}
        if self.qmp and self.state in ("running", "paused"):
            try:
                st["model"] = json.loads(self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-faces-state"}))
            except Exception:
                pass
        return st

    def set_pdaf(self, target: int | str | None = None) -> dict:
        if target is not None and self.qmp and self.state in ("running", "paused"):
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-pdaf-target", "value": str(target)})
        return self.pdaf_state()

    def set_audio(self, kind: str, level_db: float | None = None, balance: float | None = None) -> dict:
        kind = (kind or "mix").strip().lower()
        if kind not in self.AUDIO_TYPES:
            raise ValueError(f"audio type must be one of {self.AUDIO_TYPES}")
        prev = (self.audio_sim.split(":") + ["", "", "", ""])[:4]
        level = float(level_db) if level_db is not None else float(prev[1] or -12.0)
        bal = max(-1.0, min(1.0, float(balance))) if balance is not None else float(prev[2] or 0.0)
        shift = prev[3] or "8"   # keep the sample alignment (see __init__)
        value = f"{kind}:{level:g}:{bal:g}:{shift}"
        self.audio_sim = value
        if self.qmp and self.state in ("running", "paused"):
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-audio-sim", "value": value})
        return self.audio_state()

    def pdaf_state(self) -> dict:
        """Sample the AF model on demand without polling it on the LCD path."""
        if self.qmp and self.state in ("running", "paused"):
            try:
                raw = self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-pdaf-state"})
                info = json.loads(raw)
                if isinstance(info, dict) and "enabled" in info:
                    fields = ("enabled", "frames", "dma_writes", "stripe_events", "stripe_acks", "contrast_writes",
                              "target_focus", "focus_pos", "defocus", "contrast",
                              "af_state", "af_ready", "af_flags", "m55_cnt", "m55_valid")
                    return {"available": True, **{k: info[k] for k in fields if k in info}}
            except (OSError, RuntimeError, TypeError, ValueError):
                pass
        return {"available": False}

    def histogram_state(self) -> dict:
        """Read only on demand. A missing model is distinct from zero samples."""
        if self.qmp and self.state in ("running", "paused"):
            try:
                raw = self.qmp.cmd("qom-get", {"path": "/machine", "property": "raw-pipeline-state"})
                info = json.loads(raw)
                if "histogram_frames" in info:
                    result = {"available": True, **{k: v for k, v in info.items()
                                                    if k.startswith("histogram_")}}
                    # Count 32-bit bin reads independently of completed image jobs.
                    # Older models lack this property. Keep their engine metrics.
                    try:
                        scene = json.loads(self.qmp.cmd("qom-get", {
                            "path": "/machine", "property": "zr-still-scene-state"}))
                        if isinstance(scene, dict) and "histogram_reads" in scene:
                            result["histogram_reads"] = scene["histogram_reads"]
                    except (ValueError, TypeError, OSError, RuntimeError):
                        pass
                    return result
            except (ValueError, OSError, RuntimeError):
                pass
        return {"available": False}

    def audio_state(self) -> dict:
        if self.qmp and self.state in ("running", "paused"):
            try:
                st = json.loads(self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-audio-sim"}))
                st["meter"] = json.loads(self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-audio-meter"}))
                return st
            except Exception:
                pass
        return {"setting": self.audio_sim}

    def touch_reports(self) -> int | None:
        """Read the live controller. The background status cache refreshes every 500 ms."""
        if not self.qmp or self.state != "running":
            return None
        raw = self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-touch-state"})
        state = json.loads(raw) if isinstance(raw, str) else {}
        return state.get("reports") if state.get("scanning") else None

    TOUCH_REPORT_WAIT_S = 4.0
    # A finger rests on the glass for 80 ms or more. The menus poll the contact and miss a tap
    # that lasts one 16 ms report, which is all a quick click gives on a slow guest.
    TOUCH_TAP_REPORTS = 5

    def _touch_state(self) -> dict:
        raw = self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-touch-state"})
        state = json.loads(raw) if isinstance(raw, str) else raw
        return state if isinstance(state, dict) else {}

    def _touch_delivered(self) -> bool:
        """Wait until the controller has reported the last change to the guest, and before a lift
        until the contact has lasted for a tap.

        The panel samples every 16 ms of guest time and keeps only the newest state. A slow
        guest can therefore lose the end point of a drag, or see up + down as one long touch."""
        if self._touch_mark is None or self.state != "running":
            return True
        deadline = time.monotonic() + self.TOUCH_REPORT_WAIT_S
        if isinstance(self.qmp, QMPClient):
            outer = self.qmp.operation_deadline()
            if outer is not None:
                deadline = min(deadline, outer)
        while True:
            state = self._touch_state()
            reports = state.get("reports", 0)
            if not state.get("scanning") or reports < self._touch_mark:
                return True
            if reports > self._touch_mark and (not self._touch_down
                                               or reports - self._touch_since >= self.TOUCH_TAP_REPORTS):
                return True
            left = deadline - time.monotonic()
            if left <= 0:
                return False
            time.sleep(min(.01, left))  # The panel may report without repainting.

    def set_touch(self, points: str) -> dict:
        """Change the contact. "accepted" is False when the panel is not scanning (boot,
        power save): the model drops that touch and the guest never sees it."""
        if not self.qmp or self.state not in ("running", "paused"):
            raise RuntimeError("QEMU not running")
        val = (points or "").strip()
        down = val not in ("", "up")
        if down:
            self._touch_owner.contact = None
        qmp = self.qmp
        deadline = qmp.operation_deadline() if isinstance(qmp, QMPClient) else None
        if not self._touch_lock.acquire(timeout=-1 if deadline is None else max(0., deadline-time.monotonic())):
            raise TimeoutError("touch queue timeout")
        try:
            if self.qmp is not qmp:
                raise GenerationChanged("camera restarted before touch")
            contact = getattr(self._touch_owner, "contact", None)
            if not down and deadline is not None and contact and contact != (qmp, self._touch_token):
                raise GenerationChanged("touch was superseded before release")
            # Moves may be merged like on the panel. A lift or a new contact must not be.
            delivered = self._touch_delivered() if down != self._touch_down else True
            before = self._touch_state()
            if down:
                self._touch_token = object()
                self._touch_owner.contact = (qmp, self._touch_token)
            try:
                qmp.cmd("qom-set", {"path": "/machine", "property": "zr-touch", "value": val})
            except TimeoutError as exc:
                # A delayed reply is not grounds to send a second input.
                if getattr(exc, "submitted", False) != down:
                    self._touch_token = None
                raise
            if not down:
                self._touch_token = self._touch_owner.contact = None
                if self._touch_down:
                    self._touch_down, self._touch_mark = False, before.get("reports")
            after = self._touch_state()
            if self.qmp is not qmp:
                raise GenerationChanged("camera restarted during touch")
            accepted = not down or (after.get("dropped", 0) == before.get("dropped", 0)
                                    and after.get("scanning") is not False)
            if down and not accepted:
                self._touch_token = None
                self._touch_down, self._touch_mark = False, None
            elif down:
                if not self._touch_down:
                    self._touch_since = before.get("reports", 0)
                self._touch_down, self._touch_mark = True, before.get("reports")
        finally:
            self._touch_lock.release()
        return {"touch": val, "accepted": accepted, **({} if delivered else {"previous_undelivered": True})}

    def release_touch_async(self) -> None:
        """Release only this operation's contact, never a later finger or another run."""
        contact = getattr(self._touch_owner, "contact", None)
        if contact is None:
            return
        self._touch_owner.contact = None
        qmp, token = contact

        def release():
            with self._touch_lock:
                if self.qmp is not qmp or self._touch_token is not token:
                    return
                self._touch_token = None
                try:
                    qmp.cmd("qom-set", {"path": "/machine", "property": "zr-touch", "value": "up"})
                    self._touch_down, self._touch_mark = False, None
                except (RuntimeError, OSError, EOFError) as exc:
                    print(f"zrui: touch release failed: {exc}", file=sys.stderr, flush=True)

        threading.Thread(target=release, name="touch-release", daemon=True).start()

    def handle_card(self, action: str, *, expected: dict | None = None) -> dict:
        with self._media_change(action, expected=expected):
            return self._handle_card_locked(action)

    def _handle_card_locked(self, action: str) -> dict:
        if self._closing:
            raise RuntimeError("the server is shutting down")
        was_running = self.state in ("starting", "running", "paused")
        if action == "eject":
            self.card_inserted = False
            if was_running:
                self.restart()
        elif action == "attach":
            if not self.card_path.is_file():
                create_exfat_card(self.card_path)
            self.card_inserted = True
            if was_running:
                self.restart()
        elif action == "format":
            if was_running:
                self.stop()
            if (self._unreaped is not None and self._unreaped.poll() is None) or card_writer(self.card_path):
                raise RuntimeError("an earlier run still writes this card image, try again when it has ended")
            create_exfat_card(self.card_path)
            unwritten_mark(self.card_path).unlink(missing_ok=True)
            self.card_notice = ""
            self.card_inserted = True
            if was_running:
                self.start()
        else:
            raise ValueError(f"Unknown card action: {action}")
        return {
            "inserted": self.card_inserted,
            "path": str(self.card_path),
            "size_mib": int(self.card_path.stat().st_size // (1024 * 1024)) if self.card_path.is_file() else 0,
        }

    def set_selector_mode(self, mode: str) -> str:
        if mode not in ("photo", "video"):
            raise ValueError("mode must be 'photo' or 'video'")
        qmp = self.qmp
        with qmp.controls() if isinstance(qmp, QMPClient) else nullcontext():
            previous = self.selector57
            self.selector57 = 0 if mode == "photo" else 1
            try:
                self._send_key_body(qmp=qmp)
            except Exception:
                if self.qmp is qmp:
                    self.selector57 = previous
                raise
        return mode

    def set_keys(self, keys: list[str]) -> list[str]:
        invalid = [k for k in keys if k not in KEY_OFFSETS]
        if invalid:
            raise ValueError(f"Unknown key(s): {', '.join(invalid)}")
        with self._key_cv:
            self._queue_keys(set(keys))
            return sorted(self.held_keys)

    def switch_off(self) -> None:
        """Power switch of the body to OFF, with all keys released.

        The firmware then shuts down by itself and QEMU keeps running. Only a
        restart brings the camera back.
        """
        self._reset_keys()
        self.power_switch = False
        try:
            self._send_key_body()
        except Exception as exc:
            self.power_switch = not getattr(exc, "submitted", False)
            raise

    def _reset_keys(self) -> None:
        with self._key_cv:
            if getattr(self, "_lever_timer", None):
                self._lever_timer.cancel()
                self._lever_timer = None
            self.zoom_lever = 0
            self.held_keys.clear()
            self._key_queue.clear()
            self._key_sent = frozenset()
            self._key_changed.clear()
            self._key_active, self._key_error = False, ""
            self.key_reports_sent = 0
            self._key_cv.notify_all()

    def _queue_keys(self, held: set[str]) -> None:
        if not self.qmp or self.state not in ("running", "paused"):
            raise RuntimeError("QEMU not running")
        with self._key_cv:
            end = self.qmp.operation_deadline() if isinstance(self.qmp, QMPClient) else None
            self.held_keys = held
            if not self._key_queue and not getattr(self, "_key_active", False) and self.held_keys:
                self._key_error = ""
            self._key_queue.append((frozenset(self.held_keys), end))
            if not self._key_thread:
                self._key_thread = threading.Thread(target=self._key_worker, daemon=True, name="keys")
                self._key_thread.start()
            self._key_cv.notify_all()

    def _discard_failed_presses(self, rejected: frozenset[str]) -> None:
        # Queued reports are full snapshots. Remove each refused down until
        # its matching up, preserving other contacts and later new presses.
        for i in range(len(self._key_queue)):
            keys, end = self._key_queue[i]
            rejected = rejected & keys
            if not rejected:
                return
            self._key_queue[i] = (keys - rejected, end)
        self.held_keys.difference_update(rejected)

    def wait_keys(self, deadline: float) -> int:
        """Wait for acknowledged reports, including the state already dequeued."""
        with self._key_cv:
            proc = self.proc
            while self._key_queue or self._key_active:
                left = deadline - time.monotonic()
                if left <= 0:
                    raise TimeoutError("key delivery timeout")
                self._key_cv.wait(left)
                if self.proc is not proc:
                    raise GenerationChanged("camera restarted during key delivery")
            if self._key_error:
                raise RuntimeError(f"key delivery failed: {self._key_error}")
            return self.key_reports_sent

    def _guest_ns(self) -> int | None:
        """The small timer property carries the same virtual clock as the RAW pipeline."""
        try:
            raw = self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-timer-state"})
            timer = json.loads(raw)
            return int(timer.get("virtual_ns", timer.get("now_ns")))
        except (AttributeError, OSError, EOFError, ValueError, RuntimeError, TypeError):
            return None

    def _key_worker(self) -> None:
        """Deliver key states in order and keep each one long enough for the camera.

        The firmware samples the keys (REC about every 130 ms while recording), and on a
        loaded Mac the guest runs up to 30x slower than the wall clock, so a click of
        0.3 s could be over before the firmware looked. A key therefore changes again
        only after KEY_MIN_MS of guest time."""
        while True:
            with self._key_cv:
                while not self._key_queue:
                    self._key_cv.wait()
                target, deadline = self._key_queue.popleft()
                proc, qmp = self.proc, self.qmp
                sent, since = self._key_sent, dict(self._key_changed)
                if "full" in target:
                    target = target | {"half"}
                    if "half" not in sent:
                        # First contact now, the full press again as the next item.
                        self._key_queue.appendleft((target, deadline))
                        target = target - {"full"}
                changed = target ^ sent
                if not changed:
                    self._key_cv.notify_all()
                    continue
                self._key_active = True
            error = ""
            now = None
            try:
                # Safety releases outlive an expired caller. A new press
                # includes all queueing and guest waits in its own budget.
                end = deadline if target - sent else None
                with qmp.deadline(end) if end is not None else nullcontext():
                    for k in changed:
                        if k in since:
                            self._wait_guest(since[k], KEY_MIN_MS.get(k, KEY_MIN_MS[""]), proc, end)
                    if "full" in target - sent and "half" in since:
                        self._wait_guest(since["half"], SHUTTER_STAGE_MS, proc, end)
                    if self.proc is not proc or self._key_sent is not sent:
                        continue
                    self._send_key_body(qmp=qmp, target=target)
                now = self._guest_ns()
            except Exception as exc:
                error = str(exc) or type(exc).__name__
                print(f"zrui: key state not delivered: {error}", file=sys.stderr, flush=True)
            finally:
                with self._key_cv:
                    if self.proc is proc:
                        self._key_active = False
                        if error:
                            self._key_error = error
                            # A submitted timeout records target as possibly
                            # delivered in _send_key_body. Retain its release.
                            if self._key_sent is sent and target - sent:
                                self._discard_failed_presses(target - sent)
                        elif self._key_sent is target:
                            self.key_reports_sent = getattr(self, "key_reports_sent", 0) + 1
                            self._key_changed.update(dict.fromkeys(changed, now))
                    self._key_cv.notify_all()

    def _wait_guest(self, since: int | None, ms: int, proc, deadline=None) -> None:
        end = time.monotonic() + (KEY_WAIT_MAX_S if since is not None else .2)
        while self.proc is proc and self.state in ("running", "paused"):
            now = time.monotonic()
            if deadline is not None and now >= deadline:
                raise TimeoutError("key deadline expired before guest delivery")
            with self._key_cv:
                if self.state == "paused":
                    self._key_cv.wait_for(lambda: self.proc is not proc or self.state != "paused",
                                          None if deadline is None else max(0., deadline-now))
                    end += time.monotonic() - now
                    continue
            if now >= end:
                return
            if since is not None:
                guest = self._guest_ns()
                if guest is None or guest - since >= ms * 1_000_000:
                    return
            wake = min(now + .01, end) if since is not None else end
            with self._key_cv:
                self._key_cv.wait_for(lambda: self.proc is not proc or self.state == "paused",
                                      max(0., min(wake, deadline or wake)-time.monotonic()))

    def handle_key(self, key: str | None = None, action: str = "tap",
                   dial: int | None = None, delta: int = 0) -> None:
        if dial is not None:
            self._send_key_body(dial=dial, delta=delta)
            return
        if not key or key not in KEY_OFFSETS:
            raise ValueError(f"Unknown key: {key}")
        if action not in ("down", "tap", "up"):
            raise ValueError(f"Unknown action: {action}")
        with self._key_cv:
            if action != "up":
                self._queue_keys(self.held_keys | {key})
            if action != "down":
                self._queue_keys(self.held_keys - {key})

    def hmp(self, cmd: str) -> str:
        qmp = self.qmp
        if not qmp:
            raise RuntimeError("QEMU not running")
        words = cmd.split()
        if words and words[0] == "qom-get":
            # The UI accepts the short form as well as HMP's explicit path.
            if len(words) == 3 and words[1] == "/machine":
                words.pop(1)
            if len(words) != 2 or words[1].startswith("/"):
                raise ValueError("expected qom-get [/machine] property")
            return str(qmp.cmd("qom-get", {"path": "/machine", "property": words[1]}))
        res = qmp.cmd("human-monitor-command", {"command-line": cmd})
        return str(res or "")

    def screenshot(self) -> dict:
        if not self.run_dir:
            raise RuntimeError("No active run")
        ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        ppm_path = self.run_dir / "screenshots" / f"zr-{ts}.ppm"
        png_path = self.run_dir / "screenshots" / f"zr-{ts}.png"
        # The delivered frame is what a QMP screendump shows, without QEMU writing 3 MB
        # to the disk under its global lock.
        with self.frame_cond:
            w, h, rgb = self.frame_w, self.frame_h, self.frame_rgb
        if rgb:
            ppm_path.write_bytes(f"P6\n{w} {h}\n255\n".encode() + rgb)
        elif self.qmp and self.state in ("running", "paused"):
            self.qmp.cmd("screendump", {"filename": str(ppm_path)})
        else:
            raise RuntimeError("No scanout frame yet")
        subprocess.run(
            ["sips", "-s", "format", "png", str(ppm_path), "--out", str(png_path)],
            check=True,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        try:
            ppm_path.unlink()
        except OSError:
            pass
        return {"file": png_path.name, "path": str(png_path)}

    def _producer_frames(self) -> int:
        raw = getattr(self, "raw_pipeline_state", None) or {}
        if type(raw.get("frames")) is int:
            return raw["frames"]
        sc = getattr(self, "scanout_state", None) or {}
        if type(sc.get("video_frames")) is int:
            return sc["video_frames"]
        return 0

    def _scanout_status(self) -> dict:
        with self.frame_cond:
            serialized = getattr(self, "server_serialized_frames", 0)
            sent = getattr(self, "server_sent_frames", 0)
            shm_skipped = getattr(self, "shm_skipped", 0)
            http_skipped = getattr(self, "http_skipped", 0)
            diag = getattr(self, "diag_capture", None)
            return {
                "boot_id": SERVER_BOOT_ID, "run_id": self.run_id,
                "run_dir": str(self.run_dir) if self.run_dir else "",
                "fps": round(self.fps, 1),
                "seq": self.frame_seq,
                "width": self.frame_w,
                "height": self.frame_h,
                "composed_frames": self.composed_frames,
                "server_serialized_frames": serialized,
                "server_sent_frames": sent,
                "shm_changed": getattr(self, "shm_changed", 0),
                "shm_skipped": shm_skipped,
                "http_skipped": http_skipped,
                "frame_accounting": {
                    "boot_id": SERVER_BOOT_ID,
                    "run_id": self.run_id,
                    "emulator_producer_frames": self._producer_frames(),
                    "composed_scans": self.composed_frames,
                    "server_serialized_frames": serialized,
                    "server_sent_frames": sent,
                    "shm_skipped": shm_skipped,
                    "http_skipped": http_skipped,
                    "diag_capture": diag.summary() if diag is not None else {"enabled": False},
                },
                "frame_history": self.frame_history.stats() if hasattr(self, "frame_history") else {},
                # composed LCD frames/s and age of the last one: a static menu still composes
                # even if the guest is unresponsive. This measures delivery only.
                "composed_fps": self._composed_fps(),
                "composed_age_s": round(time.monotonic() - self.composed_times[-1][0], 1) if self.composed_times else None,
            }

    def check_generation(self, body: dict) -> None:
        if (body.get("boot_id", SERVER_BOOT_ID) != SERVER_BOOT_ID
                or body.get("run_id", self.run_id) != self.run_id
                or body.get("media_generation", self.media_generation) != self.media_generation):
            raise GenerationChanged("stale boot_id, run_id or media_generation")

    def status_dict(self, *, fresh=False, distribution=False) -> dict:
        qmp = self.qmp
        active = self.state in ("running", "paused")
        sample = self._refresh_telemetry(qmp) if fresh and qmp and active else None
        # Startup holds the lifecycle lock during I/O. Passive status calls
        # must remain responsive, including while that I/O is stalled.
        with self._telemetry_lock:
            out = self._status_locked()
            meta = dict(self._telemetry) if self._telemetry else dict(
                boot_id=SERVER_BOOT_ID, run_id=self.run_id, seq=0, start_frame=None, end_frame=None,
                valid=False, error="awaiting QMP telemetry", elapsed_ms=None)
            if (not self.qmp or self.state not in ("running", "paused")
                    or (fresh and (self.qmp is not qmp or sample is None))):
                meta.update(valid=False, error="QMP unavailable or run changed")
            elif meta.get("media_generation", self.media_generation) != self.media_generation:
                meta.update(valid=False, error="card changed since last observation")
            elif sample and not sample["valid"]:
                meta.update(valid=False, error=sample["error"])
            finished = meta.pop("finished", None)
            meta.pop("started", None)
            meta["age_s"] = round(time.monotonic() - finished, 6) if finished is not None else None
            out["telemetry"] = meta
            if not meta.get("valid"):
                out["rec"] = ""
                out["rec_phase"] = "unknown"
                out["preview_health"] = "unknown"
                out["input_ready"] = False
                out["rec_fault"] = "telemetry_unavailable" if self.state == "running" else ""
                out["rec_words"] = {}
                out["preview_fps"] = None
            qmp = self.qmp
        out["ai_cache"] = self.ai.cache_stats()
        out["qmp"] = qmp.stats(distribution=distribution) if isinstance(qmp, QMPClient) else {}
        return out

    def _status_locked(self) -> dict:
        proc = self.proc

        def image_size(path):
            try:
                return path.stat().st_size >> 20
            except OSError:
                return 0

        return {
            "state": self.state,
            "detail": self.detail,
            "firmware_fault": self.firmware_fault if self.state in ("running", "paused") else "",
            # The host codec refused a picture: the take is damaged. An emulator error, not a firmware fault.
            "encoder_fault": self.encoder_fault if self.state in ("running", "paused") else "",
            "graphics_fault": self.graphics_fault if self.state in ("running", "paused") else "",
            "recovery_lens": self.recovery_lens,
            **self._scanout_status(),
            "binary": self.binary,
            "startup_cache": startup_inputs.stats(),
            "startup_errors": self._startup_errors,
            "media_generation": self.media_generation,
            "identity": self.identity,
            "timing": getattr(self, "timing", {}),
            "scan_watch": self.scan_watch.summary() if getattr(self, "scan_watch", None) else {},
            "pid": proc.pid if proc and proc.poll() is None else None,
            "uptime_s": round(time.monotonic() - self.started_at, 1) if self.started_at and self.state in ("starting", "running", "paused") else 0,
            # host seconds this machine has run, with those before its snapshot; boot waits use it
            "settled_s": round(time.monotonic() - self.started_at + self.snapshot.get("ran_s", 0), 1)
            if self.started_at and self.state in ("running", "paused") else 0,
            "held_keys": sorted(self.held_keys),
            "key_reports_sent": self.key_reports_sent,
            "key_error": self._key_error,
            "mode_selector": "photo" if self.selector57 == 0 else "video",
            "zoom_lever": self.zoom_lever,
            "focus": self.focus_state if self.lens_af_active else None,
            "language": "english" if self.english else "japanese",
            "mcu": self.mcu_state,
            "scanout": self.scanout_state,
            "lens": {
                "attached": self.lens_attached,
                "awake": self.lens_state.get("awake", False),
                "frames": self.lens_state.get("frames", 0),
                "last_cmd": self.lens_state.get("last_cmd", 0),
                "seen": self.lens_state.get("seen", {}),
                "name": "10-1000mm f/1 (synthetic)" if self.lens_attached else "None",
            },
            "touch": self.touch_state,
            "battery_pct": self.battery_pct,
            "audio_sim": self.audio_sim,
            "still_scene": self.still_scene,
            "scene": self.scene,
            "simulation": self.simulation_state(),
            "card": {
                "inserted": self.card_inserted,
                "path": str(self.card_path),
                "size_mib": image_size(self.card_path),
                "unwritten_mib": self.card_state.get("unwritten", 0) >> 20 if self.state in ("running", "paused") else 0,
                "problem": (card_problem(self.card_state) if self.state in ("running", "paused") else "")
                           or self.card_notice,
            },
            "sd_card": {
                "inserted": self.sd_inserted,
                "path": str(self.sd_path),
                "size_mib": image_size(self.sd_path),
            },
            "cmdline": " ".join(self.cmdline),
            "preset": self.preset_status,
            "snapshot": self.snapshot,
            "rec": self.rec_state if self.state == "running" else "",
            "rec_phase": getattr(self, "rec_phase", "unknown") if self.state == "running" else "unknown",
            "preview_health": getattr(self, "preview_health", "unknown") if self.state == "running" else "unknown",
            "rec_fault": getattr(self, "rec_fault", "") if self.state == "running" else "",
            "input_ready": bool(getattr(self, "input_ready", False)) if self.state == "running" else False,
            "rec_stop_allowed": bool(getattr(self, "rec_stop_allowed", False)) if self.state == "running" else False,
            "rec_words": dict(getattr(self, "rec_words", {})) if self.state == "running" else {},
            "preview_fps": getattr(self, "preview_fps", None) if self.state == "running" else None,
            "speed_percent": self.speed_percent if self.state in ("running", "paused") else None,
            "speed_limit": self.speed_limit if self.state in ("running", "paused") else 0,
            "boot_mode": self.boot_mode,
            "settings_save": self.save_status,
            "playback": self._playback_status(),
        }

    def set_diag_fault(self, kind: str, value) -> dict:
        with self.lock:
            if not self.qmp or self.state not in ("running", "paused"):
                raise ValueError("Camera is off")
            if kind == "mcu-noise":
                if type(value) is not bool:
                    raise ValueError("Expected boolean enabled")
                old = self.mcu_noise_inject
                self.mcu_noise_inject = value
                try:
                    self._send_key_body()
                except Exception:
                    self.mcu_noise_inject = old
                    raise
                return {"ok": True, "mcu_noise_inject": value}
            raise ValueError("Unknown fault")

    def _qom_json(self, prop: str) -> dict:
        if not self.qmp or self.state not in ("running", "paused"):
            return {}
        try:
            raw = self.qmp.cmd("qom-get", {"path": "/machine", "property": prop})
            if isinstance(raw, str):
                return json.loads(raw)
            return raw if isinstance(raw, dict) else {}
        except Exception:
            return {}

    def _read_u32_safe(self, addr: int) -> int | None:
        try:
            b = self.mem_read(addr, 4)
            return int.from_bytes(b, "little") if len(b) == 4 else None
        except Exception:
            return None

    def parity_diagnostics(self) -> dict:
        """On-demand HW-parity & Live View geometry inspector (zero cost when closed)."""
        if not self.qmp or self.state not in ("running", "paused"):
            return {"running": False, "alerts": [{"level": "warn", "code": "NOT_RUNNING", "message": "Camera is not running."}]}
        props = ("primary-d980-state", "video-raw-transport-state", "video-secondary-sensor-state",
                 "engine1542-state", "raw-pipeline-state", "engine1548-source-state",
                 "engine1548-scanout-state", "lut-lifecycle-state")
        ranges = ((AIControl.SHOOT_STATE_ADDR, 4), (REC_FLAGS_ADDR, 4),
                  (0xA03F0EB6C, 4), (0xA03F0EB78, 4), (0xA04097460, 4),
                  (0xA0409770C, 4), (0xA04097710, 4))
        obs, sample = self._observe(self.qmp, props, ranges)
        d980, vraw, vsec, e1542, rpipe, e1548_src, e1548_sc, lifecycle = (
            obs.qom[p] if isinstance(obs.qom.get(p), dict) else {} for p in props)
        shoot, rec_flags, movie_work, movie_out, codec, r3d_size, r3d_rate = (
            obs.word(*r) if r in obs.memory else None for r in ranges)

        latched = d980.get("latched") or {}
        d980_w = int(latched.get("0x4", 0)) >> 16
        d980_h = int(latched.get("0x8", 0)) >> 16

        lv1_cfg: dict = {}
        for blk in e1542.get("blocks") or ():
            if blk.get("base") in ("0x15423100", 0x15423100):
                lv1_cfg = blk.get("config") or {}
                break
        lv1_w = int(lv1_cfg.get("0x2c", 0) or 0)
        lv1_h = int(lv1_cfg.get("0x30", 0) or 0)
        lv1_src_w = int(lv1_cfg.get("0x18", 0) or 0)
        lv1_src_h = int(lv1_cfg.get("0x1c", 0) or 0)

        units = e1548_src.get("units") or []
        direct = units[1].get("direct", []) if len(units) > 1 else []
        if len(direct) >= 6:
            d1548_w = int(direct[2]) & 0xFFFF
            d1548_h = (int(direct[2]) >> 16) & 0x3FFF
            d1548_x = int(direct[5]) & 0xFFFF
            d1548_y = (int(direct[5]) >> 16) & 0x3FFF
        else:
            d1548_x = d1548_y = d1548_w = d1548_h = 0

        recording = bool(rec_flags is not None and (rec_flags & 0x10))
        alerts: list[dict] = []

        if (not sample["valid"] or not all((d980_w, d980_h, lv1_w, lv1_h, d1548_w, d1548_h,
                                             rpipe, e1548_sc, vraw, vsec))
                or None in (shoot, rec_flags, movie_work, movie_out, codec, r3d_size,
                            r3d_rate)):
            alerts.append({"level": "warn", "code": "INCOMPLETE",
                           "message": sample["error"] or "Missing pipeline or firmware data."})

        # 1. Geometry aspect mismatch check (catches CROP229 wide50/og25 live!)
        if d980_w > 0 and d980_h > 0 and lv1_w > 0 and lv1_h > 0:
            d980_ar = d980_w / d980_h
            lv1_ar = lv1_w / lv1_h
            if d980_ar <= 2.5 and abs(d980_ar - lv1_ar) / lv1_ar > 0.03:
                alerts.append({
                    "level": "error",
                    "code": "ASPECT_MISMATCH",
                    "message": f"D980 ({d980_w}x{d980_h}, AR {d980_ar:.3f}) != LV1 ({lv1_w}x{lv1_h}, AR {lv1_ar:.3f}) — check crop and scaling (CROP229).",
                })
        if lv1_w > 0 and d1548_w > 0 and (lv1_w != d1548_w or lv1_h != d1548_h):
            alerts.append({
                "level": "warn",
                "code": "LV1_1548_MISMATCH",
                "message": f"LV1 output ({lv1_w}x{lv1_h}) != engine1548 direct ({d1548_w}x{d1548_h}).",
            })

        # Busy video output while idle
        if rec_flags is not None and not recording and ((movie_work is not None and 0 < movie_work < 0x80000000) or (movie_out is not None and 0 < movie_out < 0x80000000)):
            alerts.append({
                "level": "error",
                "code": "WORK_OUT_NONZERO",
                "message": f"Movie work={movie_work}, output={movie_out} while idle.",
            })

        # 3. Shooting state 6 (LV restarting / REC dropped)
        if rec_flags is not None and not recording and shoot == 6:
            alerts.append({
                "level": "warn",
                "code": "SHOOT_STATE_6",
                "message": "Shooting state == 6 (LV busy/restarting) — REC presses are dropped by FW.",
            })

        # 4. Pipeline rejects, L0 commit storm, and LUT drops
        rejects = int(rpipe.get("rejects") or 0)
        if rejects > 0:
            alerts.append({
                "level": "warn",
                "code": "RAW_PIPELINE_REJECTS",
                "message": f"raw_pipeline_rejects = {rejects} (check LV1/B0-B2 register consistency).",
            })
        telemetry = all(k in e1548_sc for k in (
            "l0_commits", "l0_commits_per_sec", "l0_commits_peak_per_sec",
            "l0_max_gap_ms", "preview_requests", "preview_scans", "preview_misses"))
        l0_cps = int(e1548_sc.get("l0_commits_per_sec") or 0)
        l0_peak = int(e1548_sc.get("l0_commits_peak_per_sec") or 0)
        l0_gap_ms = int(e1548_sc.get("l0_max_gap_ms") or 0)
        l0_cps_lim = 35 if recording else 15
        l0_peak_lim = 45 if recording else 25
        if l0_cps > l0_cps_lim or l0_peak > l0_peak_lim:
            alerts.append({
                "level": "info",
                "code": "L0_FLUSH_STORM",
                "diagnostic_threshold": True,
                "image_fault": False,
                "message": (
                    f"Diagnostic threshold, not a picture error. Layer 0 requests: last full guest second {l0_cps}/s (limit {l0_cps_lim}), "
                    f"peak since boot {l0_peak}/s (limit {l0_peak_lim}). The camera's real limit is not measured."
                ),
            })
        lut_req = int(e1548_sc.get("preview_requests") or 0)
        lut_scans = int(e1548_sc.get("preview_scans") or 0)
        lut_miss = int(e1548_sc.get("preview_misses") or 0)
        lut_counters = {
            "lut_confirmed_misses": ("LUT_CONFIRMED_MISS", "error"),
            "lut_before_dsp_complete_scans": ("LUT_BEFORE_DSP", "error"),
            "lut_wrong_generation_scans": ("LUT_WRONG_GENERATION", "error"),
            "lut_stale_setting_scans": ("LUT_STALE_SETTING", "error"),
            "lut_transition_misses": ("LUT_TRANSITION_MISS", "warn"),
            "lut_suspected_misses": ("LUT_SUSPECTED_MISS", "warn"),
        }
        for key, (code, level) in lut_counters.items():
            if lifecycle.get(key):
                alerts.append({"level": level, "code": code, "message": f"Since boot: {key} = {lifecycle[key]}."})
        if not telemetry or not lut_counters.keys() <= lifecycle.keys():
            if not any(a["code"] == "INCOMPLETE" for a in alerts):
                alerts.append({"level": "warn", "code": "INCOMPLETE",
                               "message": "Missing scanout or LUT lifecycle counters."})
        if lut_req > 0 and lut_miss > 0 and not lifecycle:
            alerts.append({
                "level": "warn",
                "code": "LUT_DROPS",
                "message": f"Since boot: {lut_miss} scanouts without a matching recent LUT. Possible drops, including LUT transitions.",
            })

        # 4b. The scan supervisor keeps single bad scans that no GUI picture shows.
        watch = getattr(self, "scan_watch", None)
        scans = watch.report(limit=16) if watch else {}
        latest = (watch.summary().get("last_incident") if watch else None) or {}
        if latest:
            where = f"scan {latest['first_scan']}" if latest["first_scan"] else "between two polls"
            alerts.append({
                "level": latest["severity"], "code": "LCD_SCAN_INCIDENT",
                "message": f"Latest: {latest['type']} {latest['kind']}, {latest['scans']} "
                           f"{'event' if latest['kind'] in scan_watch.EVENTS else 'scan'}(s) from {where}. "
                           f"Details: /api/diag/scans and lcd-incidents.jsonl of the run.",
            })
        if scans.get("host_loss", {}).get("pictures"):
            alerts.append({
                "level": "info", "code": "HOST_LOSS", "image_fault": False,
                "message": f"This host did not read {scans['host_loss']['pictures']} LCD pictures. "
                           "Not a camera error; the scans themselves were supervised.",
            })
        if (getattr(self, "timing", None) or {}).get("mismatch"):
            alerts.append({"level": "error", "code": "TIMING_MISMATCH", "message": "; ".join(self.timing["mismatch"])})

        # 5. Active fault injection notice
        if self.mcu_noise_inject:
            alerts.append({
                "level": "warn",
                "code": "MCU_NOISE_ACTIVE",
                "message": "Simulating noisy idle key inputs.",
            })

        if not alerts:
            alerts.append({"level": "ok", "code": "PARITY_OK", "message": "Geometry, LV1/1548, WORK/OUT, and shooting state look consistent."})

        return {
            "running": True,
            "telemetry": sample,
            "lut_lifecycle": {key: value for key, value in lifecycle.items() if key not in ("slots", "events")},
            "scan_watch": scans,
            "timing": getattr(self, "timing", {}),
            "mcu_noise_inject": self.mcu_noise_inject,
            "alerts": alerts,
            "geometry": {
                "d980": {"w": d980_w, "h": d980_h},
                "vraw": {"w": vraw.get("width", 0), "h": vraw.get("height", 0), "epoch": vraw.get("decoded_epoch", 0)},
                "vsec": {"route": vsec.get("route", False), "w": vsec.get("width", 0), "h": vsec.get("height", 0), "epoch": vsec.get("epoch", 0)},
                "lv1": {"src_w": lv1_src_w, "src_h": lv1_src_h, "w": lv1_w, "h": lv1_h, "sx": lv1_cfg.get("0x10"), "sy": lv1_cfg.get("0x14")},
                "e1548_direct": {"x": d1548_x, "y": d1548_y, "w": d1548_w, "h": d1548_h},
                "lcd": {
                    "w": self.frame_w, "h": self.frame_h,
                    "frames": e1548_sc.get("frames", 0), "raw_frames": rpipe.get("frames", 0),
                    "rejects": rejects,
                    "has_telemetry": telemetry,
                    "l0_commits": e1548_sc.get("l0_commits", 0),
                    "l0_cps": l0_cps, "l0_peak": l0_peak, "l0_gap_ms": l0_gap_ms,
                    "lut_req": lut_req, "lut_scans": lut_scans, "lut_miss": lut_miss,
                },
            },
            "fw": {
                "shoot_state": shoot,
                "recording": recording,
                "rec_flags": hex(rec_flags) if rec_flags is not None else None,
                "movie_work": movie_work,
                "movie_out": movie_out,
                "codec": codec,
                "r3d_size": r3d_size,
                "r3d_rate": r3d_rate,
            },
        }

    def _collect_inspector_meta(self) -> dict:
        """Collect lightweight QOM display/LUT/sync metadata only when inspector is recording."""
        q = self.qmp
        if not q or self.state != "running":
            return {}
        props = ("engine1548-scanout-state", "engine1548-sync-state", "lut-lifecycle-state")
        obs, sample = self._observe(q, props)
        return {"scanout": obs.qom.get(props[0], {}), "sync": obs.qom.get(props[1], {}),
                "lut_lifecycle": obs.qom.get(props[2], {}), "telemetry": sample}

    def inspector_configure(self, body: dict) -> dict:
        props = {"strict_display": "engine1548-strict-display-model",
                 "cache_coherency": "cache-coherency-model",
                 "cache_strict": "cache-coherency-strict",
                 "timing_fault": "timing-fault-config"}
        for key in (*props, "enabled", "paused", "clear", "capacity"):
            expected = str if key == "timing_fault" else int if key == "capacity" else bool
            if key in body and type(body[key]) is not expected:
                raise ValueError(f"Invalid inspector option: {key}")
        for key, prop in props.items():
            if key not in body:
                continue
            if not self.qmp or self.state not in ("running", "paused"):
                raise ValueError("Camera is off")
            self.qmp.cmd("qom-set", {"path": "/machine", "property": prop, "value": body[key]})
        return self.inspector.configure(
            enabled=body.get("enabled"),
            paused=body.get("paused"),
            capacity=body.get("capacity"),
            clear=bool(body.get("clear", False)),
        )

    def inspector_export(self, seq: int | None = None, compare_seq: int | None = None) -> dict | None:
        with self.frame_cond:
            extra: dict = {"run_id": self.run_id, "boot_id": SERVER_BOOT_ID, "state": self.state}
            q, inspector = self.qmp, self.inspector
        if q and self.state == "running":
            props = {"timing_fault": "timing-fault-state", "cache_coherency": "cache-coherency-state",
                     "sync": "engine1548-sync-state", "lut_lifecycle": "lut-lifecycle-state"}
            obs, sample = self._observe(q, list(props.values()))
            extra.update({key: obs.qom.get(prop) for key, prop in props.items()})
            extra["telemetry"] = sample
        return inspector.export_bundle(seq=seq, compare_seq=compare_seq, extra_state=extra)

    def bug_bundle(self) -> dict:
        """One-click diagnostic snapshot for Codex / Antigravity bug tracking."""
        _, err_lines = self.stderr_log.since(0)
        return {
            "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "parity": self.parity_diagnostics(),
            "status": self.status_dict(),
            "stderr_tail": err_lines[-80:],
        }

    def _playback_status(self) -> dict:
        w5 = self.wave5_state or {}
        out: dict = {
            "active": False,
            "decode_model": bool(w5.get("decode_model", False)),
            "codec": None,
            "frame": 0,
            "width": 0,
            "height": 0,
            "fps": None,
            "time_s": None,
        }
        for inst in w5.get("instances") or ():
            if inst.get("created") and inst.get("is_dec"):
                mode = inst.get("codec_mode")
                codec = "hevc" if mode == 0 else ("h264" if mode == 2 else f"mode-{mode}")
                frames = int(inst.get("pictures") or 0)
                w = int(inst.get("display_width") or inst.get("width") or 0)
                h = int(inst.get("display_height") or inst.get("height") or 0)
                fps_n = int(inst.get("fps_n") or 0)
                fps_d = int(inst.get("fps_d") or 0)
                fps = round(fps_n / fps_d, 3) if fps_n > 0 and fps_d > 0 else None
                time_s = round(frames / fps, 2) if fps and fps > 0 else None
                out.update(active=True, codec=codec, frame=frames, width=w, height=h, fps=fps, time_s=time_s)
                break
        return out

    def _composed_fps(self) -> float:
        ts = list(self.composed_times)
        if len(ts) < 2 or time.monotonic() - ts[-1][0] > 5.0:
            return 0.0
        (t0, n0), (t1, n1) = ts[0], ts[-1]
        return round((n1 - n0) / (t1 - t0), 1) if t1 > t0 else 0.0


def list_instances() -> list[dict]:
    """Every zrui server and nikon QEMU on this Mac (also other checkouts/sessions)."""
    out = subprocess.run(["ps", "-axo", "pid=,ppid=,etime=,%cpu=,rss=,command="],
                         capture_output=True, text=True).stdout
    rows = []
    me = os.getpid()
    for line in out.splitlines():
        parts = line.split(None, 5)
        if len(parts) < 6:
            continue
        pid, ppid, etime, cpu, rss, cmd = parts
        kind = None
        if "zrui/server.py" in cmd or ("server.py" in cmd and "zrui" in cmd):
            kind = "zrui"
        elif "qemu-system-aarch64" in cmd and "nikon-" in cmd:
            kind = "qemu"
        if not kind:
            continue
        info = dict(pid=int(pid), ppid=int(ppid), elapsed=etime, cpu=float(cpu), rss_mib=int(rss) // 1024,
                    kind=kind, this=int(pid) == me, orphan=int(ppid) == 1 and kind == "qemu")
        m = re.search(r"-kernel (\S+)", cmd)
        if m:
            info["firmware"] = Path(m.group(1)).name
        m = re.search(r"--runs-dir (\S+)", cmd) or re.search(r"qmp\.sock", cmd) and re.search(r"unix:(\S+)/qmp\.sock", cmd)
        if m:
            info["where"] = m.group(1)
        m = re.search(r"--port (\d+)", cmd)
        if m:
            info["port"] = int(m.group(1))
        if kind == "zrui":
            rd = Path(info.get("where") or "/tmp/zr-gui")
            try:
                sj = json.loads((rd / "server.json").read_text())
                if sj.get("pid") == int(pid):
                    info["url"] = sj.get("url")
            except (OSError, ValueError):
                pass
        info["command"] = cmd[:300]
        rows.append(info)
    # mark QEMUs owned by this server
    for r in rows:
        r["mine"] = r["this"] or r["ppid"] == me
    return rows


def kill_instance(pid: int) -> dict:
    rows = {r["pid"]: r for r in list_instances()}
    r = rows.get(pid)
    if not r:
        raise ValueError(f"pid {pid} is not a zrui server or nikon QEMU")
    if r["this"]:
        raise ValueError("refusing to kill this zrui server itself (use Power Off)")
    if not r.get("mine") and os.environ.get("ZRUI_ALLOW_KILL_FOREIGN") != "1":
        raise ValueError(f"refusing to kill pid {pid}: it belongs to another zrui/session "
                         "(set ZRUI_ALLOW_KILL_FOREIGN=1 to override)")
    command = subprocess.run(["ps", "-ww", "-p", str(pid), "-o", "command="], capture_output=True, text=True).stdout
    card = re.search(r"file\.filename=(.*?),file\.cache", command)
    wait = CardWait(card and card[1].replace(",,", ","), 3.0)
    os.kill(pid, signal.SIGTERM)
    while wait():
        time.sleep(0.1)
        try:
            os.kill(pid, 0)
        except OSError:
            return {"killed": pid, "signal": "TERM"}
    os.kill(pid, signal.SIGKILL)
    return {"killed": pid, "signal": "KILL"}


def reap_with_parent(child: int | subprocess.Popen, marker: str = "", card=None, runs_root=None) -> None:
    """QEMU must not outlive this server (SIGKILL, crash, closed terminal): a tiny
    detached shell sees EOF on server death. A normal child exit disarms it.
    The child is signalled only if its command line still contains `marker` (this
    run's QMP socket path), so a recycled pid of another session's QEMU is never hit."""
    proc = child if isinstance(child, subprocess.Popen) else None
    if proc is not None:
        child = proc.pid
    guard = ""
    if marker:
        q = shlex.quote(marker)
        guard = f'ps -ww -p {child} -o command= 2>/dev/null | grep -qF -- {q} || exit 0; '
    # A CFE exchange does not change argv. At parent death, locate this
    # child's active writer marker in the only directory allowed for swaps.
    locate = ""
    if runs_root is not None:
        root = shlex.quote(str(runs_root))
        locate = (f'for mark in {root}/*.unwritten {root}/.*.unwritten; do '
                  '[ -f "$mark" ] && [ ! -L "$mark" ] || continue; '
                  'owner=; IFS= read -r owner < "$mark"; '
                  f'[ "$owner" = "{child}" ] || continue; '
                  'image=${mark%.unwritten}; break; done; ')
    writing = '[ -e "$image.unwritten" ]' if card else "false"
    changed = '$(stat -c %Y "$image" 2>/dev/null || stat -f %m "$image" 2>/dev/null)'
    script = ("read done && exit 0; "
              f"{guard}kill -TERM {child} 2>/dev/null; sleep 3; "
              f"kill -0 {child} 2>/dev/null || exit 0; image={shlex.quote(str(card))}; {locate}"
              f"n=0; t=; while {writing} && kill -0 {child} 2>/dev/null && [ $n -lt {CARD_WRITE_STALL_S:.0f} ]; do "
              f'sleep 1; n=$((n+1)); u={changed}; [ "$u" = "$t" ] || n=0; t=$u; done; '
              f"{guard}kill -KILL {child} 2>/dev/null")
    try:
        watcher = subprocess.Popen(["/bin/sh", "-c", script], stdin=subprocess.PIPE,
                                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        def disarm():
            while watcher.poll() is None:
                if proc is not None:
                    if proc.poll() is not None:
                        break
                else:
                    try:
                        os.kill(child, 0)
                    except ProcessLookupError:
                        break
                time.sleep(0.1)
            watcher.communicate(b"done\n")

        threading.Thread(target=disarm, daemon=True).start()
    except OSError as e:
        print(f"zrui: no QEMU reaper: {e}", file=sys.stderr)


# Timer polls of an open (possibly forgotten) tab; they do not keep an instance alive.
# /api/frame does: app.js only long-polls frames while the tab is visible.
PASSIVE_PATHS = {"/api/status", "/api/logs", "/api/instances", "/api/presets", "/api/presets/menu"}
IDLE_MIN = float(os.environ.get("ZRUI_IDLE_MIN", "30"))


def idle_watchdog(machine, shutdown) -> None:
    """Shut zrui + QEMU down after ZRUI_IDLE_MIN minutes without real use (0 = never)."""
    if IDLE_MIN <= 0:
        return
    def loop():
        while True:
            time.sleep(30)
            idle = time.time() - machine.last_activity
            if idle > IDLE_MIN * 60:
                print(f"zrui: idle {idle / 60:.0f} min (ZRUI_IDLE_MIN={IDLE_MIN:g}), shutting down",
                      flush=True)
                shutdown(None, None)
                return
    threading.Thread(target=loop, daemon=True).start()


def make_handler(machine: ZRNativeMachine):
    ai = machine.ai
    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt, *args):
            return  # quiet HTTP access log

        def _send_json(self, obj: dict, code: int = 200) -> None:
            data = json.dumps(obj).encode("utf-8")
            try:
                self.send_response(code)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(data)
            except (BrokenPipeError, ConnectionResetError):
                self.close_connection = True  # cancelled long poll

        def _read_json(self) -> dict:
            length = int(self.headers.get("Content-Length", "0"))
            raw = self.rfile.read(length) if length > 0 else b"{}"
            return json.loads(raw.decode("utf-8"))

        def _serve_file(self, path: Path, ctype: str) -> None:
            if not path.is_file():
                self.send_error(HTTPStatus.NOT_FOUND)
                return
            data = path.read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            parsed = urlparse(self.path)
            p = parsed.path
            qs = parse_qs(parsed.query)
            if p not in PASSIVE_PATHS:
                machine.last_activity = time.time()

            if p in ("/", "/index.html"):
                return self._serve_file(WEB_DIR / "index.html", "text/html; charset=utf-8")
            if p == "/style.css":
                return self._serve_file(WEB_DIR / "style.css", "text/css; charset=utf-8")
            if p == "/camera.css":
                return self._serve_file(WEB_DIR / "camera.css", "text/css; charset=utf-8")
            if p in ("/app.js", "/lcd-worker.js"):
                return self._serve_file(WEB_DIR / p[1:], "application/javascript; charset=utf-8")

            if p == "/api/pdaf":
                return self._send_json(machine.pdaf_state())
            if p == "/api/histogram":
                return self._send_json(machine.histogram_state())
            if p == "/api/status":
                try:
                    if "after_composed" in qs:
                        after = int(qs["after_composed"][0])
                        wait = min(5., max(0., float(qs.get("wait_s", ["0.25"])[0])))
                        with machine.frame_cond:
                            run = qs.get("run_id", [machine.run_id])[0]
                            boot = qs.get("boot_id", [SERVER_BOOT_ID])[0]
                            machine.frame_cond.wait_for(
                                lambda: machine.composed_frames > after or machine.run_id != run
                                or SERVER_BOOT_ID != boot or machine._stop_evt.is_set(), timeout=wait)
                    return self._send_json(machine.status_dict(fresh=qs.get("fresh") == ["1"],
                                                               distribution=qs.get("stats") == ["1"]))
                except ValueError as exc:
                    return self._send_json({"error": str(exc)}, 400)
            if p == "/api/test/sd-fault":
                return self._send_json(machine.sd_fault.status())
            if p == "/api/test/cfe-media":
                return self._send_json(machine.sd_fault.cfe({}))
            if p == "/api/scene":
                return self._send_json(machine.scene_state())
            if p == "/api/faces":
                return self._send_json(machine.faces_state())
            if p == "/api/audio":
                return self._send_json(machine.audio_state())
            if p == "/api/still":
                return self._send_json(machine.still_state())
            if p == "/api/card-capacity" and os.environ.get("ZRUI_CARD_DIAG", "0") not in ("", "0"):
                try:
                    return self._send_json(machine.card_capacity(
                        *(int(qs[k][0]) if k in qs else d for k, d in (("rate", None), ("files", 1), ("overhead", 0)))))
                except Exception as e:  # noqa: BLE001
                    return self._send_json({"error": str(e)}, 500)
            if p == "/api/card/sync":
                # For readers of the image file: returns when it holds everything the camera has written.
                try:
                    if machine.media_generation % 2:
                        raise RuntimeError("card exchange in progress")
                    return self._send_json(machine.card_sync())
                except Exception as e:  # noqa: BLE001
                    return self._send_json({"error": str(e)}, 503)
            if p in ("/api/clips", "/api/photos"):
                from card_clips import list_for_machine
                try:
                    out = list_for_machine(machine, p.rsplit("/", 1)[1], SERVER_BOOT_ID)
                except Exception as e:
                    return self._send_json({"card": str(machine.card_path), "error": str(e)}, 500)
                return self._send_json(out)
            if p.startswith(("/api/photo/", "/api/clip/")):
                # GET /api/photo/DCIM/100NIKON/DSC_0001.JPG -> the file bytes from the card
                from card_clips import card_present, read_file
                name = urllib.parse.unquote(p.split("/", 3)[3])
                run, card = machine.run_id, machine.card_path
                media = machine._media_identity()
                is_sd = name.lower().startswith("microsd/")
                if is_sd:
                    card, name = machine.sd_path, name[len("microsd/"):]

                def current_card():
                    return run == machine.run_id and not media[0] % 2 and media == machine._media_identity()

                try:
                    if not card_present(machine, is_sd):
                        raise RuntimeError("card not inserted")
                    machine.card_sync()
                    if not current_card():
                        raise RuntimeError("camera or card changed")
                    from card_clips import VIDEO, VirtualExfatFile
                    if name.upper().endswith(VIDEO):
                        clip = VirtualExfatFile(Path(card), name)
                        try:
                            if not current_card():
                                raise RuntimeError("camera or card changed")
                            self.send_response(200)
                            self.send_header("Content-Type", "application/octet-stream")
                            self.send_header("Content-Length", str(clip.size))
                            filename = urllib.parse.quote(Path(name).name)
                            self.send_header("Content-Disposition", f"attachment; filename*=UTF-8''{filename}")
                            self.end_headers()
                            block = 1024 * 1024
                            for pos in range(0, clip.size, block):
                                length = min(block, clip.size - pos)
                                data = clip.read_at(pos, length)
                                if len(data) != length or not current_card():
                                    self.close_connection = True
                                    return
                                self.wfile.write(data)
                        except (OSError, ValueError):
                            self.close_connection = True
                        finally:
                            clip.close()
                        return
                    data = read_file(card, name)
                    if not current_card():
                        raise RuntimeError("camera or card changed")
                except Exception as e:  # noqa: BLE001
                    return self._send_json({"error": str(e)}, 404)
                ctype = "image/jpeg" if name.upper().endswith(".JPG") else "application/octet-stream"
                self.send_response(200)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)
                return
            if p == "/api/ai/state":
                return self._send_json(ai.state())
            if p == "/api/settings":
                saved = sorted((machine.runs_root / "nor-saved").glob("*.nor"))
                return self._send_json({
                    "save": machine.save_status,
                    "nor_log": str(machine.nor_log),
                    "nor_bytes": machine.nor_log.stat().st_size if machine.nor_log.exists() else 0,
                    "ncset_saved": [str(x) for x in sorted((machine.runs_root / "ncset-saved").glob("*.BIN"))],
                    "saved": [str(x) for x in saved]})
            if p == "/api/instances":
                return self._send_json({"instances": list_instances()})
            if p == "/api/presets":
                return self._send_json({k: v.get("description", "") for k, v in load_presets().items()})
            if p == "/api/presets/menu":
                return self._send_json({"menu": preset_menu()})
            if p == "/api/ai/screenshot.png":
                try:
                    data = ai.screenshot_png(int(qs.get("scale", ["1"])[0]))
                except Exception as exc:
                    return self._send_json({"error": str(exc)}, 409)
                self.send_response(200)
                self.send_header("Content-Type", "image/png")
                self.send_header("Content-Length", str(len(data)))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(data)
                return

            if p == "/api/diag/parity":
                return self._send_json(machine.parity_diagnostics())
            if p == "/api/diag/scans":
                try:
                    since = int(qs["since_scan"][0]) if "since_scan" in qs else None
                except ValueError:
                    return self._send_json({"error": "invalid scan number"}, 400)
                watch = machine.scan_watch
                if qs.get("fresh") == ["1"]:
                    machine._poll_scans(machine.qmp)
                if watch is None:
                    return self._send_json({"schema": 1, "available": False, "incidents": []})
                return self._send_json(dict(watch.report(since, limit=512), boot_id=SERVER_BOOT_ID,
                                            http_skipped=machine.http_skipped, timing=machine.timing))
            if p == "/api/diag/capture":
                diag = getattr(machine, "diag_capture", None)
                report = diag.report() if diag is not None else {"enabled": False, "history": [], "gap_records": [], "gap_triples": []}
                return self._send_json({
                    **report,
                    "frame_accounting": machine._scanout_status()["frame_accounting"],
                })
            if p == "/api/diag/inspector/status":
                with machine.frame_cond:
                    inspector, run_id, qmp = machine.inspector, machine.run_id, machine.qmp
                status = dict(inspector.status(), boot_id=SERVER_BOOT_ID, run_id=run_id)
                props = ("engine1548-scanout-state", "cache-coherency-state")
                obs, status["telemetry"] = machine._observe(qmp, props)
                status["strict"] = obs.qom.get(props[0], {}).get("strict_display_model")
                status["cache"] = obs.qom.get(props[1], {}).get("enabled")
                return self._send_json(status)
            if p == "/api/diag/inspector/frame":
                seq_s = qs.get("seq", [None])[0]
                view = qs.get("view", ["composed"])[0]
                seq_v = int(seq_s) if seq_s is not None and seq_s != "" else None
                with machine.frame_cond:
                    inspector, run_id = machine.inspector, machine.run_id
                if seq_v is None:
                    frames = inspector.status()["frames"]
                    if not frames:
                        return self.send_error(HTTPStatus.NOT_FOUND)
                    seq_v = frames[-1]["seq"]
                res = inspector.get_frame_rgb(seq=seq_v, view=view)
                if res is None:
                    return self.send_error(HTTPStatus.NOT_FOUND)
                w, h, rgb = res
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(rgb)))
                self.send_header("X-Frame-Width", str(w))
                self.send_header("X-Frame-Height", str(h))
                self.send_header("X-Frame-Boot", SERVER_BOOT_ID)
                self.send_header("X-Frame-Run", run_id)
                self.send_header("X-Frame-Seq", str(seq_v))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(rgb)
                return
            if p == "/api/diag/inspector/diff":
                a_s = qs.get("a", [None])[0]
                b_s = qs.get("b", [None])[0]
                gain = max(1, min(16, int(qs.get("gain", ["4"])[0])))
                fmt = qs.get("format", ["rgb"])[0]
                if not a_s or not b_s:
                    return self._send_json({"error": "a and b seq required"}, 400)
                with machine.frame_cond:
                    inspector, run_id = machine.inspector, machine.run_id
                res = inspector.compute_diff(int(a_s), int(b_s), gain=gain)
                if res is None:
                    return self.send_error(HTTPStatus.NOT_FOUND)
                w, h, rgb, stats = res
                if fmt == "json":
                    return self._send_json(dict(stats, boot_id=SERVER_BOOT_ID, run_id=run_id))
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(rgb)))
                self.send_header("X-Frame-Width", str(w))
                self.send_header("X-Frame-Height", str(h))
                self.send_header("X-Frame-Boot", SERVER_BOOT_ID)
                self.send_header("X-Frame-Run", run_id)
                self.send_header("X-Frame-Seq", str(int(b_s)))
                self.send_header("X-Diff-Changed", str(stats["changed_pixels"]))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(rgb)
                return
            if p == "/api/diag/inspector/export":
                seq_s = qs.get("seq", [None])[0]
                cmp_s = qs.get("compare", [None])[0]
                seq_v = int(seq_s) if seq_s else None
                cmp_v = int(cmp_s) if cmp_s else None
                bundle_obj = machine.inspector_export(seq=seq_v, compare_seq=cmp_v)
                if bundle_obj is None:
                    return self._send_json({"error": "no frame in inspector buffer"}, 404)
                bundle = json.dumps(bundle_obj, indent=2).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(bundle)))
                self.send_header("Content-Disposition", 'attachment; filename="zr-frame-repro.json"')
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(bundle)
                return
            if p == "/api/diag/bundle":
                bundle = json.dumps(machine.bug_bundle(), indent=2).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json; charset=utf-8")
                self.send_header("Content-Length", str(len(bundle)))
                if qs.get("download", ["0"])[0] == "1":
                    self.send_header("Content-Disposition", 'attachment; filename="zr-bug-bundle.json"')
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(bundle)
                return
            if p == "/api/logs":
                kind = qs.get("kind", ["stderr"])[0]
                after = int(qs.get("after", ["0"])[0])
                buf = machine.serial_log if kind == "serial" else machine.stderr_log
                seq, lines = buf.since(after)
                return self._send_json({"seq": seq, "lines": lines})

            if p == "/api/frame":
                try:
                    after = int(qs.get("after", ["0"])[0])
                except ValueError:
                    return self._send_json({"error": "invalid frame sequence"}, 400)
                requested = qs.get("ordered") == ["1"]
                diag_req = qs.get("diag") == ["1"]
                diag = getattr(machine, "diag_capture", None)
                if diag_req and diag is not None and not diag.enabled:
                    diag.configure(enabled=True)
                def generation_changed():
                    return (("boot_id" in qs and qs["boot_id"] != [SERVER_BOOT_ID]) or
                            ("run_id" in qs and qs["run_id"] != [machine.run_id]) or
                            ("media_generation" in qs and qs["media_generation"] !=
                             [str(getattr(machine, "media_generation", 0))]))
                with machine.frame_cond:
                    machine.frame_cond.wait_for(
                        lambda: (machine.frame_seq > after and machine.frame_rgb)
                        or (requested and generation_changed()), timeout=0.8)
                    stale = requested and generation_changed()
                    seq, rgb = machine.frame_seq, machine.frame_rgb
                    run_id = machine.run_id
                    media = getattr(machine, "media_generation", 0)
                    composed = machine.composed_frames
                    w, h, fps = machine.frame_w, machine.frame_h, machine.fps
                    history = getattr(machine, "frame_history", None)
                    ordered = bool(requested and history and history.enabled and media % 2 == 0)
                    if ordered and not stale:
                        saved = history.next_after(after, media)
                        if saved:
                            seq, w, h, rgb, composed = saved
                    if 0 < after < seq - 1 and rgb and not stale:
                        missed_http = seq - after - 1
                        machine.http_skipped = getattr(machine, "http_skipped", 0) + missed_http
                        if diag is not None and diag.enabled:
                            diag.record_gap(after + 1, seq - 1, "http", missed=missed_http)
                    serialized_cnt = getattr(machine, "server_serialized_frames", 0)
                    sent_cnt = getattr(machine, "server_sent_frames", 0)
                    shm_skipped_cnt = getattr(machine, "shm_skipped", 0)
                    http_skipped_cnt = getattr(machine, "http_skipped", 0)
                    producer_cnt = machine._producer_frames()
                    # A sequence alone can refer to an entirely different
                    # camera if a new server has reused this port.
                    same = (qs.get("if_seq") == [str(seq)] and qs.get("run_id") == [run_id]
                            and qs.get("boot_id") == [SERVER_BOOT_ID] and not generation_changed()
                            and media % 2 == 0)
                if stale:
                    return self._send_json({"error": "stale frame generation", "stale": True}, 409)
                if same or seq <= after or not rgb:
                    rgb = b""
                self.send_response(200 if rgb else 204)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(rgb)))
                self.send_header("X-Frame-Run", run_id)
                self.send_header("X-Frame-Boot", SERVER_BOOT_ID)
                self.send_header("X-Frame-Media", str(media))
                if requested:
                    self.send_header("X-Frame-Ordered", "1" if ordered else "0")
                self.send_header("X-Frame-Composed", str(composed))
                self.send_header("X-Frame-Seq", str(seq))
                self.send_header("X-Frame-Width", str(w))
                self.send_header("X-Frame-Height", str(h))
                self.send_header("X-Frame-Fps", f"{fps:.1f}")
                self.send_header("X-Frame-Producer", str(producer_cnt))
                self.send_header("X-Frame-Serialized", str(serialized_cnt))
                self.send_header("X-Frame-Sent", str(sent_cnt + (1 if rgb else 0)))
                self.send_header("X-Frame-Shm-Skipped", str(shm_skipped_cnt))
                self.send_header("X-Frame-Http-Skipped", str(http_skipped_cnt))
                if diag is not None and diag.enabled:
                    self.send_header("X-Frame-Diag", "1")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                if rgb:
                    try:
                        self.wfile.write(rgb)
                        with machine.frame_cond:
                            machine.server_sent_frames = getattr(machine, "server_sent_frames", 0) + 1
                            sent_now = machine.server_sent_frames
                        if diag is not None and diag.enabled:
                            diag.record_frame(seq=seq, composed=composed, stage="sent",
                                              serialized=serialized_cnt, sent=sent_now)
                    except (BrokenPipeError, ConnectionResetError):
                        self.close_connection = True  # client invalidated an in-flight frame
                return

            self.send_error(HTTPStatus.NOT_FOUND)

        def _ai_operation(self, p, body):
            op = p[len("/api/ai/"):]
            hold = float(body["hold"]) if body.get("hold") is not None else None
            if op == "press":
                return self._send_json(ai.press(str(body["key"]), hold))
            if op == "navigate":
                keys = body.get("keys") or []
                if isinstance(keys, str):
                    keys = [k for k in keys.replace(" ", ",").split(",") if k]
                return self._send_json(ai.navigate([str(k) for k in keys], hold))
            if op == "mode":
                return self._send_json(ai.mode(str(body.get("mode", "photo"))))
            if op == "shutter":
                # P11/photo2: {"wait_file": 60} also waits (up to N s) for the new photo file(s) on the card.
                wait_file = float(body.get("wait_file", 0) or 0)
                r = ai.shutter_and_wait(bool(body.get("full", True)), hold or 0.6, wait_file,
                                        half_first=body.get("half_first"))
                return self._send_json(r)
            if op == "photo_series" or op == "photo-series":
                return self._send_json(ai.photo_series(
                    int(body.get("count", 5)),
                    float(body.get("hold", 0.3)),
                    float(body.get("wait_file", 90.0)),
                    float(body.get("gap", 1.5)),
                ))
            if op == "record":
                return self._send_json(ai.record(str(body.get("action", "toggle")),
                                                 body.get("seconds")))
            if op == "touch":
                return self._send_json(ai.touch(int(body["x"]), int(body["y"]), hold))
            if op == "zoom":
                if "value" in body:
                    v = int(body["value"])
                else:
                    v = machine.lever_value(str(body.get("dir", "T")), int(body.get("speed", 1)))
                hold = body.get("hold", 1.0)
                duration = max(0., float(hold or 0))
                if v and ai.deadline is not None and time.monotonic() + duration + .5 > ai.deadline:
                    raise TimeoutError("zoom hold exceeds the operation budget")
                r = machine.set_lever(v, duration or None)
                ai.hold(min(duration, 30.) + .5)
                return self._send_json({**r, **ai.state()})
            if op == "dial":
                return self._send_json(ai.dial(int(body.get("dial", 0)), int(body.get("delta", 1))))
            if op == "preset":
                name = str(body["name"])
                presets = load_presets()
                if name not in presets:
                    return self._send_json({"error": f"unknown preset {name}; have {sorted(presets)}"}, 404)
                try:
                    res = ai.run_preset(name, presets[name],
                                        float(body["wait"]) if body.get("wait") is not None else None,
                                        int(body["count"]) if body.get("count") is not None else None)
                except Unsupported as e:
                    return self._send_json({"error": str(e), "unsupported": True, "preset": name}, 501)
                except RuntimeError as e:
                    if str(e).startswith("busy:"):
                        return self._send_json({"error": str(e), "busy": True}, 409)
                    raise
                if "error" not in res:
                    machine.preset_status = {"name": name, "state": "done"}
                return self._send_json({"preset": name, **res})
            if op == "recipe":
                try:
                    res = ai.run_recipe(list(body["steps"]), "recipe",
                                        float(body["wait"]) if body.get("wait") is not None else None)
                except RuntimeError as e:
                    if str(e).startswith("busy:"):
                        return self._send_json({"error": str(e), "busy": True}, 409)
                    raise
                return self._send_json(res)
            if op == "playback":
                return self._send_json(ai.playback(str(body.get("action", "open")),
                                                   float(body.get("timeout", 90.0)),
                                                   int(body.get("count", 1))))
            if op == "wait":
                return self._send_json(ai.wait_stable(timeout=float(body.get("timeout", 6.0))))
            return self._send_json({"error": f"unknown ai op {op}"}, 404)

        def do_POST(self):
            parsed = urlparse(self.path)
            p = parsed.path
            machine.last_activity = time.time()
            try:
                body = self._read_json()
                if p == "/api/diag/read":
                    return self._send_json(machine.diag_read(body))
                guarded = "run_id" in body or "boot_id" in body or "media_generation" in body
                if guarded:
                    machine.check_generation(body)
                machine.inputs = getattr(machine, "inputs", 0) + 1
                if p == "/api/instances/kill":
                    return self._send_json(kill_instance(int(body["pid"])))
                if p.startswith("/api/ai/"):
                    budget = ai.request_budget(p.rsplit("/", 1)[-1], body)
                    with ai.operation(timeout=budget, strict=body.get("strict")):
                        machine.check_generation(body)
                        return self._ai_operation(p, body)
                if p == "/api/power" and POWER_FIELDS & body.keys():
                    return self._send_json({"ok": True, "power": machine.set_power(body)})
                if p == "/api/power":
                    if guarded and machine.state == "starting":
                        # _await_card may be holding the transition lock.
                        with machine.lock:
                            machine.check_generation(body)
                            if machine.state == "starting":
                                machine._stop_evt.set()
                    with machine._transition_lock if guarded else nullcontext():
                        if guarded:
                            machine.check_generation(body)
                        if machine.state in ("running", "starting", "paused"):
                            machine.stop()
                        else:
                            machine.start()
                    return self._send_json(machine.status_dict())
                if p == "/api/restart":
                    persist = body.get("persist", parse_qs(parsed.query).get("persist", ["0"])[0])
                    if str(persist).lower() not in ("0", "false", "no", ""):
                        # save the settings like a real power off, then boot from them
                        return self._send_json(machine.save_settings(
                            restart=True, name=str(body.get("name", "")), expected=body,
                            timeout=float(body.get("timeout", 300)), wait=bool(body.get("wait", False))))
                    recovery = body.get("recovery_lens") is True
                    if recovery and (machine.firmware_fault != "DSPS1" or body.get("run_id") != machine.run_id):
                        raise ValueError("DSPS1 recovery requires the current failed run")
                    with machine._transition_lock:
                        machine.check_generation(body)
                        machine.restart(recovery_lens=recovery)
                    return self._send_json(machine.status_dict())
                if p == "/api/firmware":        # {"path": MAIN}: the page and its address stay
                    found = machine.boot_new_firmware(str(body["path"]), expected=body)
                    return self._send_json({**machine.status_dict(), "firmware": found})
                if p == "/api/settings/save":
                    return self._send_json(machine.save_settings(
                        restart=bool(body.get("restart", True)), name=str(body.get("name", "")), expected=body,
                        timeout=float(body.get("timeout", 300)), wait=bool(body.get("wait", False))))
                if p == "/api/pause":
                    st = machine.toggle_pause()
                    return self._send_json({"state": st})
                if p == "/api/battery":
                    return self._send_json({"ok": True, **machine.set_battery(int(body.get("pct", 87)))})
                if p == "/api/hdmi":
                    return self._send_json({"ok": True, "hdmi": machine.set_hdmi(body)})
                if p == "/api/usb":
                    return self._send_json({"ok": True, "usb": machine.set_usb(body)})
                if p == "/api/wifi":
                    return self._send_json({"ok": True, "wifi": machine.set_wifi(body)})
                if p == "/api/temperature":
                    return self._send_json({"ok": True, "temperatures": machine.set_temperature(body)})
                if p == "/api/timecode":
                    return self._send_json({"ok": True, "timecode": machine.set_timecode(body)})
                if p == "/api/still":
                    return self._send_json({"ok": True, **machine.set_still_scene(
                        bool(body.get("on", True)), body.get("audio"))})
                if p == "/api/scene":
                    spec = str(body.get("scene") or body.get("path") or "fixture")
                    mode = str(body.get("mode") or "native")
                    max_frames = int(body.get("max_frames", 16))
                    return self._send_json({"ok": True, **machine.set_scene(spec, mode=mode, max_frames=max_frames)})
                if p == "/api/faces":
                    if "faces" in body and isinstance(body["faces"], list):
                        spec = ";".join(
                            f"{int(f['x'])},{int(f['y'])},{int(f.get('w', 104))},{int(f.get('h', 185))}"
                            for f in body["faces"]
                        ) or "off"
                    else:
                        spec = str(body.get("pos") or body.get("spec") or body.get("faces") or "off")
                    return self._send_json({"ok": True, **machine.set_faces(spec)})
                if p == "/api/pdaf":
                    return self._send_json({"ok": True, **machine.set_pdaf(body.get("target"))})
                if p == "/api/audio":
                    return self._send_json({"ok": True, **machine.set_audio(
                        str(body.get("type", "mix")),
                        body.get("level_db"), body.get("balance"))})
                if p == "/api/lens":
                    r = {}
                    if "replies" in body:
                        r.update(machine.set_lens_replies(str(body.get("replies") or "")))
                    if "attached" in body or "replies" not in body:
                        r.update(machine.set_lens(bool(body.get("attached", True)), expected=body))
                    return self._send_json({"ok": True, **r})
                if p == "/api/mem":
                    a = int(str(body["addr"]), 16) if isinstance(body.get("addr"), str) else int(body["addr"])
                    if "hex" in body:
                        return self._send_json({"ok": True, **machine.mem_write(a, bytes.fromhex(str(body["hex"])))})
                    n = int(body.get("len", 4))
                    if a < machine.MEM_LO or a + n > machine.MEM_HI or n > 4096:
                        return self._send_json({"ok": False, "error": "outside guest work RAM or len > 4096"})
                    return self._send_json({"ok": True, "addr": hex(a), "hex": machine.mem_read(a, n).hex()})
                if p == "/api/touch":
                    if "points" in body and isinstance(body["points"], list):
                        pts = "+".join(
                            f"{int(pt['x'])}:{int(pt['y'])}"
                            for pt in body["points"][:2]
                            if "x" in pt and "y" in pt
                        )
                    else:
                        pts = str(body.get("value", "up"))
                    r = machine.set_touch(pts or "up")
                    return self._send_json({"ok": r["accepted"], **r})
                if p == "/api/card":
                    result = machine.handle_card(str(body.get("action", "attach")), expected=body)
                    return self._send_json({"ok": True, **result})
                if p == "/api/test/sd-fault":
                    with machine._media_change(body.get("action"), expected=body):
                        result = machine.sd_fault.run(body)
                    return self._send_json(result)
                if p == "/api/test/cfe-media":
                    with machine._media_change(body.get("action"), expected=body):
                        if body.get("action") == "remove" and machine.sd_fault.status().get("enabled"):
                            machine.sd_fault._require_cfe_standby()
                            machine.card_sync()
                        result = machine.sd_fault.cfe(body)
                    return self._send_json(result)
                if p == "/api/selector":
                    # Through the menu: a direct flip from live view stops the scanout.
                    r = ai.mode(str(body.get("mode", "photo")))
                    return self._send_json({"ok": True, **r})
                if p == "/api/keys":
                    with machine._key_cv:
                        machine.check_generation(body)
                        held = machine.set_keys(list(body.get("keys", [])))
                    return self._send_json({"ok": True, "held_keys": held})
                if p == "/api/focus":
                    # Focus ring: {"delta": clicks} (+ = towards infinity) and/or {"pos": 0..1000}
                    # (0 = closest, 1000 = infinity); {"mf_switch": true|false} = lens A/M switch
                    # (M forces MF in the body). Response: lens focus state.
                    pos = body.get("pos")
                    sw = body.get("mf_switch")
                    return self._send_json(machine.set_focus(int(body.get("delta", 0) or 0),
                                                             None if pos is None else int(pos),
                                                             None if sw is None else bool(sw)))
                if p == "/api/lever":
                    # Clickable zoom rocker: {"dir": "T"|"W", "speed": 1..8} or {"value": 0..16};
                    # value 0 / dir "" releases. "hold" = safety auto-release (s, default 30).
                    d = str(body.get("dir", "")).strip().upper()
                    if "value" in body:
                        v = int(body["value"])
                    elif d:
                        v = machine.lever_value(d, int(body.get("speed", 8)))
                    else:
                        v = 0
                    hold = body.get("hold", 30.0)
                    return self._send_json(machine.set_lever(v, float(hold) if hold else None))
                if p == "/api/key":
                    with machine._key_cv:
                        machine.check_generation(body)
                        machine.handle_key(key=body.get("key"), action=body.get("action", "tap"),
                                           dial=body.get("dial"), delta=int(body.get("delta", 0)))
                        held = sorted(machine.held_keys)
                    return self._send_json({"ok": True, "held_keys": held})
                if p == "/api/hmp":
                    cmd = str(body.get("cmd", "")).strip()
                    if not cmd:
                        return self._send_json({"output": ""})
                    return self._send_json({"output": machine.hmp(cmd)})
                if p == "/api/screenshot":
                    return self._send_json(machine.screenshot())
                if p == "/api/diag/mcu-noise":
                    return self._send_json(machine.set_diag_fault("mcu-noise", body.get("enabled")))


                if p == "/api/diag/inspector/config":
                    return self._send_json(machine.inspector_configure(body))
                if p == "/api/diag/capture":
                    diag = getattr(machine, "diag_capture", None)
                    if diag is None:
                        diag = machine.diag_capture = scan_watch.DiagCapture()
                    return self._send_json(diag.configure(
                        enabled=body.get("enabled"),
                        max_entries=body.get("max_entries"),
                        max_gaps=body.get("max_gaps"),
                        reset=bool(body.get("reset", False)),
                    ))
                if p == "/api/logs/clear":
                    kind = body.get("kind", "serial")
                    (machine.serial_log if kind == "serial" else machine.stderr_log).clear()
                    return self._send_json({"ok": True})
                self.send_error(HTTPStatus.NOT_FOUND)
            except GenerationChanged as e:
                self._send_json({"error": str(e), "stale": True}, code=409)
            except Exception as e:
                if isinstance(e, TimeoutError):      # the guest or host is slow, the request was fine
                    self._send_json({"error": f"timeout: {e}", "timeout": True}, code=504)
                else:
                    self._send_json({"error": str(e)}, code=400)

    return Handler


class AlreadyRunning(RuntimeError):
    def __init__(self, path: Path, url: str | None):
        super().__init__(f"another zrui is running ({path} answers)")
        self.url = url


def _ctl_query(path: Path, line: str, timeout: float = 1.0):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
        c.settimeout(timeout)
        c.connect(str(path))
        c.sendall((line + "\n").encode())
        buf = b""
        while not buf.endswith(b"\n"):
            chunk = c.recv(65536)
            if not chunk:
                break
            buf += chunk
    return json.loads(buf.decode() or "null")


def start_ctl_socket(path: Path, machine: ZRNativeMachine) -> socket.socket:
    """z63ui-compatible Unix control socket (one command/line -> one JSON/line)."""
    if path.exists():
        try:
            probe = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            probe.settimeout(0.5)
            probe.connect(str(path))
            probe.close()
        except OSError:
            try:
                path.unlink()
            except OSError:
                pass
        else:
            try:
                reply = _ctl_query(path, "url")
                url = reply.get("ok") if isinstance(reply, dict) else None
            except (OSError, ValueError):
                url = None
            raise AlreadyRunning(path, url)
    path.parent.mkdir(parents=True, exist_ok=True)
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    srv.bind(str(path))
    srv.listen(8)

    def _dispatch(line: str):
        parts = line.strip().split(None, 1)
        if not parts:
            return None
        cmd = parts[0]
        rest = parts[1] if len(parts) > 1 else ""
        if cmd not in ("status", "url"):
            machine.last_activity = time.time()
            machine.inputs += 1
        if cmd == "status":
            return machine.status_dict()
        if cmd == "url":
            return machine.url
        if cmd == "start":
            machine.start()
            return True
        if cmd == "stop":
            machine.stop()
            return True
        if cmd == "restart":
            machine.restart()
            return True
        if cmd == "pause":
            if machine.state == "running":
                machine.toggle_pause()
            return machine.state
        if cmd == "resume":
            if machine.state == "paused":
                machine.toggle_pause()
            return machine.state
        if cmd == "keys":
            ks = [k for k in rest.split(":") if k] if rest else []
            return machine.set_keys(ks)
        if cmd == "press":
            sp = rest.split()
            if not sp:
                raise ValueError("press requires <key> [secs]")
            key = sp[0]
            dur = float(sp[1]) if len(sp) > 1 else 0.3
            machine.set_keys([key])
            time.sleep(dur)
            machine.set_keys([])
            return True
        if cmd == "dial":
            sp = rest.split()
            if len(sp) != 2:
                raise ValueError("dial requires <0|1> <delta>")
            machine.handle_key(dial=int(sp[0]), delta=int(sp[1]))
            return True
        if cmd == "hmp":
            return machine.hmp(rest)
        if cmd == "battery":
            return machine.set_battery(int(rest.strip()))
        if cmd == "focus":
            f = rest.split()
            if not f:
                return {"focus": machine.focus_state}
            if f[0].startswith("="):
                return machine.set_focus(None, int(f[0][1:]))
            return machine.set_focus(int(f[0]), None)
        if cmd == "lever":
            f = rest.split()
            if not f:
                return {"zoom_lever": machine.zoom_lever}
            return machine.set_lever(int(f[0], 0), float(f[1]) if len(f) > 1 else None)
        if cmd == "audio":
            f = (rest.strip() or "mix").replace("/", ":").split(":")
            return machine.set_audio(f[0], float(f[1]) if len(f) > 1 and f[1] else None,
                                     float(f[2]) if len(f) > 2 and f[2] else None)
        if cmd == "lens":
            v = rest.strip().lower()
            if v not in ("on", "off", "1", "0", "true", "false"):
                raise ValueError("lens requires on|off")
            return machine.set_lens(v in ("on", "1", "true"))
        if cmd == "card":
            return machine.handle_card(rest.strip().lower())
        if cmd == "touch":
            return machine.set_touch(rest.strip() or "up")
        if cmd == "mode":
            return machine.set_selector_mode(rest.strip())
        if cmd == "shot":
            return machine.screenshot()
        raise ValueError(f"unknown command {cmd!r}")

    def _serve_client(conn: socket.socket):
        try:
            f = conn.makefile("r", encoding="utf-8", errors="replace")
            for line in f:
                line = line.strip()
                if not line:
                    continue
                try:
                    resp = {"ok": _dispatch(line)}
                except Exception as e:
                    resp = {"error": str(e)}
                conn.sendall((json.dumps(resp) + "\n").encode("utf-8"))
        except OSError:
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass

    def _accept():
        while True:
            try:
                conn, _ = srv.accept()
            except OSError:
                return
            threading.Thread(target=_serve_client, args=(conn,), daemon=True).start()

    threading.Thread(target=_accept, daemon=True).start()
    return srv


def main() -> None:
    if os.environ.pop("ZRUI_APP_GROUP", "") == "1":
        if os.getpgrp() != os.getpid():
            os.setpgid(0, 0)
        os.environ["ZRUI_APP_DRAIN"] = "1"
    ap = argparse.ArgumentParser(description="zrui — Nikon ZR native QEMU frontend")
    ap.add_argument("--host", choices=("127.0.0.1",), default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--binary", default=default_qemu_binary(), help="Path to qemu-system-aarch64")
    ap.add_argument("--runs-dir", default=os.environ.get("ZRUI_RUNS_DIR", str(DESKTOP_RUNS)),
                    help="Directory for run logs/screenshots (one zrui per runs dir)")
    ap.add_argument("--ctl", default="", help="Unix control socket path (default: <runs-dir>/ctl.sock)")
    ap.add_argument("--no-start", action="store_true", help="Do not auto-boot QEMU on launch")
    ap.add_argument("--japanese", action="store_true", help="Keep original Japanese factory language cache")
    ap.add_argument("--no-lens", action="store_true", help="Start with no lens on the Z mount")
    ap.add_argument("--no-card", action="store_true", help="Start with no CFexpress card inserted")
    ap.add_argument("--card", default="", help="Path to virtual CFexpress raw image (default: <runs-dir>/cfexpress-card.raw)")
    ap.add_argument("--realtime", action="store_true",
                    help="Keep virtual time locked to wall clock (-icount sleep=on); slower UI, lower CPU")
    ap.add_argument("--open", action="store_true", help="Open UI in default browser")
    ap.add_argument("--preset", default=os.environ.get("ZRUI_PRESET", ""),
                    help="Recipe from zrui/presets.json to run after every boot (e.g. r3d)")
    ap.add_argument("--mode", choices=("video", "photo"), default="video",
                    help="PHOTO/VIDEO selector position at power-on (default video)")
    args = ap.parse_args()

    runs_dir = Path(args.runs_dir)
    try:
        timing_profile.resolve(os.environ)
    except ValueError as exc:
        ap.error(str(exc))
    ctl_path = Path(args.ctl) if args.ctl else (runs_dir / "ctl.sock")
    card_path = Path(args.card) if args.card else None
    machine = ZRNativeMachine(
        args.binary, runs_dir,
        english=not args.japanese,
        lens_attached=not args.no_lens,
        card_path=card_path,
        card_inserted=not args.no_card,
    )
    machine.boot_mode = args.mode
    machine.boot_preset = args.preset or None
    if args.realtime:
        machine.icount = "shift=0,sleep=on"
    # Bind everything before QEMU starts: a failed bind must not leave an
    # orphaned emulator behind. A second launch attaches to the running one.
    try:
        ctl_srv = start_ctl_socket(ctl_path, machine)
    except AlreadyRunning as exc:
        if exc.url:
            print(f"zrui already running at {exc.url} (ctl: {ctl_path}); attaching", flush=True)
            if args.open:
                subprocess.Popen(["open", exc.url])
            return
        print(f"zrui: {exc}; its URL is unknown (older zrui). Close it or use --runs-dir.",
              file=sys.stderr, flush=True)
        sys.exit(2)
    try:
        server = ThreadingHTTPServer((args.host, args.port), make_handler(machine))
    except OSError as exc:
        ctl_srv.close()
        ctl_path.unlink(missing_ok=True)
        print(f"zrui: cannot listen on {args.host}:{args.port}: {exc}", file=sys.stderr, flush=True)
        sys.exit(2)
    actual_port = server.server_address[1]
    url = f"http://{args.host}:{actual_port}"
    machine.url = url
    runs_dir.mkdir(parents=True, exist_ok=True)
    timing = timing_profile.resolve(os.environ)
    (runs_dir / "server.json").write_text(json.dumps(dict(
        timing=dict(profile=timing["profile"], source=timing["source"], overrides=timing["overrides"], state="not started"),
        pid=os.getpid(), url=url, boot_id=SERVER_BOOT_ID, ctl=str(ctl_path), root=str(ROOT), record=str(RUN_RECORD),
        started=datetime.datetime.now().isoformat(timespec="seconds"))) + "\n")
    if not args.no_start:
        try:
            machine.start()
        except BaseException:
            # Nothing may look like a live server after a failed start.
            machine.stop()
            ctl_srv.close()
            for leftover in (ctl_path, runs_dir / "server.json"):
                leftover.unlink(missing_ok=True)
            raise
    print(f"zrui listening on {url} (ctl: {ctl_path}, binary: {args.binary})", flush=True)

    if args.open:
        subprocess.Popen(["open", url])

    def _shutdown(signum, frame):
        if machine._closing:
            return
        machine._closing = True
        print("\nzrui shutting down...", flush=True)
        machine.stop()
        try:
            ctl_srv.close()
        except OSError:
            pass
        try:
            ctl_path.unlink()
        except OSError:
            pass
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, _shutdown)
    signal.signal(signal.SIGTERM, _shutdown)
    idle_watchdog(machine, _shutdown)
    try:
        server.serve_forever()
    finally:
        machine.stop()
        try:
            ctl_srv.close()
            ctl_path.unlink()
        except OSError:
            pass


if __name__ == "__main__":
    main()
