#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Prepare the files zr-gui boots from, out of your own Nikon ZR C2.00 camera data.

This repository contains no camera firmware or camera data. You supply:

  --main  the decrypted MAIN image of firmware C2.00
  --dump  a memory image of your own C2.00 camera, 256 MiB from 0xe16c00000

The result (firmware/*.bin, firmware/bars.raw, firmware/launch.json) stays on your
computer. Never publish it.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parent.parent
MAIN_SIZE = 89067221
MAIN_SHA256 = "3816aedfb282d43a789621a7ace741ef3c2696ea318c35a29f2fdac214682978"
DUMP_BASE = 0xE16C00000
DUMP_SIZE = 256 << 20
MAIN_DEFAULT9 = 0x416399A           # default resource 9 inside MAIN
END = b"ENDM"

MACHINE = """
bootstrap-fixtures=on bus-window-fixture=on nand-fixture=on serial-fixture=on i2c-fixture=on
pcie-empty-fixture=on graphics-image-model=on graphics-path-model=on graphics-clear-model=on
multi-io-counter-model=on adc-fixture=on adc-input=256:512:768:1023 serial8-write-clock-peer=8:a02808ac0:262144
serial-write-clock-peer=2:a02808850:262144 zr-sd-empty-fixture=on engine1548-config-model=on
engine1548-control-model=on engine1548-scanout-model=on zr-dsi-command-model=on engine150c-control-model=on
engine150c-stop-model=on event1508-front-model=on event1508-front-boundary-model=on
event1508-front-global-end-model=on event1508-output0-boundary-model=on control1380-model=on
control1380-busy-input=0 zr-primary-bank1-model=on event1508-aux-model=on event1508-aux1-model=on
event1508-global0-model=on event1508-global0-bit10-model=on event1508-global0-bit26-model=on config150d-model=on
engine150d-control-model=on engine150d-readback-input=0:0:0:0:0 event1508-group-model=on
event1508-command-model=on event1508-aux-config-model=on event1508-aux-status-input=0:0:0:0:0:0:0:0
stream154c-stop-model=on zr-lcd-control-fixture=on zr-orientation-fixture=on image-bank-model=on
engine1543-control-model=on engine151-control-model=on raw-pipeline-model=on statistics-model=on
primary-empty-end-model=on event1508-front-address-model=on primary19d-config-model=on
primary19bc-config-model=on primary194-config-model=on primary194-submit-model=on primary19bc-submit-model=on
primary19d-submit-model=on secondary150d-submit-model=on primary-parameter-control-model=on
task1500-control-model=on engine152-control-model=on event1508-channel-model=on event1508-aux-model=on
event1508-global0-model=on event1508-timing-model=on event1508-timing-period-ns=33333333
event1508-global0-paired-boundary=on event1508-stop-model=on zr-secondary-resample-model=on
raw-source-boundary-model=on raw-pipeline-1514-completion-model=on raw-pipeline-151c-completion-model=on
raw-pipeline-input-pair-model=on event1508-secondary-timing-model=on primary-d980-config-model=on
primary-d980-stream-model=on primary-d980-single-frame-model=on primary-d980-source-notify-model=on
primary-d980-prepared-start-model=on primary-d980-channel-boundary-model=on primary-capture-direct-stop-model=on
engine1543-capture-control-model=on engine1543-video-control-model=on engine151-video-stream-model=on
video-secondary-isp-model=on video-source-ram-model=on video-main-output-model=on video-preview-ram-model=on
event1508-programmed-clock-model=on video-secondary-sensor-model=on video-secondary-source-end-model=on
video-receiver-before-supplier-model=on video-primary-boundaries-model=on video-raw-receiver-banks-model=on
video-raw-packet-ring-model=on video-primary-input-boundary-model=on engine151-active-program-model=on
video-peripheral-control-model=on engine152c-stream-receiver-model=on video-raw-transport-model=on
video-raw-he-codec-model=on video-raw-queued-input-model=on video-secondary-parallel-model=on
task1500-global-pulse-model=on serial5-audio-idle-drain-model=on video-forced-stop-model=on
video-backend-drain-model=on backend-program-epoch-model=on video-nr-reset-model=on video-initial-reset-model=on
video-processing-config-model=on dsp-boot-mailbox-model=on dsp-ram-aperture-fixture=on dsp-session-init-model=on
dsp-motion-functional-model=on dsp-correction-init-model=on wave5-vpu-model=on wave5-host-codec-diagnostic=on
wave5-irq=120 engine15e2-config-model=on engine151-capture-pixels-model=on engine151-average-result-model=on
engine15e2-jpeg-model=on low-service-ram-model=on primary-reset-parameter-retention-model=on
primary20-empty-reset-model=on engine15e2-deferred-input-model=on engine15e2-limit-disabled-model=on
engine15e2-result474-model=on engine15e2-preflight-model=on capture-nv16-pipeline-model=on
engine1542-ram-input-control-model=on capture-thumbnail-nv16-model=on low-service-status-input=6
service-controller-model=on service-controller-status-input=32 service-cluster-inputs=16:0:1
primary-d980-packed14-model=on engine153-inplace-identity-model=on engine151-raw-output-model=on
engine152c-config-model=on engine152c-request-model=on engine1544-config-model=on
engine1544-neutral-copy-model=on engine1540-descriptors-model=on engine1540-parameters-model=on
engine1540-control-model=on engine1540-frame-pass-model=on primary-preview-reset-model=on
engine153-alternate-bank-model=on capture-stream-rearm-model=on engine1540-alternate-bank-model=on
engine15e2-alternate-bank-model=on primary-d980-live-single-model=on yuvcmp-config-model=on
yuvcmp-channels-model=on engine153-config-model=on primary-reset-idle-stop-model=on
primary-stopped-source-reset-model=on engine150c-bit2-model=on engine150c-bit6-model=on
primary-metadata14c-input=1 pipeline-aux-zero-input=on primary19bc-zero-results-input=on config1524-model=on
config1524-control100-input=0 engine1524-control-model=on engine1524-mvd-model=on nor-model=on
engine1543-retained-start-model=on service-core-event-model=on pcie-link-diagnostic-mask=4 pcie-dbi-model=on
pcie-ram-dma-input=on pcie-image-ram-dma-input=on pcie-intx-model=on capture-gpio-model=on
""".split()


def ff(n):
    return b"\xff" * n


def resources(main: bytes, dump) -> list[tuple[str, int, bytes]]:
    """(file name, load address, content) of every resource ROM the firmware reads at boot."""
    def mem(offset, length, magic):
        dump.seek(offset)
        data = dump.read(length)
        if len(data) != length or not data.startswith(magic):
            raise ValueError(f"unexpected data at {DUMP_BASE + offset:#x}. Is this a C2.00 memory image "
                             f"that starts at {DUMP_BASE:#x}?")
        return data

    default9 = main[MAIN_DEFAULT9:MAIN_DEFAULT9 + 0x1FFFC]
    if not default9.startswith(b"MOIN"):
        raise ValueError("MAIN has no default resource at the C2.00 offset")
    return [
        ("device-parameters.bin", 0x47E80000, mem(0x648DD80, 0x135000, b"\x10\x20\0\0SZIN")),
        ("resource-13.bin", 0x46DE0000, mem(0x6803D80, 0x1FFFC, b"MIIN") + END),
        ("resource-09.bin", 0x46580000, default9 + END),
        ("resource-56.bin", 0x47040000, mem(0x6909F78, 0x44FFC, b"SHUTTER") + bytes(0x7B000) + END),
        ("resource-64.bin", 0x47FB5000, ff(0xAFFC) + END),
        ("resource-62.bin", 0x47C80000, bytes(0x164FFC) + END + ff(0x9AFFC) + END),
        ("resource-5a.bin", 0x472A0000, mem(0x6727D80, 0xC7000, b"") + ff(0x18FFC) + END),
        ("resource-50.bin", 0x46F20000, bytes(0x14FFC) + END + ff(0xAFFC) + END),
        ("resource-0c.bin", 0x465E0000, mem(0xE73DC00, 0x200000, b"") + ff(0x5FFF8) + bytes(4) + END),
        ("resource-43.bin", 0x46E00100, mem(0x6823E7C, 0x100, b"ACCELE")),
    ]


def color_bars(width=6016, height=4016) -> bytes:
    """14-bit RGGB colour bars (NZ9RAW1), brighter towards the bottom."""
    def lin(v):
        return round((v / 12.92 if v <= .04045 else ((v + .055) / 1.055) ** 2.4) * 16383)
    bars = ((1, 1, 1), (1, 1, 0), (0, 1, 1), (0, 1, 0), (1, 0, 1), (1, 0, 0), (0, 0, 1), (0, 0, 0))
    out = bytearray(struct.pack("<8s6I", b"NZ9RAW1\0", width, height, 14, 0, 0, 16383))
    for y in range(height):
        level = lin(.25 + .75 * y / (height - 1))
        for bar in bars:
            pair = (bar[1], bar[2]) if y & 1 else (bar[0], bar[1])
            out += struct.pack("<2H", pair[0] * level, pair[1] * level) * (width // 16)
    return bytes(out)


def command(out: Path, main: Path, roms) -> list[str]:
    machine = "nikon-zr-lab," + ",".join(MACHINE) + f",statistics-raw={out / 'bars.raw'}"
    argv = ["qemu-system-aarch64", "-M", machine, "-kernel", str(main), "-smp", "4", "-display", "none",
            "-serial", "none", "-monitor", "none", "-no-reboot", "-qmp", "none", "-m", "1024M",
            "-drive", "file=card.raw,if=none,id=card,format=raw",
            "-device", "nvme,drive=card,serial=ZR-GUI-CARD,bus=dw-pcie,addr=0",
            "-accel", "tcg,thread=single", "-icount", "shift=0,sleep=on"]
    for name, address, _ in roms:
        argv += ["-device", f"loader,file={out / name},addr={address:#x},force-raw=on"]
    return argv


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--main", type=Path, required=True, help="decrypted C2.00 MAIN image")
    p.add_argument("--dump", type=Path, required=True, help="256 MiB memory image of your camera")
    p.add_argument("--output", type=Path, default=ROOT / "firmware")
    a = p.parse_args()
    main_path, out = a.main.resolve(), a.output.resolve()
    for path in (main_path, out):
        if "," in str(path):
            p.error("QEMU options cannot hold a comma, use another folder: " + str(path))
    image = main_path.read_bytes()
    if len(image) != MAIN_SIZE or hashlib.sha256(image).hexdigest() != MAIN_SHA256:
        p.error("--main is not the decrypted MAIN of Nikon ZR C2.00. Other versions and cameras are not supported.")
    if a.dump.stat().st_size != DUMP_SIZE:
        p.error(f"--dump must be {DUMP_SIZE} bytes, the range {DUMP_BASE:#x} to {DUMP_BASE + DUMP_SIZE:#x}")
    try:
        with a.dump.open("rb") as dump:
            roms = resources(image, dump)
    except ValueError as e:
        p.error(str(e))
    out.mkdir(parents=True, exist_ok=True)
    for name, _, data in roms:
        (out / name).write_bytes(data)
    (out / "bars.raw").write_bytes(color_bars())
    (out / "launch.json").write_text(json.dumps({"command": command(out, main_path, roms)}, indent=1) + "\n")
    print(f"Ready: {out / 'launch.json'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
