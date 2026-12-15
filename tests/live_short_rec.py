#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Live regression: REC -> STOP right after recording starts, then REC again.

    ZR_WAVE5_TRACE=1 python3 tests/live_short_rec.py --card cfexpress-card.raw \
        --qemu .local/build/build/qemu-system-aarch64 --preset r3d-6k --cycles 3 --hold 0

Starts its own server on a free port with an APFS clone of the card. Every cycle waits
for /api/status rec=ready, taps REC once, waits for rec=recording, keeps recording for
--hold seconds of guest time (0 = STOP at once), taps STOP once and waits for ready.
No input is repeated or delayed; a lost press is a failure. Afterwards every clip must
be complete, have the frame rate of the preset and as many proxy as master frames.
With ZR_WAVE5_TRACE=1 the encoder commands of each clip are summarised and checked too:
encoded pictures, last picture (opt=e3), EOS (src=ffffffff) and DESTROY. Use it: the files
of a clip whose encoder never got EOS look correct, and only the next REC crashes.

Without --main the kernel of the launch record is used (stock C2.00). The default start
is PHOTO, then VIDEO through the menu; --direct sets ZRUI_DIRECT_VIDEO=1. Not part of tests/run.sh: it needs camera firmware and minutes per boot.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
# name: recipe in zrui/presets.json, frame rate it selects after a factory start
PRESETS = {
    "r3d-6k": ("r3d-6k", 59.94), "nraw": ("nraw", 59.94), "h265": ("h265", 29.97),
    "h265-5k4-25p": ("h265-5k4-25p", 25),
}
MASTERS = (".R3D", ".NEV", ".MOV")
RAW = (".R3D", ".NEV")
# C2.00 words, only read: recorder state (0 = idle), REC button state (5 = starting,
# 6 = recording, 7 = stopping). rec=recording can show up shortly before button state 6.
RECORDER, BUTTON = 0xa0544ea6c, 0xa02830d48 + 0x240
W5 = re.compile(r"Z9_W5T ns=(\d+) cmd=([0-9a-f]+) idx=(\d+) ok=(\d) .*?opt=([0-9a-f]+) src=([0-9a-f]+)")


class Camera:
    def __init__(self, url, directory, server):
        self.url, self.directory, self.server = url.rstrip("/"), directory, server
        self.offset = 0      # part of qemu.log already searched for an exception

    def call(self, path, body=None, tries=1, timeout=60):
        data = None if body is None else json.dumps(body).encode()
        for attempt in range(tries):
            try:
                request = urllib.request.Request(f"{self.url}/api/{path}", data,
                                                 {"Content-Type": "application/json"})
                return json.load(urllib.request.urlopen(request, timeout=timeout))
            except (urllib.error.URLError, TimeoutError):
                if attempt + 1 == tries:
                    raise
                time.sleep(1)

    def status(self):
        return self.call("status", tries=4)

    def qom(self, name):
        return json.loads(self.call("hmp", {"cmd": f"qom-get {name}"}, 4)["output"])

    def guest(self):  # seconds of guest time
        return self.qom("raw-pipeline-state")["now_ns"] / 1e9

    def word(self, address):
        return int.from_bytes(bytes.fromhex(
            self.call("mem", {"addr": hex(address), "len": 4}, 4)["hex"]), "little")

    def clips(self):
        return {c["path"]: c for c in self.call("clips", tries=4)["clips"]}

    def log(self):
        return "".join(p.read_text(errors="replace")
                       for p in sorted(self.directory.glob("zr-*/qemu.log")))

    def check(self):
        if self.server.poll() is not None:
            raise AssertionError(f"server ended with {self.server.returncode}")
        for path in self.directory.glob("zr-*/qemu.log"):
            with path.open("rb") as stream:
                stream.seek(self.offset)
                data = stream.read()
            at = data.find(b"!! exception !!")
            if at < 0:
                self.offset += max(0, len(data) - 16)
                continue
            time.sleep(1)      # the rest of the dump
            log = path.read_text(errors="replace")
            at = log.index("!! exception !!")
            detail = [re.sub(r"\s+", " ", x).strip(" -*") for x in log[at:at + 1500].splitlines()]
            raise AssertionError("guest exception: " + ", ".join(
                x for x in detail if x.startswith(("task :", "PC :", "FAR")))[:200])

    def wait(self, what, condition, seconds, poll=.1):
        end = time.monotonic() + seconds
        checked = 0
        while True:
            value = condition()
            if value:
                return value
            if time.monotonic() - checked > 1:
                self.check()
                checked = time.monotonic()
            if time.monotonic() > end:
                s = self.status()
                raise AssertionError(f"{what}: not reached in {seconds:g} s (rec={s['rec']}, state={s['state']}, "
                                     f"recorder={self.word(RECORDER)}, button={self.word(BUTTON)})")
            time.sleep(poll)

    def rec(self, *wanted):
        return lambda: self.status()["rec"] in wanted


