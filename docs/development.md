# Options, API, MCP and tests

`zrui/` is the app (Python server, web page, macOS window), `qemu/` the overlay for QEMU 10.2.4, `tools/` the build and the preparation of firmware files. The server needs only Python 3.12 and no packages. `ffmpeg` is needed for your own scenes.

## Start options

```sh
zrui/run.sh --open                # browser instead of the app
zrui/run.sh --mode photo
zrui/run.sh --preset r3d-6k       # setup after every start
zrui/run.sh --runs-dir /tmp/second --port 0   # a second, independent camera
zrui/run.sh --help
```

Press `D` for Developer tools. Frame Inspector captures changed LCD frames while enabled. Keep its exports private.

### Experimental features

These simulations are off by default. They model state changes inside QEMU and do not require external devices.

| Variable | Meaning |
| --- | --- |
| `ZRUI_LTC_SIM=25` | Generate a 25 fps timecode signal |
| `ZRUI_WIFI_SIM=mesh` | Simulate Wi-Fi events locally |
| `ZRUI_HDMI_MODEL=1`, `ZRUI_USB_MODEL=1` | Enable the corresponding connection model |
| `ZRUI_POWER_MODEL=1` | Enable simulated power events |
| `ZRUI_SNAPSHOT=1` | Cache a ready state for matching launch inputs. Keep snapshots private. |

### Other environment variables

| Variable | Meaning |
| --- | --- |
| `ZRUI_RUNS_DIR`, `--runs-dir` | cards, recordings, logs and settings, default `/tmp/zr-gui` |
| `ZRUI_FIRMWARE` | start another MAIN image |
| `ZR_QEMU_BINARY` | use another QEMU build |
| `ZRUI_FRESH=1` | factory settings |
| `ZRUI_SCENE` | `mountains`, `fixture`, `color-bars`, `gray-wedge`, `motion`, `faces`… or a path to a picture, clip or folder |
| `ZRUI_AUDIO` | `speech`, `tone`, `noise`, `sweep`, `clip` or `off`, with a level, for example `tone:-20` |
| `ZRUI_BATTERY` | battery in percent |
| `ZRUI_LENS_AF=0`, `ZRUI_PDAF=0` | simple manual lens, no phase-detect AF |
| `ZRUI_SD_CARD=1` | microSD card in slot 2 |
| `ZRUI_CARD_MIB` | size of a new CFexpress card, default 65536 |
| `ZRUI_CARD_FILES` | files to copy to a new card, separated by `;` |
| `ZRUI_IDLE_MIN` | stop after this many minutes without use, default 30, 0 = never |
| `ZRUI_VERBOSE_LOG=1` | full QEMU log |

## HTTP

The server listens on 127.0.0.1 only and has no password.

| Request | What it does |
| --- | --- |
| `GET /api/status` | state, frame rate, recording, focus, card |
| `GET /api/clips`, `/api/photos` | files on the cards |
| `GET /api/ai/state`, `/api/ai/screenshot.png` | menu position, picture of the camera screen |
| `POST /api/keys {"keys":["menu"]}` | keys held now, an empty list releases them |
| `POST /api/ai/press {"key":"menu"}` | press and wait until the screen settles |
| `POST /api/ai/preset {"name":"r3d-6k"}` | run a setup, names from `GET /api/presets` |
| `POST /api/ai/record {"action":"start","seconds":10}` | record |
| `POST /api/ai/playback {"action":"open"}` | playback |
| `POST /api/scene {"scene":"color-bars"}` | sensor picture |
| `POST /api/audio`, `/api/battery`, `/api/focus`, `/api/lever`, `/api/lens`, `/api/card` | hardware |
| `POST /api/hmp {"cmd":"info cpus"}` | QEMU monitor |

The same works line by line through the control socket:

```sh
echo "press menu 0.3" | nc -U /tmp/zr-gui/ctl.sock
```

## Setups

`zrui/presets.json` holds recipes: open a menu tab, choose a row, wait, take a picture. Every step is checked on the camera screen. `_menu` defines what the Setup list shows.

## MCP

`zrui/mcp_zrui.py` is an MCP server. With Claude Code, for example:

```sh
claude mcp add zr-gui -- "$(brew --prefix python@3.12)/bin/python3.12" -I "$PWD/zrui/mcp_zrui.py"
```

It offers `zr_state`, `zr_press`, `zr_navigate`, `zr_screenshot`, `zr_preset`, `zr_record`, `zr_playback`, `zr_zoom`, `zr_audio` and more, and starts a camera when none runs.

## Tests

```sh
sh tests/run.sh
```

These need no firmware. With your own firmware prepared you can also record for real, which takes a few minutes:

```sh
python3.12 tests/live_short_rec.py --help
```

## Contributing

Never add firmware, memory images, keys, recordings, logs, or tables copied from any of them. Screenshots show the firmware's menus, so add them only where they explain something.
