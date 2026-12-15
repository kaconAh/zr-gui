# Firmware files

This repository has no firmware, no data taken from a camera, no keys and no tool that decrypts or extracts anything. Please do not ask for these files in issues and do not attach them.

You need two files:

| File | What it is | Size |
| --- | --- | --- |
| MAIN | Decrypted MAIN image of Nikon ZR firmware **C2.00** | 89,067,221 bytes |
| Memory image | The memory range `0xe16c00000` to `0xe26c00000` read from your own ZR running C2.00 | 268,435,456 bytes |

SHA-256 of the supported MAIN: `3816aedfb282d43a789621a7ace741ef3c2696ea318c35a29f2fdac214682978`

The memory image differs from camera to camera. It holds the factory parameters and lookup tables that are stored in the camera and not in the firmware update, so MAIN alone is not enough.

## Preparing them

```sh
python3.12 tools/prepare_firmware.py --main /path/to/main-c200.bin --dump /path/to/memory.bin
```

Both files are only read. The tool writes these to `firmware/`:

- ten `*.bin` files with the data the firmware expects in its flash memory
- `bars.raw`, a colour bar picture for the sensor
- `launch.json`, the command zr-gui starts QEMU with. It refers to your MAIN by its path, so do not move it afterwards.

`firmware/` is in `.gitignore`. Never publish it.

## Where the emulator uses firmware data

| Data | Where it comes from |
| --- | --- |
| Program, menus, fonts, icons | your MAIN, loaded by QEMU |
| Ten resource files | your memory image and MAIN, through `prepare_firmware.py` |
| Status replies of the autofocus lens | read from your MAIN at start |

If the lens data is not found, the emulator prints a warning and uses a simple manual lens.

## Other firmware

`ZRUI_FIRMWARE=/path/to/image.bin` starts another MAIN with the same memory layout. Addresses in the emulator and in the GUI belong to C2.00, so other versions will not work.