def encoder_sessions(log):
    """One dict per encoder instance, from CREATE to DESTROY, out of the ZR_WAVE5_TRACE lines."""
    sessions, live = [], {}
    for ns, command, idx, ok, opt, src in W5.findall(log):
        if ok != "1":
            if idx in live:
                live[idx]["refused"] += 1
            continue
        if command == "8":
            live[idx] = dict(pictures=0, last_picture=False, eos=False, destroy=False, refused=0,
                             last_opt="", first=None, last=None)
            sessions.append(live[idx])
        elif idx not in live:
            continue
        elif command == "100" and opt in ("23", "e3"):   # opt=38 only writes the headers
            s = live[idx]
            if src == "ffffffff":
                s["eos"] = True
            else:
                s["pictures"] += 1
                s["last_picture"] |= opt == "e3"
                s["last_opt"] = opt
                s["first"] = s["first"] or int(ns) / 1e9
                s["last"] = int(ns) / 1e9
        elif command == "20":
            live.pop(idx)["destroy"] = int(ns) / 1e9
    return sessions


def cycle(camera, number, args):
    camera.wait(f"cycle {number}: ready before REC", camera.rec("ready"), args.limit)
    row = dict(recorder_at_rec=camera.word(RECORDER), button_at_rec=camera.word(BUTTON), rec=camera.guest())
    camera.call("key", {"key": "movie", "action": "tap"})
    camera.wait(f"cycle {number}: recording", camera.rec("recording"), args.limit)
    if args.active:
        camera.wait(f"cycle {number}: button state 6", lambda: camera.word(BUTTON) == 6, args.limit, .02)
    row["recording"] = now = camera.guest()
    while args.hold and now - row["recording"] < args.hold:
        camera.check()
        assert camera.status()["rec"] == "recording", f"cycle {number}: recording ended on its own"
        time.sleep(.05)
        now = camera.guest()
    row.update(button_at_stop=camera.word(BUTTON), recorder_at_stop=camera.word(RECORDER), stop=camera.guest())
    camera.call("key", {"key": "movie", "action": "tap"})
    # "recording" is still shown until the camera takes the press, so ready means it ended
    camera.wait(f"cycle {number}: ready after STOP", camera.rec("ready"), args.limit)
    row["ready"] = camera.guest()
    print(f"  cycle {number}: guest s REC {row['rec']:.3f}, recording +{row['recording'] - row['rec']:.3f}, "
          f"STOP sent +{row['stop'] - row['recording']:.3f}, ready +{row['ready'] - row['stop']:.3f}; "
          f"at REC recorder={row['recorder_at_rec']} button={row['button_at_rec']}, "
          f"at STOP recorder={row['recorder_at_stop']} button={row['button_at_stop']}", flush=True)
    return row


def new_clips(camera, before):
    return {k: v for k, v in camera.clips().items() if k not in before}


def clip_errors(clips, cycles, fps):
    errors = []
    masters = [p for p in sorted(clips) if Path(p).suffix.upper() in MASTERS]
    if len(masters) != cycles:
        errors.append(f"{len(masters)} new clips, expected {cycles}")
    for path, clip in sorted(clips.items()):
        if not clip.get("complete"):
            errors.append(f"{path} incomplete")
        elif not clip["frames"]:
            errors.append(f"{path} has no frames")
        elif fps and abs((clip["fps"] or 0) - fps) > .02:
            errors.append(f"{path} {clip['fps']} fps, expected {fps}")
    for path in masters:
        if Path(path).suffix.upper() not in RAW:
            continue
        proxy, master = clips.get(str(Path(path).with_suffix(".MP4"))), clips[path]
        if not proxy:
            errors.append(f"{path} has no proxy")
        elif (proxy.get("frames"), proxy.get("fps")) != (master.get("frames"), master.get("fps")):
            errors.append(f"{path} {master.get('frames')} frames {master.get('fps')} fps, "
                          f"proxy {proxy.get('frames')} frames {proxy.get('fps')} fps")
    return errors


