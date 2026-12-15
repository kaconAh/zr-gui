#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Live regression: REC -> running time -> STOP -> standby after both VIDEO boots.

    python3 tests/live_rec_start.py --firmware main_en.bin --card cfexpress-card.raw \
        --binary .local/build/build/qemu-system-aarch64 --run-record result.json

Runs direct VIDEO (ZRUI_DIRECT_VIDEO=1) and PHOTO -> VIDEO with lens AF, PDAF and
the mountains scene. Every run gets its own directory and card clone. Each REC and
STOP input is sent once; a lost input is a failure and is never repeated. Not part
of tests/run.sh because it needs camera firmware and several minutes per boot.

Firmware words are only read (stock C2.00 and builds that keep its work RAM):
REC flag a03ee2718 bit 4, recorder state a0544ea6c (0 = idle), shooting state
a03f0a4d4. The firmware accepts REC only in shooting state 8 (live view running)
and drops it in 6, the live view restart after boot, MENU exit or a LUT change.
"""
import argparse
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
REC, RECORDER, SHOOTING = 0xa03ee2718, 0xa0544ea6c, 0xa03f0a4d4


class Camera:
    def __init__(self, url):
        self.url = url.rstrip("/")

    def call(self, path, body=None, tries=1):
        data = None if body is None else json.dumps(body).encode()
        for attempt in range(tries):
            try:
                request = urllib.request.Request(f"{self.url}/api/{path}", data,
                                                 {"Content-Type": "application/json"})
                return json.load(urllib.request.urlopen(request, timeout=60))
            except (urllib.error.URLError, TimeoutError):
                if attempt + 1 == tries:
                    raise
                time.sleep(1)

    def word(self, address):  # reads may be repeated, inputs never
        return int.from_bytes(bytes.fromhex(
            self.call("mem", {"addr": hex(address), "len": 4}, 4)["hex"]), "little")

    def recording(self):
        return bool(self.word(REC) & 16)

    def clips(self):
        return {c["path"]: c for c in self.call("clips", tries=4)["clips"]}

    def tracker_jobs(self):
        state = json.loads(self.call("hmp", {"cmd": "qom-get dsp-motion-state"}, 4)["output"])
        return state.get("tracker_requests")

    def press(self, how):
        if how == "touch":
            self.call("ai/touch", {"x": 360, "y": 746})
        else:
            self.call("key", {"key": "movie", "action": "down"})
            time.sleep(.3)
            self.call("key", {"key": "movie", "action": "up"})


def wait(what, condition, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if condition():
            return
        time.sleep(.5)
    raise AssertionError(f"{what}: not reached in {seconds} s")


def cycle(camera, how, record, limit):
    wait("REC available", lambda: camera.word(SHOOTING) == 8, limit)
    before = camera.clips()
    started = time.monotonic()
    camera.press(how)
    wait("REC start", camera.recording, limit)
    time.sleep(record)
    assert camera.recording(), "recording ended on its own"
    camera.press(how)
    wait("return to standby", lambda: not camera.recording() and not camera.word(RECORDER), limit)
    new = {}

    def finished():
        new.clear()
        new.update({k: v for k, v in camera.clips().items() if k not in before})
        return len(new) == 2 and all(c["complete"] for c in new.values())
    wait("closed R3D and MP4", finished, limit)
    frames = {Path(k).suffix.upper(): c["frames"] for k, c in new.items()}
    assert set(frames) == {".R3D", ".MP4"}, f"unexpected files {sorted(new)}"
    assert frames[".R3D"] == frames[".MP4"] > 0, f"frame counts differ: {frames}"
    return frames[".R3D"], round(time.monotonic() - started, 1)


def run(args, boot, how):
    # /tmp: the QMP socket path must stay below 104 bytes on macOS
    directory = Path(tempfile.mkdtemp(prefix=f"zr-rec-{boot}-{how}.", dir="/tmp"))
    card = directory / "cfexpress-card.raw"
    subprocess.run(["cp", *(["-c"] if sys.platform == "darwin" else ["--reflink=auto"]),
                    str(args.card), str(card)], check=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("ZRUI_", "ZR_"))}
    env.update(ZR_QEMU_BINARY=str(args.binary), ZRUI_FIRMWARE=str(args.firmware),
               ZRUI_LENS_AF=args.af, ZRUI_PDAF=args.af, ZRUI_SCENE="mountains",
               ZRUI_PRESET="", ZRUI_NO_CLEANUP="1", ZRUI_IDLE_MIN="30")
    if args.run_record:
        env["ZRUI_RUN_RECORD"] = str(args.run_record)
    if boot == "direct":
        env["ZRUI_DIRECT_VIDEO"] = "1"
    server = subprocess.Popen([sys.executable, "-I", "zrui/server.py", "--port", "0",
                               "--runs-dir", str(directory), "--mode", "video"], cwd=ROOT, env=env,
                              stdout=open(directory / "server.log", "w"), stderr=subprocess.STDOUT)
    try:
        wait("server", (directory / "server.json").exists, 60)
        camera = Camera(json.loads((directory / "server.json").read_text())["url"])

        def ready():
            s = camera.call("status", tries=4)
            assert s["state"] not in ("crashed", "stopped", "error"), f'{s["state"]}: {s.get("detail")}'
            return (s["state"] == "running" and s["mode_selector"] == "video" and s["seq"] > 15 and
                    (boot == "direct" or s["preset"].get("state") == "done"))
        wait("live view", ready, args.limit)
        time.sleep(10)
        results = [cycle(camera, how, args.record, args.limit) for _ in range(args.cycles)]
        log = "".join(p.read_text(errors="replace") for p in directory.glob("zr-*/qemu.log"))
        assert "!! exception" not in log, "firmware exception in qemu.log"
        assert "ZR_DSP_REFUSED" not in log, "DSP command refused, see qemu.log"
        return f"{results} (frames, seconds), tracker jobs {camera.tracker_jobs()}"
    finally:
        server.send_signal(signal.SIGTERM)
        try:
            server.wait(40)
        except subprocess.TimeoutExpired:
            server.kill()
        card.unlink(missing_ok=True)
        print(f"    logs: {directory}")


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--firmware", type=Path, required=True)
    p.add_argument("--card", type=Path, required=True, help="virtual CFE image, cloned per run")
    p.add_argument("--binary", type=Path, default=ROOT / ".local/build/build/qemu-system-aarch64")
    p.add_argument("--run-record", type=Path)
    p.add_argument("--boot", nargs="+", choices=["direct", "menu"], default=["direct", "menu"])
    p.add_argument("--input", nargs="+", choices=["touch", "movie"], default=["touch", "movie"])
    p.add_argument("--af", choices=["0", "1"], default="1")
    p.add_argument("--cycles", type=int, default=2)
    p.add_argument("--record", type=float, default=25, help="host seconds between REC and STOP")
    p.add_argument("--limit", type=float, default=120, help="host seconds for one step")
    args = p.parse_args()
    for name in ("firmware", "card", "binary", "run_record"):
        if getattr(args, name):
            setattr(args, name, getattr(args, name).resolve(strict=True))
    failed = 0
    for boot in args.boot:
        for how in args.input:
            try:
                print(f"PASS {boot} {how}: {run(args, boot, how)}", flush=True)
            except Exception as error:
                failed += 1
                print(f"FAIL {boot} {how}: {type(error).__name__}: {error}", flush=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
