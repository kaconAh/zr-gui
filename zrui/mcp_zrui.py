#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""MCP server (stdio) that lets Claude drive the emulated Nikon ZR through zrui.

Every input tool waits until the native LCD reacted and settled, then returns
the detected menu state (open/tab/row) and, by default, a screenshot. Talks to
a running zrui over HTTP; finds it via its control socket, or starts a
headless one (no window) when none is running.

    claude mcp add zrui -- python3.12 -I <repo>/zrui/mcp_zrui.py
Env: ZRUI_URL (skip discovery), ZRUI_RUNS_DIR (default /tmp/zr-gui).
"""
import base64
import json
import os
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
RUNS = Path(os.environ.get("ZRUI_RUNS_DIR", "/tmp/zr-gui"))
KEYS = ["menu", "i", "up", "down", "left", "right", "center", "half", "full", "movie",
        "liveview", "exp-mode", "release-mode", "fn2", "fn3", "fn4",
        "play", "delete", "info", "protect", "ok", "zoom-in", "thumbnail", "disp", "af-on"]
_url = os.environ.get("ZRUI_URL")


def _ctl(line, timeout=1.0):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
        c.settimeout(timeout)
        c.connect(str(RUNS / "ctl.sock"))
        c.sendall((line + "\n").encode())
        buf = b""
        while not buf.endswith(b"\n"):
            d = c.recv(65536)
            if not d:
                break
            buf += d
    return json.loads(buf or b"null")


def url(launch=True):
    global _url
    if _url:
        return _url
    try:
        r = _ctl("url")
        if isinstance(r, dict) and r.get("ok"):
            _url = r["ok"]
            return _url
    except (OSError, ValueError):
        pass
    if not launch:
        raise RuntimeError("zrui is not running")
    RUNS.mkdir(parents=True, exist_ok=True)
    log = open(RUNS / "mcp-launched-zrui.log", "ab")
    subprocess.Popen([sys.executable, "-I", str(HERE / "server.py"), "--port", "0",
                      "--runs-dir", str(RUNS)], stdout=log, stderr=log,
                     stdin=subprocess.DEVNULL, start_new_session=True)
    for _ in range(150):
        time.sleep(0.2)
        try:
            r = _ctl("url")
            if isinstance(r, dict) and r.get("ok"):
                _url = r["ok"]
                return _url
        except (OSError, ValueError):
            pass
    raise RuntimeError(f"zrui did not start; see {RUNS / 'mcp-launched-zrui.log'}")


def http(path, body=None, timeout=300, _retry=True):
    req = urllib.request.Request(url() + path, data=None if body is None else json.dumps(body).encode(),
                                 headers={"Content-Type": "application/json"},
                                 method="GET" if body is None else "POST")
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.read(), r.headers.get("Content-Type", "")
    except urllib.error.HTTPError as e:
        raise RuntimeError(e.read().decode(errors="replace") or str(e))
    except urllib.error.URLError:
        global _url
        _url = None
        # zrui may have shut itself down when idle (ZRUI_IDLE_MIN): relaunch once.
        if _retry and not os.environ.get("ZRUI_URL"):
            return http(path, body, timeout, _retry=False)
        raise


def jget(path):
    return json.loads(http(path)[0])


def jpost(path, body):
    out = json.loads(http(path, body)[0])
    if isinstance(out, dict) and out.get("error"):
        raise RuntimeError(out["error"])
    return out


def wait_running(timeout=90):
    t0 = time.time()
    while time.time() - t0 < timeout:
        st = jget("/api/ai/state")
        if st.get("state") == "running" and st.get("frame_seq", 0) > 30:
            return st
        time.sleep(0.5)
    return st


def shot(scale):
    data, _ = http(f"/api/ai/screenshot.png?scale={int(scale)}")
    return {"type": "image", "data": base64.b64encode(data).decode(), "mimeType": "image/png"}


SHOT = {"type": "boolean", "description": "Attach a screenshot of the LCD after the action (default true)"}
SCALE = {"type": "integer", "description": "Screenshot downscale 1 (1280x800) .. 4; default 2 (640x400)"}
TOOLS = [
    dict(name="zr_state", description="Camera emulator state: running/stopped, photo/video selector, fps, and the "
         "native menu state detected from the LCD (menu_open, highlighted tab 0..6 in the left strip, highlighted "
         "row 0..6). Starts zrui headless if it is not running.",
         inputSchema={"type": "object", "properties": {}}),
    dict(name="zr_screenshot", description="Current 1280x800 ZR LCD as PNG.",
         inputSchema={"type": "object", "properties": {"scale": SCALE}}),
    dict(name="zr_press", description="Press one camera button (hold, release), wait until the LCD reacted and "
         "settled, return menu state (+screenshot). Keys: " + ", ".join(KEYS) + ". 'half'/'full' are the shutter, "
         "'center' is OK; for the shutter prefer zr_shutter. 'play' is the ZR playback button (ID_SW1_PLAY; "
         "'liveview' is ID_SW1_LIVEVIEW, no visible effect on ZR); in playback left/right browse, 'disp' cycles the info "
         "displays (histogram/RGB), 'delete' deletes, 'thumbnail'/'zoom-in' index/zoom, 'ok' (ID_SW1_OK) starts a movie clip. MENU opens the menu; inside the menu MENU only moves focus to "
         "the tab strip - close the menu with 'half' (half-press). 'changed':false means the press had no visible "
         "effect (retry or check state). Use hold>=1 for long presses.",
         inputSchema={"type": "object", "required": ["key"], "properties": {
             "key": {"type": "string", "enum": KEYS}, "hold": {"type": "number", "description": "omit = adaptive (held until the LCD reacts); >1.2 = long press of that many seconds"},
             "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_navigate", description="Press a sequence of buttons one by one, each waiting for the LCD to "
         "settle (reliable menu navigation). Returns per-step menu focus (tabs/list), tab 0..6 and visible row 0..6, "
         "and a final screenshot. In the menu: left from the list goes to the tab strip, up/down picks a tab, right "
         "enters its list, center/right opens an item, 'half' leaves the menu. Example: "
         "[\"menu\",\"left\",\"down\",\"right\",\"down\",\"center\"].",
         inputSchema={"type": "object", "required": ["keys"], "properties": {
             "keys": {"type": "array", "items": {"type": "string", "enum": KEYS}},
             "hold": {"type": "number"}, "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_shutter", description="Shutter release in the real contact order (half-press, +full for "
         "`hold` s, back to half, release). full=false = half-press only (AF, or leave the menu). Takes a photo in "
         "PHOTO mode. For VIDEO recording use zr_record.",
         inputSchema={"type": "object", "properties": {"full": {"type": "boolean"}, "hold": {"type": "number"},
                                                       "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_mode", description="Flip the PHOTO/VIDEO selector switch and wait for the LCD to settle "
         "(done through the open menu: a direct flip from live view freezes the emulated scanout).",
         inputSchema={"type": "object", "required": ["mode"], "properties": {
             "mode": {"type": "string", "enum": ["photo", "video"]}, "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_touch", description="Tap the touchscreen at LCD pixel (x 0..1279, y 0..799), wait to settle.",
         inputSchema={"type": "object", "required": ["x", "y"], "properties": {
             "x": {"type": "integer"}, "y": {"type": "integer"}, "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_dial", description="Turn a command dial (0 = main/rear, 1 = sub/front) by delta clicks.",
         inputSchema={"type": "object", "required": ["delta"], "properties": {
             "dial": {"type": "integer", "enum": [0, 1]}, "delta": {"type": "integer"},
             "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_zoom", description="Zoom rocker (MCU key byte 0x12): dir T or W, speed 1 (light) .. 8 (full), "
         "held for hold seconds then released (hold 0 = keep holding; value 0..16 sets the raw byte instead).",
         inputSchema={"type": "object", "properties": {
             "dir": {"type": "string", "enum": ["T", "W"]}, "speed": {"type": "integer", "minimum": 1, "maximum": 8},
             "hold": {"type": "number"}, "value": {"type": "integer", "minimum": 0, "maximum": 16},
             "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_wait", description="Wait until the LCD stops changing (e.g. after REC start or boot).",
         inputSchema={"type": "object", "properties": {"timeout": {"type": "number"}, "screenshot": SHOT,
                                                         "scale": SCALE}}),
    dict(name="zr_playback", description="Playback (the ZR playback button, firmware ID_SW1_PLAY): action open "
         "(enter playback: last picture/clip, or 'Folder contains no pictures.'), close (half-press back to live "
         "view), next/prev (right/left: browse clips), info_next/info_prev (down/up: photo info pages incl. RGB "
         "histogram), play (OK key: start movie playback via Wave5 HEVC/H.264 decoder), pause (down: pause/resume "
         "movie), stop (up: stop movie back to preview), seek_fwd/seek_back/step_fwd/step_back (right/left: seek "
         "or step frame by frame when paused), disp, zoom_in, thumbnail, info; count repeats the key. "
         "open/close wait up to timeout s (default 90) for the LCD: the emulator needs 10-60 s to switch.",
         inputSchema={"type": "object", "properties": {
             "action": {"type": "string", "enum": ["open", "close", "next", "prev", "info_next", "info_prev",
                                                   "play", "pause", "stop", "seek_fwd", "seek_back",
                                                   "step_fwd", "step_back", "disp", "zoom_in", "thumbnail", "info"]},
             "count": {"type": "integer", "minimum": 1, "maximum": 50}, "timeout": {"type": "number"},
             "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_clips", description="List the video clips on the virtual card (read-only): path, codec, "
         "width x height, frames, seconds, fps (R3D NE FX 6K is coded 6060x3410).",
         inputSchema={"type": "object", "properties": {}}),
    dict(name="zr_preset", description="Run a named camera setup recipe from zrui/presets.json (e.g. r3d, "
         "nraw, h265, photo, video); every menu step is verified on the LCD. Without name: list presets.",
         inputSchema={"type": "object", "properties": {"name": {"type": "string"}, "screenshot": SHOT,
                                                         "scale": SCALE}}),
    dict(name="zr_recipe", description="Run ad-hoc recipe steps (same ops as presets.json: mode{mode}, "
         "menu_item{tab,item}, choose{option}, keys{keys}, close, wait{s}, shutter{full,hold}).",
         inputSchema={"type": "object", "required": ["steps"], "properties": {
             "steps": {"type": "array", "items": {"type": "object"}}, "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_instances", description="List every zrui server and ZR QEMU on this Mac (CPU %, RAM, firmware, "
         "orphans); with kill=<pid> stop one (never the instance this MCP drives).",
         inputSchema={"type": "object", "properties": {"kill": {"type": "integer"}}}),
    dict(name="zr_record", description="VIDEO recording: action start | stop | toggle; with seconds = record "
         "that many wall-clock seconds then stop (virtual time runs slower: ~10 s wall = ~1 s of clip). Start "
         "restarts the live view first (MENU, half) because REC in a long-running R3D live view crashes this "
         "emulator. Mic on (Audio input sensitivity != 0) still interrupts the clip after ~21 frames (no audio "
         "packets yet); preset mic-off records without audio. Returns 'recording' read from the LCD.",
         inputSchema={"type": "object", "properties": {
             "action": {"type": "string", "enum": ["start", "stop", "toggle"]},
             "seconds": {"type": "number"}, "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_battery", description="Set the emulated battery charge in % (Setup > Battery info, OSD BATT). "
         "Without pct: return the current value.",
         inputSchema={"type": "object", "properties": {"pct": {"type": "integer", "minimum": 0, "maximum": 100},
                                                         "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_audio", description="Synthetic microphone signal (left and right differ). It drives the camera's "
         "LV audio meter (through the serial5 RX level registers) and the PCM "
         "capture. type: speech (= mix: random scenes, speech-like bursts, occasional clipping peaks), noise, "
         "pink, tone (1 kHz L / 440 Hz R), sweep (-60..0 dB ramp), clip (full scale: bars into the red), off "
         "(silence). level_db = nominal peak dBFS (-60..0), balance -1 (left only) .. +1 (right only). "
         "Without type: return the generator/meter state (live dB and segments L/R).",
         inputSchema={"type": "object", "properties": {
             "type": {"type": "string", "enum": ["speech", "mix", "noise", "pink", "tone", "sweep", "clip", "off"]},
             "level_db": {"type": "number"}, "balance": {"type": "number"},
             "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_mem", description="Read or write guest work RAM (0xa00000000..0xa3fffffff only; firmware "
         "code/ROM is refused). addr hex string; with hex = bytes to write (unaligned edges are "
         "read-modify-write), without hex = read len bytes (max 4096). E.g. AF/detection geometry records in "
         ".data 0xa029ce3d8 / 0xa029cc448.",
         inputSchema={"type": "object", "required": ["addr"], "properties": {
             "addr": {"type": "string"}, "hex": {"type": "string"}, "len": {"type": "integer"}}}),
    dict(name="zr_lens", description="Synthetic Z-mount lens: attached on/off and/or reply overrides "
         "(qom zr-lens-replies, syntax CODE[@OFF]:HEX joined by '+', '' = built-in table). Without args: "
         "lens state incl. command histogram.",
         inputSchema={"type": "object", "properties": {
             "attached": {"type": "boolean"}, "replies": {"type": "string"}}}),
    dict(name="zr_af_mode", description="AF setup through the i menu: focus = AF-S | AF-C | AF-F | MF (stored "
         "setting, verified in the Focus mode panel) and/or area_steps = move in the AF-area strip "
         "(single, wide-s, wide-l, wide-c1, wide-c2, tracking, auto; wraps; from factory auto, -6 = single "
         "point). NOTE FW C2.00 in zrui: the effective focus mode still stays MF.",
         inputSchema={"type": "object", "properties": {
             "focus": {"type": "string", "enum": ["AF-S", "AF-C", "AF-F", "MF"]},
             "area_steps": {"type": "integer"}, "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_af_point", description="Move the AF point in live view: dir up/down/left/right with steps "
         "(multi-selector presses; 'center' = OK resets to centre), or corner tl/tr/bl/br/top/bottom/left/"
         "right/center = tap the touchscreen inside the 3:2 LV image (rect x0,y0,x1,y1 overridable, default "
         "0,0,1120,720).",
         inputSchema={"type": "object", "properties": {
             "dir": {"type": "string", "enum": ["up", "down", "left", "right", "center"]},
             "steps": {"type": "integer"},
             "corner": {"type": "string", "enum": ["tl", "tr", "bl", "br", "top", "bottom", "left", "right",
                                                    "center"]},
             "rect": {"type": "array", "items": {"type": "integer"}}, "screenshot": SHOT, "scale": SCALE}}),
    dict(name="zr_power", description="start / stop / restart the emulated camera. restart = new boot that "
         "replays only settings the firmware already wrote to NOR (menu changes since the last save are lost). "
         "save_restart = power switch off like on the camera (the firmware shuts down and writes the settings "
         "to NOR, ~5-10 s), then boot from them; e.g. preset zoom-iso + save_restart gives role 3 at boot. "
         "Returns when the new boot is running (or the save failed).",
         inputSchema={"type": "object", "required": ["action"], "properties": {
             "action": {"type": "string", "enum": ["start", "stop", "restart", "save_restart"]},
             "screenshot": SHOT, "scale": SCALE}}),
]


def call(name, a):
    want_shot = a.get("screenshot", True)
    scale = a.get("scale", 2)
    if name == "zr_state":
        url()
        res = wait_running(30)
        want_shot = False
    elif name == "zr_screenshot":
        wait_running(60)
        return [shot(a.get("scale", 1))]
    elif name == "zr_press":
        res = jpost("/api/ai/press", {"key": a["key"], "hold": a.get("hold")})
    elif name == "zr_navigate":
        res = jpost("/api/ai/navigate", {"keys": a["keys"], "hold": a.get("hold")})
    elif name == "zr_shutter":
        res = jpost("/api/ai/shutter", {"full": a.get("full", True), "hold": a.get("hold", 0.6)})
    elif name == "zr_mode":
        res = jpost("/api/ai/mode", {"mode": a["mode"]})
    elif name == "zr_touch":
        res = jpost("/api/ai/touch", {"x": a["x"], "y": a["y"]})
    elif name == "zr_dial":
        res = jpost("/api/ai/dial", {"dial": a.get("dial", 0), "delta": a["delta"]})
    elif name == "zr_zoom":
        b = {k: a[k] for k in ("dir", "speed", "hold", "value") if k in a}
        res = jpost("/api/ai/zoom", b)
    elif name == "zr_wait":
        res = jpost("/api/ai/wait", {"timeout": a.get("timeout", 6.0)})
    elif name == "zr_playback":
        res = jpost("/api/ai/playback", {k: a[k] for k in ("action", "count", "timeout") if k in a})
    elif name == "zr_clips":
        res = jget("/api/clips")
        want_shot = False
    elif name == "zr_preset":
        if not a.get("name"):
            return [{"type": "text", "text": json.dumps(jget("/api/presets"), ensure_ascii=False)}]
        # recipes are serialized server-side; queue behind e.g. the boot preset, but stay
        # under the 300 s HTTP timeout (the server then answers 409 busy)
        res = jpost("/api/ai/preset", {"name": a["name"], "wait": 200})
    elif name == "zr_recipe":
        res = jpost("/api/ai/recipe", {"steps": a["steps"], "wait": 200})
    elif name == "zr_instances":
        if a.get("kill"):
            res = jpost("/api/instances/kill", {"pid": int(a["kill"])})
        else:
            res = jget("/api/instances")
        want_shot = False
    elif name == "zr_record":
        res = jpost("/api/ai/record", {"action": a.get("action", "toggle"), "seconds": a.get("seconds")})
    elif name == "zr_battery":
        res = jpost("/api/battery", {"pct": a["pct"]}) if a.get("pct") is not None else \
            {"battery_pct": jget("/api/status").get("battery_pct")}
        want_shot = a.get("screenshot", False)
    elif name == "zr_audio":
        res = jpost("/api/audio", {"type": a["type"], "level_db": a.get("level_db"),
                                   "balance": a.get("balance")}) if a.get("type") else jget("/api/audio")
        want_shot = a.get("screenshot", False)
    elif name == "zr_mem":
        b = {"addr": a["addr"]}
        if a.get("hex"):
            b["hex"] = a["hex"]
        else:
            b["len"] = a.get("len", 16)
        res = jpost("/api/mem", b)
        want_shot = False
    elif name == "zr_lens":
        b = {k: a[k] for k in ("attached", "replies") if k in a}
        if b:
            res = jpost("/api/lens", b)
        else:
            res = {"lens": jget("/api/status").get("lens"),
                   "state": jpost("/api/hmp", {"cmd": "qom-get zr-lens-state"}).get("output")}
        want_shot = a.get("screenshot", False)
    elif name in ("zr_af_mode", "zr_af_point"):
        sys.path.insert(0, str(HERE))
        import af_tools
        z = af_tools.ZR(url())
        res = {}
        if name == "zr_af_mode":
            if a.get("focus"):
                res.update(z.set_focus_mode(a["focus"]))
            if a.get("area_steps"):
                res.update(z.step_af_area(int(a["area_steps"])))
        elif a.get("corner"):
            res = z.touch_corner(a["corner"], tuple(a.get("rect") or af_tools.LV_RECT))
        else:
            d = a.get("dir", "center")
            res = z.move_point(d, a.get("steps", 1) if d != "center" else 1)
    elif name == "zr_power":
        act = a["action"]
        on = jget("/api/ai/state").get("state") in ("running", "starting", "paused")
        if act == "start":
            if not on:
                jpost("/api/power", {})                  # /api/power toggles
        elif act == "stop":
            if on:
                jpost("/api/power", {})
            want_shot = False
        elif act == "save_restart":
            jpost("/api/settings/save", {"restart": True})
            t0 = time.time()
            while True:                                  # usually 5-10 s; the save itself gives up after 300 s
                sv = jget("/api/settings").get("save") or {}
                if sv.get("ok") is True:
                    break
                if sv.get("ok") is False or time.time() - t0 > 330:
                    raise RuntimeError(f"settings save failed: {sv}")
                time.sleep(1)
        else:
            jpost("/api/restart", {})
        res = wait_running(90) if act != "stop" else jget("/api/ai/state")
    else:
        raise ValueError(f"unknown tool {name}")
    out = [{"type": "text", "text": json.dumps(res, ensure_ascii=False)}]
    if want_shot:
        out.append(shot(scale))
    return out


def main():
    for line in sys.stdin:
        if not line.strip():
            continue
        msg = json.loads(line)
        mid, method = msg.get("id"), msg.get("method")
        if mid is None:
            continue                                     # notifications
        try:
            if method == "initialize":
                result = {"protocolVersion": msg.get("params", {}).get("protocolVersion", "2025-06-18"),
                          "capabilities": {"tools": {}},
                          "serverInfo": {"name": "zrui", "version": "1.0"},
                          "instructions": "Drive the emulated Nikon ZR (FW C2.00) LCD. Prefer zr_navigate for "
                          "menus; check tab/row in each result and the screenshot before the next step."}
            elif method == "tools/list":
                result = {"tools": TOOLS}
            elif method == "tools/call":
                p = msg["params"]
                try:
                    result = {"content": call(p["name"], p.get("arguments") or {})}
                except Exception as exc:                 # tool error, not protocol error
                    result = {"content": [{"type": "text", "text": f"error: {exc}"}], "isError": True}
            elif method == "ping":
                result = {}
            else:
                raise ValueError(f"method not found: {method}")
            resp = {"jsonrpc": "2.0", "id": mid, "result": result}
        except Exception as exc:
            resp = {"jsonrpc": "2.0", "id": mid, "error": {"code": -32601, "message": str(exc)}}
        sys.stdout.write(json.dumps(resp) + "\n")
        sys.stdout.flush()


if __name__ == "__main__":
    main()