def start(args, directory):
    card = directory / "cfexpress-card.raw"
    subprocess.run(["cp", *(["-c"] if sys.platform == "darwin" else ["--reflink=auto"]),
                    str(args.card), str(card)], check=True)
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(("ZRUI_", "ZR_")) or k == "ZR_WAVE5_TRACE"}
    env.update(ZR_QEMU_BINARY=str(args.qemu), ZRUI_NO_CLEANUP="1", ZRUI_IDLE_MIN="30")
    if env.get("ZR_WAVE5_TRACE") == "1":
        env["ZRUI_VERBOSE_LOG"] = "1"      # builds up to 56f5f85 drop Z9_W5T from the quiet log
    if args.main:
        env["ZRUI_FIRMWARE"] = str(args.main)
    if args.run_record:
        env["ZRUI_RUN_RECORD"] = str(args.run_record)
    if args.direct:
        env["ZRUI_DIRECT_VIDEO"] = "1"
    env.update(x.split("=", 1) for x in args.env)
    command = [sys.executable, "-B", "-I", "zrui/server.py", "--port", "0", "--runs-dir", str(directory),
               "--mode", "video"]
    if args.preset:
        command += ["--preset", PRESETS[args.preset][0]]
    with open(directory / "server.log", "w") as log:
        return subprocess.Popen(command, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)


