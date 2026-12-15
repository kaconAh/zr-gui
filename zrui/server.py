#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""zrui — desktop web frontend backend for native free-running Nikon ZR QEMU.

Launches `nikon-zr-lab` natively (QMP only, no qtest/GDB, no Python peers),
streams the live 1280x800 scanout to the browser canvas, delivers button/dial
inputs over QMP (`zr-mcu-key-input`), and exposes HMP monitor + logs.
"""
import argparse
import collections
import datetime
import json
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
import threading
import time
import zlib
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

# Shortest time of one key state in guest ms (measured: MENU from 50 ms, REC missed at 122 ms
# while recording) and the longest wait for it in host seconds.
KEY_MIN_MS = {"": 80, "movie": 200}
KEY_WAIT_MAX_S = 30.0
REC_FLAGS_ADDR = 0xa03ee2718       # C2.00: bit 4 = recording
ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))  # -I drops the script dir
from ai_control import AIControl  # noqa: E402
import sd_fault  # noqa: E402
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
SHARED_BIN = ROOT / ".local/build/build/qemu-system-aarch64"

DEFAULT_RUNS = Path("/tmp/zr-gui")


def boot_firmware() -> str | None:
    """MAIN image pinned with ZRUI_FIRMWARE; None keeps the one in launch.json."""
    return os.environ.get("ZRUI_FIRMWARE") or None


# ZR family=2 124-byte key body offsets 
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


def private_binary_copy(binary: str, runs_root: Path) -> str:
    """Run a private copy so tools/build.py can rebuild while zrui is open."""
    src = Path(binary)
    if os.environ.get("ZRUI_NO_BINARY_COPY") or not src.is_file():
        return binary
    st = src.stat()
    dst = runs_root / "bin" / f"qemu-system-aarch64-{st.st_size:x}-{st.st_mtime_ns:x}"
    if not dst.is_file():
        dst.parent.mkdir(parents=True, exist_ok=True)
        for old in dst.parent.glob("qemu-system-aarch64-*"):
            try:
                old.unlink()  # a running QEMU keeps its open inode
            except OSError:
                pass
        tmp = dst.with_suffix(".tmp")
        subprocess.run(["cp", "-p", str(src), str(tmp)], check=True)
        tmp.rename(dst)
    return str(dst)


def default_qemu_binary() -> str:
    env_bin = os.environ.get("ZR_QEMU_BINARY")
    if env_bin and Path(env_bin).is_file():
        return env_bin
    return str(SHARED_BIN)



def lens_af_enabled() -> bool:
    """Synthetic AF lens model (zr-lens-af): default on, ZRUI_LENS_AF=0 disables."""
    return os.environ.get("ZRUI_LENS_AF", "1") != "0"


def pdaf_enabled() -> bool:
    """PDAF / AF-stats model (zr-pdaf-model): default on, ZRUI_PDAF=0 disables."""
    return os.environ.get("ZRUI_PDAF", "1") != "0"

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
        dst.truncate(size)
        dst.seek(0)
        dst.write(mbr)
        pos = 0
        chunk_sz = 1024 * 1024
        # Metadata lives in the first 32 MiB of a fresh exFAT volume
        while pos < min(part_len, 32 * 1024 * 1024):
            src.seek(pos)
            buf = src.read(chunk_sz)
            if any(buf):
                dst.seek(offset + pos)
                dst.write(buf)
            pos += len(buf)
    part.unlink(missing_ok=True)
    tmp_card.replace(path)
    return path


class QMPClient:
    """Thread-safe persistent QMP client over Unix domain socket."""

    def __init__(self, sock_path: Path):
        self.sock_path = sock_path
        self.sock: socket.socket | None = None
        self.lock = threading.Lock()
        self._buf = b""
        self._request_id = 0

    def connect(self, timeout_s: float = 15.0) -> None:
        deadline = time.monotonic() + timeout_s
        last_err = None
        while time.monotonic() < deadline:
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.settimeout(5.0)
                s.connect(str(self.sock_path))
                self.sock = s
                self._buf = b""
                self._read_json()  # QMP greeting
                self.cmd("qmp_capabilities")
                return
            except OSError as e:
                last_err = e
                time.sleep(0.1)
        raise RuntimeError(f"QMP connect timeout ({self.sock_path}): {last_err}")

    def close(self) -> None:
        with self.lock:
            if self.sock:
                try:
                    self.sock.close()
                except OSError:
                    pass
                self.sock = None

    def _read_json(self, deadline: float | None = None) -> dict:
        assert self.sock is not None
        while True:
            nl = self._buf.find(b"\n")
            if nl != -1:
                line = self._buf[:nl]
                self._buf = self._buf[nl + 1:]
                if line.strip():
                    return json.loads(line.decode("utf-8", "replace"))
                continue
            if deadline is not None:
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise socket.timeout("QMP response timeout")
                self.sock.settimeout(remaining)
            chunk = self.sock.recv(1 << 16)
            if not chunk:
                raise EOFError("QMP closed")
            self._buf += chunk

    def cmd(self, execute: str, arguments: dict | None = None):
        with self.lock:
            if not self.sock:
                raise RuntimeError("QMP not connected")
            # A receive timeout leaves the previous reply (possibly only
            # part of a line) in the stream. Never retry a guest action.
            self._request_id += 1
            req = {"execute": execute, "id": self._request_id}
            if arguments is not None:
                req["arguments"] = arguments
            self.sock.sendall((json.dumps(req) + "\r\n").encode())
            timeout = self.sock.gettimeout()
            deadline = None if timeout is None else time.monotonic() + timeout
            try:
                while True:
                    msg = self._read_json(deadline)
                    if "event" in msg or msg.get("id") != req["id"]:
                        continue
                    if "error" in msg:
                        err = msg["error"]
                        raise RuntimeError(f"{err.get('class', 'Error')}: {err.get('desc', '')}")
                    return msg.get("return")
            finally:
                self.sock.settimeout(timeout)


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

    def __init__(self, binary: str, runs_root: Path, *, english: bool = True,
                 lens_attached: bool = True, card_path: Path | None = None,
                 card_inserted: bool = True):
        self.binary = binary
        self.runs_root = runs_root
        self.url: str | None = None
        self.boot_mode = "video"
        self.boot_preset: str | None = None
        self.direct_video = bool(os.environ.get("ZRUI_DIRECT_VIDEO"))
        self.ai = AIControl(self)
        self.sd_fault = sd_fault.SdFault(self)
        self.preset_status: dict = {}
        self.composed_frames = 0      # every LCD frame the model composed (frame_seq: only changed ones)
        self.composed_times: collections.deque[float] = collections.deque(maxlen=60)
        self._last_frame_sig = None
        self.persist_settings = True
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
        self.save_status: dict = {}
        self._save_thread: threading.Thread | None = None
        self.english = english
        self.lens_attached = lens_attached
        # Emulated battery charge (%) and synthetic microphone signal (board zr-battery / zr-audio-sim)
        self.battery_pct: int = int(os.environ.get("ZRUI_BATTERY", "87"))
        # shift 8: 24-bit samples left-justified in the 32-bit I2S words (what the DSP
        # "PCM 32->24" job packs: the top 3 bytes); shift 0 put them 48 dB too low in R3D
        # Still scene (P5.5, board zr-still-scene): quiet room -> constant audio meter
        # (segment-held level registers, steady tone), so the LV is not redrawn by the meter.
        self.still_scene: bool = os.environ.get("ZRUI_STILL_SCENE", "0") not in ("", "0")
        self._scene_lock = threading.Lock()
        self._pending_mountains = False
        self.scene: str = os.environ.get("ZRUI_SCENE", "mountains")
        self.scene_mode: str = os.environ.get("ZRUI_SCENE_MODE", "native")
        self.faces: str = os.environ.get("ZRUI_FACES", "off")
        self.audio_sim: str = os.environ.get(
            "ZRUI_AUDIO", self.STILL_AUDIO if self.still_scene else "speech:-12:0:8")
        self.card_path = card_path or (runs_root / "cfexpress-card.raw")
        self.card_inserted = card_inserted
        # Optional microSD (slot 2): ZRUI_SD_CARD=1 attaches an exFAT image to the SDHCI model
        # (machine zr-sd-card=on) instead of the empty-slot card-detect fixture.
        self.sd_inserted = os.environ.get("ZRUI_SD_CARD", "0") not in ("", "0")
        self.sd_path = Path(os.environ.get("ZRUI_SD_CARD_PATH") or (runs_root / "microsd-card.raw"))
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
        self.run_id = ""
        self.run_dir: Path | None = None
        self.cmdline: list[str] = []
        self.started_at = 0.0

        self.stderr_log = LogBuffer()
        self.serial_log = LogBuffer()

        # Live scanout frame state
        self.frame_cond = threading.Condition()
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
        self.rec_state = ""

        # Active held buttons & persistent Photo/Video selector (0x57: 2=photo, 1=video)
        self.held_keys: set[str] = set()
        # Key states go to the guest in order from one worker; see _key_worker.
        self._key_cv = threading.Condition()
        self._key_queue: collections.deque[frozenset[str]] = collections.deque()
        self._key_sent: frozenset[str] = frozenset()
        self._key_changed: dict[str, int | None] = {}   # key -> guest ns of its last change
        self._key_thread: threading.Thread | None = None
        self.selector57: int = 2
        # Zoom rocker, MCU key body[0x12]: 0 released, 1..8 W (1 = full, speed -8 .. 8 = -1),
        # 9..16 T (9 = light, speed +1 .. 16 = +8). Held like the selector; the firmware
        # only reacts to changes of the byte.
        self.zoom_lever: int = 0
        self.firmware_fault = ""
        self.recovery_lens = False
        self.lens_af_active: bool = False
        self.focus_state: dict = {}
        self._lever_timer: threading.Timer | None = None
        self._stop_evt = threading.Event()
        self._threads: list[threading.Thread] = []

    def _build_argv(self, run_dir: Path) -> tuple[list[str], Path, Path, Path]:
        if not RUN_RECORD.is_file():
            raise FileNotFoundError(f"No camera firmware set up ({RUN_RECORD} is missing). See docs/firmware-files.md")
        argv = list(json.loads(RUN_RECORD.read_text())["command"])
        argv[0] = self.binary
        qmp_sock = run_dir / "qmp.sock"
        serial_file = run_dir / "serial.log"
        scanout_ppm = run_dir / "scanout.ppm"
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
            and Path(self.binary).is_file()
            and b"zr-no-standby-model" in Path(self.binary).read_bytes()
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
        # Default firmware timing uses the model's HEVC-only wait with
        # backpressure. Keep explicit on/off usable for A/B diagnostics.
        sync = os.environ.get("ZRUI_WAVE5_SYNC")
        if sync == "0":
            extra += ",wave5-sync-completion=off"
        elif sync == "1" or os.environ.get("ZRUI_TIMING_FAITHFUL", "0") == "1":
            extra += ",wave5-sync-completion=on"
        if os.environ.get("ZRUI_MACHINE_EXTRA"):
            extra += "," + os.environ["ZRUI_MACHINE_EXTRA"].lstrip(",")
        # Audio capture blocks for VIDEO (rates of the R3D harness profile), filled by the audio simulator
        extra += ",serial5-pcm-selfdrive=0:48000/1:96000"
        extra += f",zr-audio-sim={self.audio_sim.replace(':', '/')}"
        extra += ",zr-audio-meter=on"   # simulator peak -> serial5 RX registers -> LV/OSD audio meter
        extra += f",zr-battery={self.battery_pct}"
        if self.still_scene:
            extra += ",zr-still-scene=on"
        if os.environ.get("ZRUI_DISPLAY_LAYERS", "0") == "1":
            extra += ",zr-display-layers-model=on"
        if os.environ.get("ZRUI_EXTENDED_SHUTTER", "0") == "1":
            extra += ",zr-extended-shutter-model=on"
        # On the synthetic AF lens, starting both models on a file-backed
        # scene can leave the native selector stuck after the next MENU.
        # Start on the built-in fixture and switch only after the video preset.
        self._pending_mountains = (
            self.scene == "mountains" and self.boot_mode == "video"
            and not self.direct_video and self.lens_af_active and pdaf_enabled()
            and os.environ.get("ZRUI_LATE_MOUNTAINS", "1") == "1"
        )
        if self.scene and self.scene != "fixture" and not self._pending_mountains:
            from scene_loader import resolve_scene_spec
            resolved_scene = resolve_scene_spec(self.scene, self.runs_root / "scene-cache", mode=self.scene_mode)
            extra += f",zr-scene={resolved_scene}"
        if self.faces and self.faces != "off":
            extra += f",zr-faces={self.faces}"
        # Functional LV statistics for AE (P9): 150d layout 0x13 of the video LV, every
        # frame, scaled by the sensor shutter (SHR) and the P3 gain. ZRUI_LV_AE=0 = off.
        if os.environ.get("ZRUI_LV_AE", "1") != "0":
            extra += ",zr-lv-ae-model=on"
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
                    out += ["-drive", f"file={self.card_path},if=none,id=card,format=raw"]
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
                    m_props = m_props.replace(",pcie-link-diagnostic-mask=4", "")
                if self.sd_inserted:
                    m_props = m_props.replace(",zr-sd-empty-fixture=on", "") + ",zr-sd-card=on,zr-sd-drive=zrsd"
                    m_props += sd_fault.machine_option()
                    out += ["-drive", f"file={self.sd_path},if=none,id=zrsd,format=raw"]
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
        firmware = boot_firmware()
        if firmware:
            out[out.index("-kernel") + 1] = firmware
        if os.environ.get("ZRUI_EXTRA_ARGS"):
            import shlex
            # e.g. a trace -plugin for debugging; {run_dir} expands to this boot's run directory,
            # so plugins that refuse an existing out file (fopen "wx") survive a restart
            out += [x.replace("{run_dir}", str(run_dir)) for x in shlex.split(os.environ["ZRUI_EXTRA_ARGS"])]
        return out, qmp_sock, serial_file, scanout_ppm

    def start(self, *, recovery_lens: bool = False) -> None:
        with self.lock:
            if self.proc and self.proc.poll() is None:
                return
            self.firmware_fault = ""
            self.recovery_lens = recovery_lens
            self.preset_status = {}
            self._stop_evt.clear()
            self.stderr_log.clear()
            self.serial_log.clear()
            self._reset_keys()
            self.selector57 = 1 if self.boot_mode == "video" and self.direct_video else 2
            self.mcu_state = {}
            self.scanout_state = {}
            self.lens_state = {}
            self.touch_state = {}
            self.wave5_state = {}
            self.rec_state = ""
            self.detail = ""
            self.run_id = datetime.datetime.now().strftime("zr-%Y%m%d-%H%M%S")
            self.run_dir = self.runs_root / self.run_id
            self.run_dir.mkdir(parents=True, exist_ok=True)
            (self.run_dir / "screenshots").mkdir(exist_ok=True)

            argv, qmp_sock, serial_file, scanout_ppm = self._build_argv(self.run_dir)
            self.cmdline = argv
            self.state = "starting"
            self.started_at = time.monotonic()

            argv[0] = private_binary_copy(self.binary, self.runs_root)
            env = dict(os.environ, ZR_SCANOUT_LIVE=str(scanout_ppm))
            if os.environ.get("ZRUI_EXACT_CNTFRQ", "0") == "1" or os.environ.get("ZRUI_TIMING_FAITHFUL", "0") == "1":
                env["ZR_EXACT_CNTFRQ"] = "1"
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
            if os.environ.get("ZR_RTC_TICK") == "1":
                env["ZR_RTC_TICK"] = "1"
            if os.environ.get("ZR_MCU_VERBOSE"):
                env["ZR_MCU_VERBOSE"] = os.environ["ZR_MCU_VERBOSE"]
            self.proc = subprocess.Popen(
                argv,
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                bufsize=1,
                text=True,
                errors="replace",
            )
            self.qmp = QMPClient(qmp_sock)
            reap_with_parent(self.proc.pid, str(qmp_sock))

            t_err = threading.Thread(target=self._pump_stderr, args=(self.proc,), daemon=True)
            t_ser = threading.Thread(target=self._tail_serial, args=(serial_file,), daemon=True)
            t_frm = threading.Thread(target=self._watch_scanout, args=(scanout_ppm,), daemon=True)
            t_qmp = threading.Thread(target=self._qmp_lifecycle, args=(self.proc, self.qmp), daemon=True)
            self._threads = [t_err, t_ser, t_frm, t_qmp]
            # P11: PHOTO boots also get no-standby (the 1 min standby/power-save
            # cycle leaves the shooting state machine in 0xa/0xb, where a shutter
            # press crashes CAPSVC). ZRUI_PHOTO_NO_STANDBY=0: old behaviour.
            if self.boot_preset or (self.boot_mode == "video" and not self.direct_video) or (
                    self.boot_mode == "photo" and os.environ.get("ZRUI_PHOTO_NO_STANDBY", "1") != "0"):
                self._threads.append(threading.Thread(target=self._run_boot_preset,
                                                      args=(self.proc,), daemon=True))
            for t in self._threads:
                t.start()

    def _run_boot_preset(self, proc) -> None:
        # VIDEO boot = PHOTO boot + selector flip through the menu: booting straight
        # into VIDEO (zr-boot-video) stalls the R3D frame pipeline after 20 frames.
        name = self.boot_preset or ("video" if self.boot_mode == "video" else "")
        self.preset_status = {"name": name, "state": "waiting for boot"}
        # API presets/recipes sent during boot queue behind the whole boot preset
        # (no-standby + preset + live view revive) instead of interleaving with it
        self.ai.recipe_lock.acquire()
        self.ai.recipe_owner = f"boot preset {name}"
        try:
            self.ai.ready(timeout=180)
            # Settings changed in the first seconds after boot leave VIDEO REC
            # unable to start; let the native UI finish its own start-up first.
            while self.proc is proc and self.status_dict().get("uptime_s", 0) < 30:
                time.sleep(0.5)
            if self.proc is not proc:
                return
            self.preset_status = {"name": name, "state": "running"}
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
            res = self.ai.run_recipe(presets[name]["steps"], name) if name else {}
            revived = self._revive_black_liveview(presets)
            if self._apply_boot_scene(proc):
                # Allow queued fixture frames to clear before clients see
                # preset completion. Never block boot on a static scene.
                start = self.composed_frames
                deadline = time.monotonic() + 2.0
                while self.proc is proc and self.composed_frames - start < 6 and time.monotonic() < deadline:
                    time.sleep(.05)
                if self.proc is not proc:
                    return
            self.preset_status = {"name": name, "state": "done", "result": res,
                                  **({"liveview_revived": revived} if revived else {})}
        except Exception as e:  # noqa: BLE001 - reported in status
            self.preset_status = {"name": name, "state": "failed", "error": str(e)}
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

    def _revive_black_liveview(self, presets) -> str:
        """Emulator limit: booting with a RAW video file type (R3D/N-RAW) replayed from
        nor-settings.log leaves the VIDEO live view black (stock C2.00 too). Switching the
        file type to H.265 and back restarts the pipeline. Assumes R3D (the usual case)."""
        if self.boot_mode != "video" or os.environ.get("ZRUI_NO_LV_REVIVE"):
            return ""
        time.sleep(5)
        if not self._lv_is_black():
            return ""
        for n in ("h265", "r3d"):
            if n in presets:
                self.ai.run_recipe(presets[n]["steps"])
        return "black live view at boot: H.265 -> R3D NE" + (" (still black)" if self._lv_is_black() else "")

    def stop(self) -> None:
        self._stop_evt.set()
        with self.lock:
            proc = self.proc
            qmp = self.qmp
            self.proc = None
            self.qmp = None
            self._reset_keys()
        if qmp:
            qmp.close()
        if proc and proc.poll() is None:
            try:
                proc.send_signal(signal.SIGTERM)
                proc.wait(timeout=3.0)
            except Exception:
                try:
                    proc.kill()
                    proc.wait(timeout=2.0)
                except Exception:
                    pass
        with self.lock:
            self.state = "off"
            self.fps = 0.0

    def restart(self, *, recovery_lens: bool = False) -> None:
        self.stop()
        time.sleep(0.2)
        self.start(recovery_lens=recovery_lens)

    # ---- settings across power off ---------------------------------------
    def _cpu_pcs(self) -> list[int]:
        try:
            out = self.hmp("info registers -a")
        except Exception:  # noqa: BLE001
            return []
        return [int(x, 16) for x in re.findall(r"PC=([0-9a-f]+)", out)]

    def save_settings(self, *, restart: bool = True, name: str = "", timeout: float = 900.0,
                      wait: bool = False) -> dict:
        """Power the camera off the way the firmware saves its settings, then (optionally)
        boot again from them.

        The firmware writes the camera settings to NOR only when it powers down (the
        Standby timer expiring; on the camera also the power switch, which the emulator
        has no path for); a plain /api/restart kills QEMU before that, so menu changes
        made since boot are lost. Here: Standby timer = 1 min (preset standby-1m, the
        factory value), wait without input until the firmware's NOR write lands in the
        NOR log (WL_ZR_NOR_PERSIST) and stops growing, keep a copy in
        <runs>/nor-saved/<name>.nor (reusable via ZRUI_NOR_SEED), and restart: the next
        boot replays the log, as a real camera reads its NOR."""
        if self.state != "running":
            raise RuntimeError(f"camera is {self.state}; settings can be saved only from a running camera")
        if self._save_thread and self._save_thread.is_alive():
            raise RuntimeError("a settings save is already running")
        self.save_status = {"state": "starting", "restart": restart}
        self._save_thread = threading.Thread(target=self._save_settings_run,
                                             args=(restart, name, timeout), daemon=True)
        self._save_thread.start()
        if wait:
            self._save_thread.join(timeout + 600)
        return dict(self.save_status)

    def _save_settings_run(self, restart: bool, name: str, timeout: float) -> None:
        st = self.save_status
        t0 = time.monotonic()
        proc = self.proc

        def phase(s: str, **kw) -> None:
            st.update(state=s, elapsed_s=round(time.monotonic() - t0), **kw)

        if not self.ai.recipe_lock.acquire(timeout=self.ai.RECIPE_WAIT_S):
            phase("failed", error=f"busy: {self.ai.recipe_owner} is still running", ok=False)
            return
        self.ai.recipe_owner = "settings save"
        try:
            presets = load_presets()
            phase("standby timer 1 min")
            st["recipe"] = self.ai.run_recipe(presets["standby-1m"]["steps"], "standby-1m").get("steps")
            size0 = self.nor_log.stat().st_size if self.nor_log.exists() else 0
            phase("waiting for the standby NOR write", nor_bytes_before=size0)
            # No key/touch input from here on: any input restarts the standby timer.
            # When the 1 min Standby timer expires (in this emulator ~3-4 min real time)
            # the firmware stops the live view and rewrites its settings area in NOR
            # (~0.9 MB in the log). It may later halt the main CPUs (WaitShutdownPhase).
            grown_at = None
            last, quiet_since = size0, time.monotonic()
            while time.monotonic() - t0 < timeout:
                if self.proc is not proc:
                    raise RuntimeError("camera was restarted/stopped during the save")
                size = self.nor_log.stat().st_size if self.nor_log.exists() else 0
                self.last_activity = time.time()   # not idle (ZRUI_IDLE_MIN watchdog)
                if size != last and size - size0 < 256 * 1024:
                    last = size                      # small NOR updates: not the settings write
                elif size != last:
                    if grown_at is None:
                        grown_at = time.monotonic()
                        phase("NOR write running", nor_write_after_s=round(grown_at - t0))
                    last, quiet_since = size, time.monotonic()
                elif grown_at is not None and time.monotonic() - quiet_since >= 20:
                    break
                st["nor_bytes_now"] = size
                time.sleep(2)
            if grown_at is None:
                raise RuntimeError(f"no standby NOR write within {timeout:.0f}s "
                                   f"(something kept the camera awake?)")
            st["pcs"] = [f"{x:x}" for x in self._cpu_pcs()]
            st["nor_bytes"] = last
            st["nor_bytes_written"] = last - size0
            saved_dir = self.runs_root / "nor-saved"
            saved_dir.mkdir(exist_ok=True)
            fname = re.sub(r"[^A-Za-z0-9._-]", "_", name) if name else self.run_id
            dst = saved_dir / f"{fname}.nor"
            shutil.copyfile(self.nor_log, dst)
            st["saved"] = str(dst)
            if restart:
                phase("restarting")
                self.restart()
                phase("done (booting from the saved settings)")
            else:
                phase("done (camera in standby, live view off; /api/restart boots from the saved settings)")
            st["ok"] = True
        except Exception as e:  # noqa: BLE001 - reported in status
            phase("failed", error=str(e), ok=False)
        finally:
            self.ai.recipe_owner = ""
            self.ai.recipe_lock.release()

    def toggle_pause(self) -> str:
        if not self.qmp:
            raise RuntimeError("QEMU not running")
        if self.state == "paused":
            self.qmp.cmd("cont")
            self.state = "running"
        elif self.state == "running":
            self.qmp.cmd("stop")
            self.state = "paused"
        return self.state

    def _pump_stderr(self, proc: subprocess.Popen) -> None:
        assert proc.stdout is not None
        log_file = (self.run_dir / "qemu.log").open("w", encoding="utf-8", errors="replace") if self.run_dir else None
        pending = 0
        last_flush = time.monotonic()
        fault_lines = 0
        try:
            for line in proc.stdout:
                txt = line.rstrip("\r\n")
                self.stderr_log.append(txt)
                # A guest exception can leave QEMU, QMP and LCD composition alive.
                # Match the exception header, never the task list in a normal dump.
                if "**** !! exception !! ****" in txt:
                    fault_lines = 40
                if fault_lines:
                    fault_lines -= 1
                    task = re.fullmatch(r"\s*task\s*:\s*\[([A-Za-z0-9_]+)\]\s*", txt)
                    if task:
                        with self.lock:
                            if self.proc is proc:
                                self.firmware_fault = task[1]
                        fault_lines = 0
                if log_file:
                    log_file.write(txt + "\n")
                    pending += 1
                    now = time.monotonic()
                    if pending >= 200 or (now - last_flush) >= 0.25:
                        log_file.flush()
                        pending = 0
                        last_flush = now
        finally:
            if log_file:
                log_file.flush()
                log_file.close()

    def _tail_serial(self, serial_file: Path) -> None:
        pos = 0
        while not self._stop_evt.is_set():
            if serial_file.exists():
                try:
                    data = serial_file.read_bytes()
                    if len(data) > pos:
                        chunk = data[pos:].decode("utf-8", "replace")
                        pos = len(data)
                        for line in chunk.splitlines():
                            self.serial_log.append(line)
                except OSError:
                    pass
            time.sleep(0.15)

    def _watch_scanout(self, ppm_path: Path) -> None:
        last_mtime_ns = 0
        while not self._stop_evt.is_set():
            try:
                st = ppm_path.stat()
                if st.st_size > 16 and st.st_mtime_ns != last_mtime_ns:
                    raw = ppm_path.read_bytes()
                    if raw.startswith(b"P6\n"):
                        nl1 = raw.index(b"\n")
                        nl2 = raw.index(b"\n", nl1 + 1)
                        nl3 = raw.index(b"\n", nl2 + 1)
                        w, h = map(int, raw[nl1 + 1:nl2].split())
                        px = raw[nl3 + 1:]
                        if len(px) == w * h * 3:
                            last_mtime_ns = st.st_mtime_ns
                            now = time.monotonic()
                            self.composed_frames += 1
                            self.composed_times.append(now)
                            sig = (w, h, zlib.crc32(px[::97]))
                            if sig == self._last_frame_sig:
                                continue  # identical LCD: no new frame for clients
                            self._last_frame_sig = sig
                            with self.frame_cond:
                                self.frame_seq += 1
                                self.frame_w = w
                                self.frame_h = h
                                self.frame_rgb = px
                                self.frame_times.append(now)
                                if len(self.frame_times) >= 2:
                                    dt = self.frame_times[-1] - self.frame_times[0]
                                    self.fps = (len(self.frame_times) - 1) / dt if dt > 0 else 0.0
                                self.frame_cond.notify_all()
            except (OSError, ValueError):
                pass
            time.sleep(0.03)

    def _qmp_lifecycle(self, proc: subprocess.Popen, qmp: QMPClient) -> None:
        try:
            qmp.connect(timeout_s=15.0)
            for prop in ("serial-audio-register-retention",):
                try:
                    qmp.cmd("qom-set", {"path": "/machine", "property": prop, "value": True})
                except Exception:
                    pass
            for ch in range(5):
                try:
                    qmp.cmd("qom-set", {
                        "path": "/machine",
                        "property": "serial5-audio-sample-input",
                        "value": f"{ch}:0:0:0:0",
                    })
                except Exception:
                    pass
            with self.lock:
                if self.proc is proc:
                    self.state = "running"
        except Exception as e:
            with self.lock:
                if self.proc is proc:
                    self.state = "stopped"
                    self.detail = str(e)
            return

        while not self._stop_evt.is_set() and proc.poll() is None:
            try:
                mcu_raw = qmp.cmd("qom-get", {"path": "/machine", "property": "zr-mcu-state"})
                if isinstance(mcu_raw, str):
                    self.mcu_state = json.loads(mcu_raw)
                sc_raw = qmp.cmd("qom-get", {"path": "/machine", "property": "engine1548-scanout-state"})
                if isinstance(sc_raw, str):
                    self.scanout_state = json.loads(sc_raw)
                ln_raw = qmp.cmd("qom-get", {"path": "/machine", "property": "zr-lens-state"})
                if isinstance(ln_raw, str):
                    self.lens_state = json.loads(ln_raw)
                if self.lens_af_active:
                    fo_raw = qmp.cmd("qom-get", {"path": "/machine", "property": "zr-lens-focus-state"})
                    if isinstance(fo_raw, str):
                        self.focus_state = json.loads(fo_raw)
                tc_raw = qmp.cmd("qom-get", {"path": "/machine", "property": "zr-touch-state"})
                if isinstance(tc_raw, str):
                    self.touch_state = json.loads(tc_raw)
                w5_raw = qmp.cmd("qom-get", {"path": "/machine", "property": "wave5-vpu-state"})
                if isinstance(w5_raw, str):
                    self.wave5_state = json.loads(w5_raw)
                self.rec_state = self._read_rec_state()
            except Exception:
                pass
            time.sleep(0.5)

        rc = proc.poll()
        if not self._stop_evt.is_set():
            with self.lock:
                if self.proc is proc:
                    self.state = "stopped"
                    self.detail = f"QEMU exited (rc={rc})"

    def _read_rec_state(self) -> str:
        """What the REC button does now (C2.00 movie flags and shooting state). The firmware
        drops a REC press while the live view or a recording is starting (state 6)."""
        def word(addr: int) -> int:
            return int(self.hmp(f"xp /1wx {addr:#x}").split(":")[1], 16)
        shoot, recording = word(AIControl.SHOOT_STATE_ADDR), word(REC_FLAGS_ADDR) & 0x10
        if recording:
            return {6: "starting", 8: "recording"}.get(shoot, "stopping")
        return "wait" if shoot == 6 else "ready"

    def _send_key_body(self, dial: int | None = None, delta: int = 0) -> None:
        if not self.qmp or self.state not in ("running", "paused"):
            raise RuntimeError("QEMU not running")
        body = bytearray(124)
        body[0] = 1
        body[4] = 1
        body[0x57] = self.selector57
        body[0x12] = self.zoom_lever & 0xFF
        sent = self._key_sent
        for k in sent:
            off = KEY_OFFSETS.get(k)
            if off is not None:
                body[off] = 1
        if "full" in sent:
            body[7] = 1  # full shutter always holds half contact
        if dial in (0, 1) and delta != 0:
            body[11 + dial] = delta & 0xFF
        self.qmp.cmd("qom-set", {
            "path": "/machine",
            "property": "zr-mcu-key-input",
            "value": body.hex(),
        })

    def set_lever(self, value: int, secs: float | None = None) -> dict:
        """Zoom rocker byte (0..16); with secs it returns to 0 (released) afterwards."""
        value = int(value)
        if not 0 <= value <= 16:
            raise ValueError("lever needs 0..16 (0 released, 1..8 W full..light, 9..16 T light..full)")
        if self._lever_timer:
            self._lever_timer.cancel()
            self._lever_timer = None
        self.zoom_lever = value
        self._send_key_body()
        if secs and value:
            def _release():
                self._lever_timer = None
                self.zoom_lever = 0
                try:
                    self._send_key_body()
                except Exception:  # noqa: BLE001 - QEMU stopped meanwhile
                    pass
            self._lever_timer = threading.Timer(max(0.05, min(float(secs), 600.0)), _release)
            self._lever_timer.daemon = True
            self._lever_timer.start()
        return {"zoom_lever": self.zoom_lever, "release_after_s": secs if value else None}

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

    def set_lens(self, attached: bool) -> dict:
        self.lens_attached = bool(attached)
        if self.qmp and self.state in ("running", "paused"):
            self.qmp.cmd("qom-set", {
                "path": "/machine",
                "property": "zr-lens-attached",
                "value": self.lens_attached,
            })
        return {"attached": self.lens_attached}

    MEM_LO, MEM_HI = 0xA00000000, 0xA40000000   # zr.work-ram only (never code/ROM 0x41a00000-0x44ffffff)

    def mem_read(self, addr: int, n: int) -> bytes:
        """Read n bytes of guest physical RAM (HMP xp, 32-bit words)."""
        if not self.qmp or self.state not in ("running", "paused"):
            raise RuntimeError("not running")
        a0 = addr & ~3
        words = (addr + n - a0 + 3) // 4
        out = bytearray()
        txt = self.hmp(f"xp /{words}wx {a0:#x}")
        for line in txt.splitlines():
            if ":" in line:
                for w in line.split(":", 1)[1].split():
                    out += int(w, 16).to_bytes(4, "little")
        return bytes(out[addr - a0:addr - a0 + n])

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
        if not self.qmp or self.state not in ("running", "paused"):
            raise RuntimeError("QEMU not running")
        if mf_switch is not None:
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-lens-mf-switch",
                                     "value": bool(mf_switch)})
        if pos is not None:
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-lens-focus",
                                     "value": max(0, min(1000, int(pos)))})
        if delta:
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-lens-focus-ring",
                                     "value": max(-1000, min(1000, int(delta)))})
        raw = self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-lens-focus-state"})
        if isinstance(raw, str):
            self.focus_state = json.loads(raw)
        return {"focus": self.focus_state}

    def set_battery(self, pct: int) -> dict:
        pct = int(pct)
        if not 0 <= pct <= 100:
            raise ValueError("battery needs 0..100 %")
        self.battery_pct = pct
        if self.qmp and self.state in ("running", "paused"):
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-battery", "value": str(pct)})
        return {"battery_pct": self.battery_pct}

    AUDIO_TYPES = ("off", "tone", "noise", "pink", "sweep", "clip", "mix", "speech")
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
            self._pending_mountains = False
            return True

    def set_scene(self, spec: str, mode: str = "native", max_frames: int = 16) -> dict:
        """Select a synthetic test scene or real media source (PNG/DNG/MOV/R3D/NEV/NZ9RAW1)."""
        from scene_loader import resolve_scene_spec
        resolved = resolve_scene_spec(spec, self.runs_root / "scene-cache", mode=mode, max_frames=max_frames)
        with self._scene_lock:
            if self.qmp and self.state in ("running", "paused"):
                self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-scene", "value": resolved})
            self.scene = spec or "fixture"
            self.scene_mode = mode or "native"
            self._pending_mountains = False
        return self.scene_state()

    def scene_state(self) -> dict:
        st: dict = {"scene": self.scene, "mode": self.scene_mode}
        if self.qmp and self.state in ("running", "paused"):
            try:
                st["model"] = json.loads(self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-scene-state"}))
            except Exception:
                pass
        return st

    def set_faces(self, spec: str) -> dict:
        """Configure synthetic NN face detector injection (off|scene|top|mid|bottom|x,y,w,h;...)."""
        self.faces = (spec or "off").strip()
        if self.qmp and self.state in ("running", "paused"):
            self.qmp.cmd("qom-set", {"path": "/machine", "property": "zr-faces", "value": self.faces})
        return self.faces_state()

    def faces_state(self) -> dict:
        st: dict = {"faces": self.faces}
        if self.qmp and self.state in ("running", "paused"):
            try:
                st["model"] = json.loads(self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-faces-state"}))
            except Exception:
                pass
        return st

    def pdaf_state(self) -> dict:
        st: dict = {"pdaf": pdaf_enabled() and not self.recovery_lens}
        if self.qmp and self.state in ("running", "paused"):
            try:
                st["model"] = json.loads(self.qmp.cmd("qom-get", {"path": "/machine", "property": "zr-pdaf-state"}))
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

    def set_touch(self, points: str) -> dict:
        if not self.qmp or self.state not in ("running", "paused"):
            raise RuntimeError("QEMU not running")
        val = (points or "").strip()
        self.qmp.cmd("qom-set", {
            "path": "/machine",
            "property": "zr-touch",
            "value": val,
        })
        return {"touch": val}

    def handle_card(self, action: str) -> dict:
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
            create_exfat_card(self.card_path)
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
        self.selector57 = 2 if mode == "photo" else 1
        self._send_key_body()
        return mode

    def set_keys(self, keys: list[str]) -> list[str]:
        invalid = [k for k in keys if k not in KEY_OFFSETS]
        if invalid:
            raise ValueError(f"Unknown key(s): {', '.join(invalid)}")
        self.held_keys = set(keys)
        self._queue_keys()
        return sorted(self.held_keys)

    def _reset_keys(self) -> None:
        with self._key_cv:
            self.held_keys.clear()
            self._key_queue.clear()
            self._key_sent = frozenset()
            self._key_changed.clear()
            self._key_cv.notify_all()

    def _queue_keys(self) -> None:
        if not self.qmp or self.state not in ("running", "paused"):
            raise RuntimeError("QEMU not running")
        with self._key_cv:
            self._key_queue.append(frozenset(self.held_keys))
            if not self._key_thread:
                self._key_thread = threading.Thread(target=self._key_worker, daemon=True, name="keys")
                self._key_thread.start()
            self._key_cv.notify_all()

    def _guest_ns(self) -> int | None:
        """Guest virtual time, None when the machine does not report it."""
        try:
            raw = self.qmp.cmd("qom-get", {"path": "/machine", "property": "raw-pipeline-state"})
            return int(json.loads(raw)["now_ns"])
        except Exception:  # noqa: BLE001 - older binary or QEMU stopped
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
                target = self._key_queue.popleft()
                proc, sent, since = self.proc, self._key_sent, dict(self._key_changed)
            changed = target ^ sent
            if not changed:
                continue
            for k in changed:
                if k in since:
                    self._wait_guest(since[k], KEY_MIN_MS.get(k, KEY_MIN_MS[""]), proc)
            with self._key_cv:
                if self.proc is not proc or self._key_sent is not sent:
                    continue      # power off or restart meanwhile
                self._key_sent = target
            try:
                self._send_key_body()
            except Exception as e:  # noqa: BLE001 - QEMU stopped meanwhile
                print(f"zrui: key state not delivered: {e}", file=sys.stderr, flush=True)
            now = self._guest_ns()
            with self._key_cv:
                if self._key_sent is target:
                    self._key_changed.update(dict.fromkeys(changed, now))

    def _wait_guest(self, since: int | None, ms: int, proc) -> None:
        if since is None:
            time.sleep(0.2)
            return
        end = time.monotonic() + KEY_WAIT_MAX_S
        while self.proc is proc and self.state in ("running", "paused"):
            if self.state == "paused":
                end = time.monotonic() + KEY_WAIT_MAX_S
            now = self._guest_ns()
            if now is None or now - since >= ms * 1_000_000 or time.monotonic() > end:
                return
            time.sleep(0.01)

    def handle_key(self, key: str | None = None, action: str = "tap",
                   dial: int | None = None, delta: int = 0) -> None:
        if dial is not None:
            self._send_key_body(dial=dial, delta=delta)
            return
        if not key or key not in KEY_OFFSETS:
            raise ValueError(f"Unknown key: {key}")
        if action == "down":
            self.held_keys.add(key)
            self._queue_keys()
        elif action == "up":
            self.held_keys.discard(key)
            self._queue_keys()
        elif action == "tap":
            self.held_keys.add(key)
            self._queue_keys()
            self.held_keys.discard(key)
            self._queue_keys()
        else:
            raise ValueError(f"Unknown action: {action}")

    def hmp(self, cmd: str) -> str:
        if not self.qmp:
            raise RuntimeError("QEMU not running")
        res = self.qmp.cmd("human-monitor-command", {"command-line": cmd})
        return str(res or "")

    def screenshot(self) -> dict:
        if not self.run_dir:
            raise RuntimeError("No active run")
        ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
        ppm_path = self.run_dir / "screenshots" / f"zr-{ts}.ppm"
        png_path = self.run_dir / "screenshots" / f"zr-{ts}.png"
        if self.qmp and self.state in ("running", "paused"):
            self.qmp.cmd("screendump", {"filename": str(ppm_path)})
        else:
            with self.frame_cond:
                if not self.frame_rgb:
                    raise RuntimeError("No scanout frame yet")
                hdr = f"P6\n{self.frame_w} {self.frame_h}\n255\n".encode()
                ppm_path.write_bytes(hdr + self.frame_rgb)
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

    def status_dict(self) -> dict:
        return {
            "state": self.state,
            "detail": self.detail,
            "firmware_fault": self.firmware_fault if self.state in ("running", "paused") else "",
            "recovery_lens": self.recovery_lens,
            "run_id": self.run_id,
            "run_dir": str(self.run_dir) if self.run_dir else "",
            "binary": self.binary,
            "pid": self.proc.pid if self.proc and self.proc.poll() is None else None,
            "uptime_s": round(time.monotonic() - self.started_at, 1) if self.started_at and self.state in ("starting", "running", "paused") else 0,
            "fps": round(self.fps, 1),
            "seq": self.frame_seq,
            "width": self.frame_w,
            "height": self.frame_h,
            "held_keys": sorted(self.held_keys),
            "mode_selector": "photo" if self.selector57 == 2 else "video",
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
            "card": {
                "inserted": self.card_inserted,
                "path": str(self.card_path),
                "size_mib": int(self.card_path.stat().st_size // (1024 * 1024)) if self.card_path.is_file() else 0,
            },
            "sd_card": {
                "inserted": self.sd_inserted,
                "path": str(self.sd_path),
                "size_mib": int(self.sd_path.stat().st_size // (1024 * 1024)) if self.sd_path.is_file() else 0,
            },
            "cmdline": " ".join(self.cmdline),
            "preset": self.preset_status,
            "rec": self.rec_state if self.state == "running" else "",
            "boot_mode": self.boot_mode,
            "composed_frames": self.composed_frames,
            # composed LCD frames/s and age of the last one: a static menu still composes
            # (frame_seq stands, composed_frames runs); a frozen display does not
            "composed_fps": self._composed_fps(),
            "composed_age_s": round(time.monotonic() - self.composed_times[-1], 1) if self.composed_times else None,
            "settings_save": self.save_status,
            "playback": self._playback_status(),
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
        if len(ts) < 2 or time.monotonic() - ts[-1] > 5.0:
            return 0.0
        return round((len(ts) - 1) / (ts[-1] - ts[0]), 1) if ts[-1] > ts[0] else 0.0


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
    os.kill(pid, signal.SIGTERM)
    for _ in range(30):
        time.sleep(0.1)
        try:
            os.kill(pid, 0)
        except OSError:
            return {"killed": pid, "signal": "TERM"}
    os.kill(pid, signal.SIGKILL)
    return {"killed": pid, "signal": "KILL"}


def reap_with_parent(child: int, marker: str = "") -> None:
    """QEMU must not outlive this server (SIGKILL, crash, closed terminal): a tiny
    detached shell polls our pid every 5 s and then terminates the QEMU child.
    The child is signalled only if its command line still contains `marker` (this
    run's QMP socket path), so a recycled pid of another session's QEMU is never hit."""
    me = os.getpid()
    guard = ""
    if marker:
        q = shlex.quote(marker)
        guard = f'ps -p {child} -o command= 2>/dev/null | grep -qF -- {q} || exit 0; '
    script = (f"while kill -0 {me} 2>/dev/null; do sleep 5; done; "
              f"{guard}kill -TERM {child} 2>/dev/null; sleep 3; "
              f"{guard}kill -KILL {child} 2>/dev/null")
    try:
        subprocess.Popen(["/bin/sh", "-c", script], stdin=subprocess.DEVNULL,
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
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
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(data)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(data)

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
            if p == "/app.js":
                return self._serve_file(WEB_DIR / "app.js", "application/javascript; charset=utf-8")

            if p == "/api/pdaf":
                return self._send_json(machine.pdaf_state())
            if p == "/api/histogram":
                return self._send_json(machine.histogram_state())
            if p == "/api/status":
                return self._send_json(machine.status_dict())
            if p == "/api/test/sd-fault":
                return self._send_json(machine.sd_fault.status())
            if p == "/api/test/cfe-media":
                return self._send_json(machine.sd_fault.cfe({}))
            if p == "/api/scene":
                return self._send_json(machine.scene_state())
            if p == "/api/faces":
                return self._send_json(machine.faces_state())
            if p == "/api/pdaf":
                return self._send_json(machine.pdaf_state())
            if p == "/api/audio":
                return self._send_json(machine.audio_state())
            if p == "/api/still":
                return self._send_json(machine.still_state())
            if p == "/api/clips":
                from card_clips import list_clips
                try:
                    out = {"card": str(machine.card_path),
                           "clips": [dict(r, slot="cfexpress") for r in list_clips(machine.card_path)]}
                    if machine.sd_inserted and machine.sd_path.is_file():
                        try:
                            out["sd_card"] = str(machine.sd_path)
                            out["sd_clips"] = [dict(r, slot="microsd") for r in list_clips(machine.sd_path)]
                        except Exception as e:  # noqa: BLE001 - e.g. not (yet) exFAT
                            out["sd_error"] = str(e)
                    return self._send_json(out)
                except Exception as e:  # noqa: BLE001
                    return self._send_json({"card": str(machine.card_path), "error": str(e)}, 500)
            if p == "/api/photos":
                from card_clips import list_photos
                try:
                    out = {"card": str(machine.card_path),
                           "photos": [dict(r, slot="cfexpress") for r in list_photos(machine.card_path)]}
                    if machine.sd_inserted and machine.sd_path.is_file():
                        try:
                            out["sd_card"] = str(machine.sd_path)
                            out["sd_photos"] = [dict(r, slot="microsd") for r in list_photos(machine.sd_path)]
                        except Exception as e:  # noqa: BLE001
                            out["sd_error"] = str(e)
                    return self._send_json(out)
                except Exception as e:  # noqa: BLE001
                    return self._send_json({"card": str(machine.card_path), "error": str(e)}, 500)
            if p.startswith("/api/photo/"):
                # GET /api/photo/DCIM/100NIKON/DSC_0001.JPG -> the file bytes from the card
                from card_clips import read_file
                name = urllib.parse.unquote(p[len("/api/photo/"):])
                card = machine.card_path
                if name.lower().startswith("microsd/"):
                    # GET /api/photo/microsd/DCIM/... -> the file from the microSD image
                    card, name = machine.sd_path, name[len("microsd/"):]
                try:
                    data = read_file(card, name)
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

            if p == "/api/logs":
                kind = qs.get("kind", ["stderr"])[0]
                after = int(qs.get("after", ["0"])[0])
                buf = machine.serial_log if kind == "serial" else machine.stderr_log
                seq, lines = buf.since(after)
                return self._send_json({"seq": seq, "lines": lines})

            if p == "/api/frame":
                after = int(qs.get("after", ["0"])[0])
                with machine.frame_cond:
                    if machine.frame_seq <= after:
                        machine.frame_cond.wait(timeout=0.8)
                    if machine.frame_seq <= after or not machine.frame_rgb:
                        self.send_response(204)
                        self.send_header("Content-Length", "0")
                        self.end_headers()
                        return
                    seq = machine.frame_seq
                    w, h = machine.frame_w, machine.frame_h
                    fps = machine.fps
                    rgb = machine.frame_rgb
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(rgb)))
                self.send_header("X-Frame-Seq", str(seq))
                self.send_header("X-Frame-Width", str(w))
                self.send_header("X-Frame-Height", str(h))
                self.send_header("X-Frame-Fps", f"{fps:.1f}")
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(rgb)
                return

            self.send_error(HTTPStatus.NOT_FOUND)

        def do_POST(self):
            parsed = urlparse(self.path)
            p = parsed.path
            machine.last_activity = time.time()
            try:
                body = self._read_json()
                if p == "/api/instances/kill":
                    return self._send_json(kill_instance(int(body["pid"])))
                if p.startswith("/api/ai/"):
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
                        r = ai.shutter_and_wait(bool(body.get("full", True)), hold or 0.6, wait_file)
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
                        return self._send_json(ai.touch(int(body["x"]), int(body["y"])))
                    if op == "zoom":
                        if "value" in body:
                            v = int(body["value"])
                        else:
                            v = machine.lever_value(str(body.get("dir", "T")), int(body.get("speed", 1)))
                        hold = body.get("hold", 1.0)
                        r = machine.set_lever(v, float(hold) if hold else None)
                        time.sleep(min(float(hold or 0), 30.0) + 0.5 if hold else 0.5)
                        return self._send_json({**r, **ai.state()})
                    if op == "dial":
                        return self._send_json(ai.dial(int(body.get("dial", 0)), int(body.get("delta", 1))))
                    if op == "preset":
                        name = str(body["name"])
                        presets = load_presets()
                        if name not in presets:
                            return self._send_json({"error": f"unknown preset {name}; have {sorted(presets)}"}, 404)
                        steps = [dict(st) for st in presets[name]["steps"]]
                        if body.get("count") is not None:
                            for st in steps:
                                if st.get("op") == "photo_series":
                                    st["count"] = int(body["count"])
                        try:
                            res = ai.run_recipe(steps, f"preset {name}",
                                                float(body["wait"]) if body.get("wait") is not None else None)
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
                if p == "/api/power":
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
                            restart=True, name=str(body.get("name", "")),
                            wait=bool(body.get("wait", False))))
                    recovery = body.get("recovery_lens") is True
                    if recovery and (machine.firmware_fault != "DSPS1" or body.get("run_id") != machine.run_id):
                        raise ValueError("DSPS1 recovery requires the current failed run")
                    machine.restart(recovery_lens=recovery)
                    return self._send_json(machine.status_dict())
                if p == "/api/settings/save":
                    return self._send_json(machine.save_settings(
                        restart=bool(body.get("restart", True)), name=str(body.get("name", "")),
                        timeout=float(body.get("timeout", 900)), wait=bool(body.get("wait", False))))
                if p == "/api/pause":
                    st = machine.toggle_pause()
                    return self._send_json({"state": st})
                if p == "/api/battery":
                    return self._send_json({"ok": True, **machine.set_battery(int(body.get("pct", 87)))})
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
                        r.update(machine.set_lens(bool(body.get("attached", True))))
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
                    return self._send_json({"ok": True, **machine.set_touch(pts or "up")})
                if p == "/api/card":
                    return self._send_json({"ok": True, **machine.handle_card(str(body.get("action", "attach")))})
                if p == "/api/test/sd-fault":
                    return self._send_json(machine.sd_fault.run(body))
                if p == "/api/test/cfe-media":
                    return self._send_json(machine.sd_fault.cfe(body))
                if p == "/api/selector":
                    # Through the menu: a direct flip from live view stops the scanout.
                    r = ai.mode(str(body.get("mode", "photo")))
                    return self._send_json({"ok": True, **r})
                if p == "/api/keys":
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
                    machine.handle_key(
                        key=body.get("key"),
                        action=body.get("action", "tap"),
                        dial=body.get("dial"),
                        delta=int(body.get("delta", 0)),
                    )
                    return self._send_json({"ok": True, "held_keys": sorted(machine.held_keys)})
                if p == "/api/hmp":
                    cmd = str(body.get("cmd", "")).strip()
                    if not cmd:
                        return self._send_json({"output": ""})
                    if cmd.startswith("qom-get "):
                        prop = cmd.split(None, 1)[1].strip()
                        val = machine.qmp.cmd("qom-get", {"path": "/machine", "property": prop}) if machine.qmp else ""
                        return self._send_json({"output": str(val)})
                    return self._send_json({"output": machine.hmp(cmd)})
                if p == "/api/screenshot":
                    return self._send_json(machine.screenshot())
                if p == "/api/logs/clear":
                    kind = body.get("kind", "serial")
                    (machine.serial_log if kind == "serial" else machine.stderr_log).clear()
                    return self._send_json({"ok": True})
                self.send_error(HTTPStatus.NOT_FOUND)
            except Exception as e:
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
            if rest.startswith("qom-get "):
                prop = rest.split(None, 1)[1].strip()
                return str(machine.qmp.cmd("qom-get", {"path": "/machine", "property": prop}))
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
    ap = argparse.ArgumentParser(description="zrui — Nikon ZR native QEMU frontend")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8765)
    ap.add_argument("--binary", default=default_qemu_binary(), help="Path to qemu-system-aarch64")
    ap.add_argument("--runs-dir", default=str(DEFAULT_RUNS),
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
    ctl_path = Path(args.ctl) if args.ctl else (runs_dir / "ctl.sock")
    card_path = Path(args.card) if args.card else (runs_dir / "cfexpress-card.raw")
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
    (runs_dir / "server.json").write_text(json.dumps(dict(
        pid=os.getpid(), url=url, ctl=str(ctl_path), root=str(ROOT), record=str(RUN_RECORD),
        started=datetime.datetime.now().isoformat(timespec="seconds"))) + "\n")
    if not args.no_start:
        machine.start()
    print(f"zrui listening on {url} (ctl: {ctl_path}, binary: {args.binary})", flush=True)

    if args.open:
        subprocess.Popen(["open", url])

    def _shutdown(signum, frame):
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
