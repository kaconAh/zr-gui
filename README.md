# zr-gui

Desktop front end for an emulated Nikon ZR (firmware C2.00). Port of [z63ui](https://github.com/WonderLantern/z63-qemu/tree/main/z63ui) to the ZR, on top of [zr-qemu](https://github.com/WonderLantern/zr-qemu).

No camera firmware is included. You need your own, see [docs/firmware-files.md](docs/firmware-files.md).

![Live view](docs/images/live-view.png)

## Differences from z63ui

- ZR body, buttons, dials, zoom rocker and touch screen
- Python server and a Cocoa/WebKit window, no Go, Bun or MyGo
- Presets that set the camera through its menu (R3D 6K, N-RAW, H.265, RAW + JPEG)
- Sensor input: built-in test scenes, or your own image, clip or sequence
- AF lens with focus ring, PDAF and face detection input
- Microphone signal generator, battery level, CFexpress and microSD images
- Recording (R3D NE, N-RAW, H.265, JPEG + NEF) and playback
- Camera settings kept across restarts
- HTTP API, control socket, [MCP server](docs/development.md#mcp)

## Differences from zr-qemu

- Firmware C2.00 instead of C1.11
- Runs without GDB, qtest or scripted peers. Body, lens, sensor and audio peers are in the machine model.
- `-icount sleep=off`: idle time is skipped. On an M3 Max: live view after 8 s (24 s with `sleep=on`), first menu 1.4 s (5 s), LCD about 15 fps.

## Known issues

- Only ZR C2.00. Tested only on macOS, Apple silicon.
- Slower than real time: 15 s of recording gives about 4 s of 25p.
- ISP, RAW, HEVC/AVC and JPEG are functional replacements, not Nikon's algorithms. Not usable for judging image quality, exposure or AF accuracy.
- Proxy audio is a fixed test tone. No ProRes.
- H.265 recording can stop or crash the firmware on a loaded host.
- No wake from standby.
- Not verified against hardware.

More in [docs/known-issues.md](docs/known-issues.md).

## Build

```sh
brew install python@3.12 ninja meson pkgconf glib pixman dtc jpeg-turbo x264 x265 ffmpeg

python3.12 tools/build.py --jobs 8        # QEMU 10.2.4 + overlay
python3.12 tools/prepare_firmware.py --main main-c200.bin --dump memory.bin
sh zrui/macos/build.sh                    # zrui/build/ZR.app
```

## Run

```sh
open zrui/build/ZR.app
zrui/run.sh --open                        # browser
```

It boots in PHOTO and switches to VIDEO after about 30 s. Cards, recordings and logs are in `/tmp/zr-gui`. They can contain firmware data, so do not publish them.

Options, API and tests: [docs/development.md](docs/development.md)

## Credits

Author: kaconAh. Co-authored by Claude, Antigravity and Codex.

- [WonderLantern](https://github.com/WonderLantern): z63ui, zr-qemu, z9-qemu, Fenestra
- [RdWing](https://github.com/RdWing): lossless RAW encoder from z8-qemu
- [QEMU](https://www.qemu.org), [LibRaw](https://www.libraw.org) (Dmitri Sotnikov), x264, x265

## License

GPL-2.0-or-later, exceptions in [NOTICE.md](NOTICE.md). Not affiliated with Nikon or RED.
