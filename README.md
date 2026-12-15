<div align="center">

# zr-gui

**The Nikon ZR in a window on your Mac: an emulated camera body you can press, focus and record with.**

[What it is](#what-it-is) · [Added features](#added-on-top-of-z63ui) · [Known limits](#known-bugs-and-limits) · [What you need](#what-you-need) · [Build and run](#build-and-run) · [Credits](#credits)

<img src="docs/images/live-view.png" width="820" alt="zr-gui showing the Nikon ZR live view">

</div>

> [!IMPORTANT]
> **No camera firmware is included, and none can be requested here.** You supply your own decrypted ZR C2.00 firmware and a memory image of your own camera. Without them you can build the emulator and run its tests, but the camera does not start.

## What it is

zr-gui is a **port of [z63ui](https://github.com/WonderLantern/z63-qemu/tree/main/z63ui)**, WonderLantern's desktop front end for the emulated Z6III, to the Nikon ZR. It runs on the ZR machine of [zr-qemu](https://github.com/WonderLantern/zr-qemu), which this repository contains together with the changes needed for firmware C2.00.

The original ARM firmware runs unmodified. Menus, the shooting display and the recorded files come from it. zr-gui draws the camera body around it, feeds the sensor, lens, microphone, battery and cards, and passes on your key presses.

### Much more responsive than plain zr-qemu

zr-qemu drives the firmware through scripts, debugger stops and recorded profiles. It is built to check one prepared workflow. In zr-gui the camera runs freely and the picture is live, so you can simply use it:

- Nothing stops the processor any more. Sensor, lens, microphone and body controls are part of the emulated machine.
- When the firmware only waits for its own timers, the emulator jumps ahead instead of waiting too. Live view is ready in about 8 seconds instead of 24, the first menu opens in about 1.4 seconds instead of 5, and moving in the menu takes about 0.2 seconds.
- The camera screen is drawn about 14 to 16 times a second in live view, and only changed pictures go to the window.

Measured on an M3 Max. The emulator is still slower than a real camera, see [known limits](#known-bugs-and-limits).

It is meant for research and learning. It does not talk to a real camera, and it has no tools for changing or installing firmware.

## Added on top of z63ui

**Camera and window**
- Nikon ZR body, drawn in CSS, with all its buttons, dials, two-stage shutter, zoom rocker and touch screen
- Small native macOS app (Cocoa and WebKit) instead of Go, Bun and MyGo. It also runs in a browser.
- Simple main panel. Everything technical is in Developer tools.
- Setups: one click sets the camera to R3D 6K, N-RAW, H.265 or RAW + JPEG
- Camera settings can be saved and come back after power off
- List of running cameras, with a button to stop them

**What the camera sees and hears**
- Scenes: mountains, colour bars, grey wedge, motion, faces, or your own photo, clip or image sequence
- Autofocus lens with a focus ring and an A/M switch, phase-detect AF and face detection input
- Microphone simulator with speech, tone, noise, sweep and clipping, and a live level meter
- Battery level, CFexpress and microSD cards

**Recording and playback**
- R3D NE, N-RAW and H.265 with proxy files, and JPEG + NEF photos, written to a virtual card by the firmware
- Playback of clips and photos on the camera screen, including its info pages
- List of recorded clips with their frame counts, sizes and timecode

**Automation**
- HTTP API, control socket and an [MCP server](docs/development.md#mcp), so a script or an AI assistant can press keys, read the menu position and take screenshots

<table>
<tr>
<td><img src="docs/images/menu.png" alt="Video recording menu"></td>
<td><img src="docs/images/recording.png" alt="Recording R3D"></td>
</tr>
<tr>
<td align="center">The firmware's own menus</td>
<td align="center">Recording R3D NE</td>
</tr>
</table>

## Known bugs and limits

The most important ones. The full list is in [docs/known-issues.md](docs/known-issues.md).

- Only **Nikon ZR firmware C2.00**. No other version and no other camera.
- Developed and tested only on a Mac with Apple silicon. The GUI does not run on Windows or Linux.
- Slower than a real camera. About 15 seconds of recording give a 4 second clip.
- Image processing, RAW and video encoding are working replacements, not Nikon's algorithms. **Do not judge image quality, exposure, noise or autofocus accuracy from it.**
- The sound in the proxy files is a test tone. ProRes is not recorded.
- H.265 recording sometimes stops or crashes the firmware on a busy Mac.
- The camera cannot wake from standby. Use Restart.
- Nothing was verified against real hardware. A result here is no proof that a camera behaves the same.

## What you need

- Mac with Apple silicon, macOS 13 or newer, Xcode command line tools and [Homebrew](https://brew.sh)
- 5 GB of disk space for the build, and more for recordings
- Your own firmware files, see [docs/firmware-files.md](docs/firmware-files.md):
  - the decrypted MAIN image of ZR firmware C2.00
  - a 256 MiB memory image of your own ZR on C2.00

## Build and run

```sh
brew install python@3.12 ninja meson pkgconf glib pixman dtc jpeg-turbo x264 x265 ffmpeg

# 1. emulator (downloads the original QEMU 10.2.4 source)
python3.12 tools/build.py --jobs 8

# 2. your firmware, stays in the ignored folder firmware/
python3.12 tools/prepare_firmware.py --main /path/to/main-c200.bin --dump /path/to/memory.bin

# 3. the app
sh zrui/macos/build.sh
open zrui/build/ZR.app
```

Or in a browser: `zrui/run.sh --open`

The camera starts in PHOTO and switches itself to VIDEO after about half a minute. Then press <kbd>R</kbd> to record, <kbd>M</kbd> for the menu and <kbd>H</kbd> to focus. All keys are under More › Keyboard shortcuts.

Cards, recordings and logs are in `/tmp/zr-gui`. They may contain parts of the firmware, so keep them private.

## Documentation

- [Firmware files](docs/firmware-files.md)
- [Known issues](docs/known-issues.md)
- [Options, API, MCP and tests](docs/development.md)
- [Rights and licenses](NOTICE.md)

## Credits

Made by **kaconAh**, co-authored by **Claude** (Anthropic), **Antigravity** (Google) and **Codex** (OpenAI). It stands on the work of others. Thank you:

- **[WonderLantern](https://github.com/WonderLantern)** for z63ui, which this app is a port of, for zr-qemu and z9-qemu, the emulated EXPEED 7 camera itself, and for [Fenestra](https://github.com/WonderLantern/Fenestra)
- **[RdWing](https://github.com/RdWing)** for the lossless RAW encoder from z8-qemu, and for z63patch
- **[QEMU](https://www.qemu.org)**, **[LibRaw](https://www.libraw.org)** and Dmitri Sotnikov (N-RAW decoding), **x264** and **x265**

## License

The emulator and tools are GPL-2.0-or-later, see [COPYING](COPYING) and [NOTICE.md](NOTICE.md) for parts with other terms.

This project is not affiliated with, sponsored or endorsed by Nikon or RED. Nikon, ZR, N-RAW, R3D and REDCODE are trademarks of their owners.
