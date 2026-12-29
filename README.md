# zr-gui

Run Nikon ZR C2.00 in a desktop window on Apple silicon. Use the camera’s menus, feed a clip into live view, record to a virtual card and play it back inside the emulator.

**Bring your own firmware.** You need the C2.00 MAIN image and a 256 MiB memory dump from your own ZR. The firmware update alone is insufficient. See [required files](docs/firmware-files.md) before building.

![Nikon ZR live view in the macOS app](docs/images/live-view.png)

## Features

- **ZR controls** — Use the touch screen, buttons, dials and zoom rocker. Press `M` for the menu, `P` for playback or `Z` to see the LCD at actual size.
- **Scenes and focus** — Feed a built-in test scene, image, clip or image sequence into live view. Try the simulated lens’s focus ring, phase-detection autofocus (PDAF) and face detection with the camera’s own frames around faces and eyes.
- **Camera presets** — Set up R3D 6K, N-RAW, H.265 or RAW + JPEG through the camera’s own menus.
- **Recording and playback** — Record R3D NE, N-RAW or H.265 video and capture JPEG + NEF photos. Review them in-camera. The emulator supports virtual CFexpress and microSD cards.
- **Audio and power** — Generate a microphone signal and adjust the simulated battery level.
- **Saved settings** — Keep camera settings across restarts.
- **Automation** — Control the emulator through the [HTTP API and control socket](docs/development.md) or the [MCP server](docs/development.md#mcp).

## What’s new

- **Frame Inspector** — Press `D` to open Developer tools, enable the inspector and step through changed LCD frames. Use it to catch a menu or warning that disappears too quickly to read.
- **Recording diagnostics** — Check whether frames are advancing and distinguish a stalled recording from a slow live view.
- **Playback and sound** — Updated RAW previews, H.265 playback and AAC proxy audio. The audio model also supports floating-point PCM.
- **Experimental controls** — Developer tools, Hardware: feed a timecode signal to the microphone input, set the temperature of the camera’s sensors to test its heat warning and switch-off, simulate Wi-Fi answers, HDMI, USB and external power. The camera does not react to HDMI, USB and external power yet. Nothing connects to nearby devices.

## How it works

A Python server connects the browser or native Cocoa/WebKit window to QEMU. The ZR machine model runs C2.00 and simulates the camera body, lens, sensor and audio hardware without GDB, qtest or external scripts. By default, QEMU skips idle time with `-icount sleep=off`.

## Build on macOS

```sh
brew install python@3.12 ninja meson pkgconf glib pixman dtc jpeg-turbo x264 x265 ffmpeg

python3.12 tools/build.py --jobs 8        # QEMU 10.2.4 + overlay
python3.12 tools/prepare_firmware.py --main main-c200.bin --dump memory.bin
sh zrui/macos/build.sh                    # zrui/build/ZR.app
```

## Run

Open the desktop app with `open zrui/build/ZR.app` or start the browser interface with `zrui/run.sh --open`. The default mode is VIDEO. Use `zrui/run.sh --open --mode photo` for PHOTO.

Keep your run directory (default `/tmp/zr-gui`) private. Virtual cards, snapshots, logs and diagnostic exports can contain camera data. Run `sh tests/run.sh` to test the project without firmware.

## Limitations

- Emulation can run slower than real time.
- Image processing, codecs and autofocus are approximations. The emulator cannot predict image quality, exposure or focus accuracy on a real ZR.
- H.265 recording can stop or crash the guest on a busy Mac. ProRes recording and wake from standby remain unsupported.

See [known issues](docs/known-issues.md) for details. Report anything else in [Issues](https://github.com/kaconAh/zr-gui/issues), without firmware or camera files.

## Credits

Port of [z63ui](https://github.com/WonderLantern/z63-qemu/tree/main/z63ui) to the ZR, built on [zr-qemu](https://github.com/WonderLantern/zr-qemu).

Author: kaconAh. Co-authored by Claude, Antigravity and Codex.

- [WonderLantern](https://github.com/WonderLantern): z63ui, zr-qemu, z9-qemu, Fenestra
- [RdWing](https://github.com/RdWing): lossless RAW encoder from z8-qemu
- [QEMU](https://www.qemu.org), [LibRaw](https://www.libraw.org) (Dmitri Sotnikov), x264, x265

## License

GPL-2.0-or-later, exceptions in [NOTICE.md](NOTICE.md). Not affiliated with Nikon or RED.