def stop(server, qemu_pid):
    """End only the processes of this run."""
    if server.poll() is None:
        server.send_signal(signal.SIGTERM)
        try:
            server.wait(60)
            return
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
            if qemu_pid:      # child of the killed server
                try:
                    os.kill(qemu_pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass


def run(args, directory):
    fps = args.fps or (PRESETS[args.preset][1] if args.preset else None)
    report = dict(args={k: str(v) for k, v in vars(args).items()}, cycles=[], clips={}, errors=[],
                  qemu_sha256=hashlib.sha256(args.qemu.read_bytes()).hexdigest())
    server, qemu_pid, camera, before = start(args, directory), None, None, None
    try:
        end = time.monotonic() + 60
        while not (directory / "server.json").exists():
            assert server.poll() is None and time.monotonic() < end, "server did not start, see server.log"
            time.sleep(.2)
        info = json.loads((directory / "server.json").read_text())
        assert info["pid"] == server.pid, "server.json is not from this run"
        camera = Camera(info["url"], directory, server)

        def live_view():
            nonlocal qemu_pid
            s = camera.status()
            qemu_pid = s["pid"] or qemu_pid
            assert s["state"] not in ("crashed", "stopped", "error"), f'{s["state"]}: {s.get("detail")}'
            preset = s["preset"]
            assert preset.get("state") != "failed" and "error" not in (preset.get("result") or {}), f"preset: {preset}"
            return (s["state"] == "running" and s["mode_selector"] == "video" and s["seq"] > 15 and
                    ((args.direct and not args.preset) or preset.get("state") == "done"))
        camera.wait("VIDEO live view with the preset", live_view, args.boot_limit, .5)
        kernel = re.search(r"-kernel (\S+)", camera.status()["cmdline"])
        report["kernel"] = kernel and kernel.group(1)
        print(f"  qemu {args.qemu} {report['qemu_sha256'][:12]}\n  kernel {report['kernel']}, start {'direct VIDEO' if args.direct else 'PHOTO -> VIDEO menu'}", flush=True)
        if args.photo_first:
            for mode in ("photo", "video"):
                result = camera.call("ai/mode", {"mode": mode}, timeout=args.boot_limit)
                assert "error" not in result, f"mode {mode}: {result}"
                camera.wait(f"{mode} live view", camera.rec("ready"), args.limit)
        before = set(camera.clips())
        for number in range(1, args.cycles + 1):
            report["cycles"].append(cycle(camera, number, args))

        def written():
            clips = new_clips(camera, before)
            return clips and not clip_errors(clips, args.cycles, None)
        try:
            camera.wait("closed files", written, args.limit, 1)
        except AssertionError as error:
            report["errors"].append(str(error))
    except Exception as error:  # noqa: BLE001 - any failure is a result, the clips are still read below
        report["errors"].append(f"{type(error).__name__}: {error}" if not isinstance(error, AssertionError) else str(error))
    finally:
        try:
            if before is not None:
                report["clips"] = new_clips(camera, before)
                report["errors"] += clip_errors(report["clips"], args.cycles, fps)
        except Exception as error:  # noqa: BLE001
            report["errors"].append(f"clips not readable: {error}")
        stop(server, qemu_pid)
    if camera:
        log = camera.log()
        if "!! exception" in log and not any("guest exception" in e for e in report["errors"]):
            report["errors"].append("guest exception in qemu.log")
        report["encoder"] = encoder_sessions(log)
        if os.environ.get("ZR_WAVE5_TRACE") == "1":
            good = [s for s in report["encoder"] if s["last_picture"] and s["eos"] and s["destroy"]]
            if len(good) != args.cycles:
                report["errors"].append(f"{len(good)} encoder sessions closed with opt=e3, EOS and DESTROY, "
                                        f"expected {args.cycles}")
    return report


def show(report):
    for path, c in sorted(report["clips"].items()):
        print(f"  {path}: {c.get('codec')} {c.get('width')}x{c.get('height')} {c.get('frames')} frames "
              f"{c.get('fps')} fps {'complete' if c.get('complete') else 'INCOMPLETE'}")
    for number, s in enumerate(report.get("encoder", []), 1):
        stop_at = report["cycles"][number - 1]["stop"] if number <= len(report["cycles"]) else None
        after = f", last picture {s['last'] - stop_at:+.3f} s from STOP" if s["last"] and stop_at else ""
        print(f"  encoder {number}: {s['pictures']} pictures, opt=e3 {'yes' if s['last_picture'] else 'NO'}, "
              f"EOS {'yes' if s['eos'] else 'NO'}, DESTROY {s['destroy'] or 'NO'}, refused {s['refused']}{after}")


def main():
    p = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    p.add_argument("--main", type=Path, help="MAIN image (default: kernel of the launch record, stock C2.00)")
    p.add_argument("--card", type=Path, required=True, help="virtual CFE image, cloned for the run")
    p.add_argument("--qemu", type=Path, default=os.environ.get("ZR_QEMU_BINARY") or
                   ROOT / ".local/build/build/qemu-system-aarch64")
    p.add_argument("--run-record", type=Path, help="launch record (default: the one server.py finds)")
    p.add_argument("--preset", choices=[*PRESETS, ""], default="r3d-6k", help="'' = format of the firmware")
    p.add_argument("--fps", type=float, help="expected frame rate (default: of the preset)")
    p.add_argument("--cycles", type=int, default=3)
    p.add_argument("--hold", type=float, default=0, help="guest seconds between rec=recording and STOP")
    p.add_argument("--active", action="store_true",
                   help="count --hold from the firmware's own recording state, which can follow rec=recording")
    p.add_argument("--direct", action="store_true", help="boot straight into VIDEO (ZRUI_DIRECT_VIDEO=1)")
    p.add_argument("--photo-first", action="store_true", help="switch to PHOTO and back to VIDEO before REC")
    p.add_argument("--env", action="append", default=[], metavar="ZRUI_X=1", help="extra server environment")
    p.add_argument("--runs", type=Path, default=Path("/tmp"), help="short parent of the run directory")
    p.add_argument("--keep-card", action="store_true", help="keep the card clone with the clips")
    p.add_argument("--limit", type=float, default=300, help="host seconds for one step")
    p.add_argument("--boot-limit", type=float, default=1200, help="host seconds for boot and preset")
    args = p.parse_args()
    for name in ("main", "card", "qemu", "run_record"):
        if getattr(args, name):
            setattr(args, name, Path(getattr(args, name)).resolve(strict=True))
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))   # runs the cleanup
    args.runs.mkdir(parents=True, exist_ok=True)
    directory = Path(tempfile.mkdtemp(prefix="sr.", dir=args.runs)).resolve()
    if len(os.fsencode(directory / "zr-20261214-000000" / "qmp.sock")) >= 104:
        p.error(f"QMP socket path too long below {directory}, use a shorter --runs")
    print(f"{args.preset or 'firmware format'}, hold {args.hold:g} s, {args.cycles} cycles, {directory}", flush=True)
    try:
        report = run(args, directory)
    finally:
        if not args.keep_card:
            (directory / "cfexpress-card.raw").unlink(missing_ok=True)
    (directory / "result.json").write_text(json.dumps(report, indent=1, default=str) + "\n")
    show(report)
    for error in report["errors"]:
        print(f"  error: {error}")
    print("FAIL" if report["errors"] else "PASS", flush=True)
    return 1 if report["errors"] else 0


if __name__ == "__main__":
    sys.exit(main())
