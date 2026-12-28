# SPDX-License-Identifier: GPL-2.0-or-later
"""Integrate only this experimental board into a fresh QEMU 10.2.4 tree."""
from pathlib import Path
import argparse
import shutil
import subprocess
import sys

p = argparse.ArgumentParser()
p.add_argument('source', type=Path)
p.add_argument('--he-library',type=Path,required=True)
a = p.parse_args()
root = a.source.resolve()
if root.name != 'qemu-10.2.4' or not (root/'.wonderlantern-extracted').is_file():
    p.error('expected the verified upstream tree created by tools/build.py')
here = Path(__file__).resolve().parent

def write_changed(path,body):
    if not path.exists() or path.read_text()!=body:path.write_text(body)

# Refuse an unexpected or partially patched CPU tree. A reverse dry run
# verifies an already applied patch; repeat builds must not silently skip it.
patch = here / 'arm-service-events.patch'
command = ['patch', '--batch', '--fuzz=0', '-p1', '-i', str(patch)]
if subprocess.run(command + ['--forward', '--dry-run'], cwd=root,
                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
    subprocess.run(command + ['--forward'], cwd=root, check=True)
elif subprocess.run(command + ['--reverse', '--dry-run'], cwd=root,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode != 0:
    raise SystemExit('Unexpected ARM source: service event patch cannot be verified')
dma_patch = here / 'designware-dma.patch'
command = ['patch', '--batch', '--fuzz=0', '-p1', '-i', str(dma_patch)]
if subprocess.run(command + ['--forward', '--dry-run'], cwd=root,
                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
    subprocess.run(command + ['--forward'], cwd=root, check=True)
elif subprocess.run(command + ['--reverse', '--dry-run'], cwd=root,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode != 0:
    raise SystemExit('Unexpected DesignWare source: DMA patch cannot be verified')
cntfrq_patch = here / 'arm-exact-cntfrq.patch'
command = ['patch', '--batch', '--fuzz=0', '-p1', '-i', str(cntfrq_patch)]
if subprocess.run(command + ['--forward', '--dry-run'], cwd=root,
                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
    subprocess.run(command + ['--forward'], cwd=root, check=True)
elif subprocess.run(command + ['--reverse', '--dry-run'], cwd=root,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode != 0:
    raise SystemExit('Unexpected ARM source: exact CNTFRQ patch cannot be verified')
snapshot_patch = here / 'ready-state-snapshot.patch'
command = ['patch', '--batch', '--fuzz=0', '-p1', '-i', str(snapshot_patch)]
if subprocess.run(command + ['--forward', '--dry-run'], cwd=root,
                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
    subprocess.run(command + ['--forward'], cwd=root, check=True)
elif subprocess.run(command + ['--reverse', '--dry-run'], cwd=root,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode != 0:
    raise SystemExit('Unexpected QEMU source: ready-state snapshot patch cannot be verified')
limit_patch = here / 'speed-limit.patch'
command = ['patch', '--batch', '--fuzz=0', '-p1', '-i', str(limit_patch)]
if subprocess.run(command + ['--forward', '--dry-run'], cwd=root,
                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
    subprocess.run(command + ['--forward'], cwd=root, check=True)
elif subprocess.run(command + ['--reverse', '--dry-run'], cwd=root,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode != 0:
    raise SystemExit('Unexpected QEMU source: speed limit patch cannot be verified')
tcg_patch = here / 'tcg-fast-paths.patch'
command = ['patch', '--batch', '--fuzz=0', '-p1', '-i', str(tcg_patch)]
if subprocess.run(command + ['--forward', '--dry-run'], cwd=root,
                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0:
    subprocess.run(command + ['--forward'], cwd=root, check=True)
elif subprocess.run(command + ['--reverse', '--dry-run'], cwd=root,
                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode != 0:
    raise SystemExit('Unexpected TCG source: vCPU fast path patch cannot be verified')
for overlay in here.glob('nikon-*'):
    if overlay.suffix in ('.c', '.h'):
        target=root/'hw/arm'/overlay.name
        if not target.exists() or target.read_bytes()!=overlay.read_bytes():shutil.copyfile(overlay,target)
for filename, marker, addition in [
    ('hw/arm/Kconfig', 'config NIKON_Z9_LAB',
     '\nconfig NIKON_Z9_LAB\n    bool\n    depends on AARCH64\n    select ARM_GIC\n    select PCI_EXPRESS_DESIGNWARE\n    select NVME_PCI\n    select SPDM_SOCKET\n'),
    ('configs/devices/aarch64-softmmu/default.mak', 'CONFIG_NIKON_Z9_LAB=y',
     '\nCONFIG_NIKON_Z9_LAB=y\n'),
    # Separate, explicitly named diagnostic ROM data images. The minimal build
    # otherwise omits QEMU's loader device; no board code/CPU patch is needed.
    ('configs/devices/aarch64-softmmu/default.mak', 'CONFIG_GENERIC_LOADER=y',
     '\nCONFIG_GENERIC_LOADER=y\n'),
    ('configs/devices/aarch64-softmmu/default.mak', 'CONFIG_NVME_PCI=y',
     '\nCONFIG_NVME_PCI=y\n'),
    # Optional ZR microSD slot (zr-sd-card=on): generic SDHCI + sd-card.
    ('configs/devices/aarch64-softmmu/default.mak', 'CONFIG_SDHCI=y',
     '\nCONFIG_SDHCI=y\n'),
]:
    path = root / filename
    body = path.read_text()
    if marker not in body:
        write_changed(path, body + addition)
path = root / 'hw/arm/Kconfig'
body = path.read_text()
block = body[body.index('config NIKON_Z9_LAB'):]
if '    select PCI_EXPRESS_DESIGNWARE' not in block.split('\nconfig ', 1)[0]:
    body = body.replace('config NIKON_Z9_LAB\n',
                        'config NIKON_Z9_LAB\n    select PCI_EXPRESS_DESIGNWARE\n    select NVME_PCI\n    select SPDM_SOCKET\n', 1)
    write_changed(path, body)
path = root / 'hw/arm/meson.build'
body = path.read_text()
line = "arm_ss.add(when: 'CONFIG_NIKON_Z9_LAB', if_true: files('nikon-z9-lab.c'))\n"
if line not in body:
    body = body.replace("hw_arch += {'arm': arm_ss}", line + "hw_arch += {'arm': arm_ss}")
    write_changed(path, body)
jpeg_line = "arm_ss.add(when: 'CONFIG_NIKON_Z9_LAB', if_true: dependency('libjpeg', required: true))\n"
body = path.read_text()
if jpeg_line not in body:
    write_changed(path, body.replace("hw_arch += {'arm': arm_ss}",
                                 jpeg_line + "hw_arch += {'arm': arm_ss}"))

# Both model repositories use the same EXPEED7 source implementation.
path = root / 'hw/arm/meson.build'
body = path.read_text()
for line in (
    "arm_ss.add(when: 'CONFIG_NIKON_Z9_LAB', if_true: files('nikon-zr-lab.c'))\n",
    "arm_ss.add(when: 'CONFIG_NIKON_Z9_LAB', if_true: dependency('x265', required: true))\n",
    "arm_ss.add(when: 'CONFIG_NIKON_Z9_LAB', if_true: dependency('x264', required: true))\n",
    "arm_ss.add(when: 'CONFIG_NIKON_Z9_LAB', if_true: dependency('libavcodec', required: true))\n",
    "arm_ss.add(when: 'CONFIG_NIKON_Z9_LAB', if_true: dependency('libavutil', required: true))\n",
):
    if line not in body:
        body = body.replace("hw_arch += {'arm': arm_ss}", line + "hw_arch += {'arm': arm_ss}")
write_changed(path, body)

# Authored functional HE C++ bridge; no firmware or vendor SDK linked.
library=a.he_library.resolve()
if not library.is_file() or library.read_bytes()[:8]!=b'!<arch>\n':
    raise SystemExit('Build the declared HE archive with tools/build.py first')
path=root/'hw/arm/meson.build';body=path.read_text()
begin='# WONDERLANTERN_HE_CODEC_BEGIN\n';end='# WONDERLANTERN_HE_CODEC_END\n'
quoted="'"+str(library).replace('\\','\\\\').replace("'","\\'")+"'"
# macOS (Apple toolchain) ships libc++, not libstdc++: link the authored C++
# codec against the platform's C++ runtime.
cxx_runtime='-lc++' if sys.platform=='darwin' else '-lstdc++'
block=begin+"arm_ss.add(when: 'CONFIG_NIKON_Z9_LAB', if_true: declare_dependency(link_args: ["+quoted+", '"+cxx_runtime+"']))\n"+end
if begin in body:
    first=body.index(begin);last=body.index(end,first)+len(end);body=body[:first]+block+body[last:]
else:body=body.replace("hw_arch += {'arm': arm_ss}",block+"hw_arch += {'arm': arm_ss}")
write_changed(path, body)

# QEMU's TCG GDB removal currently stops at the first CPU without a matching
# breakpoint. A global SMP breakpoint can be absent on one vCPU after a hit,
# while still being installed on another. Remove it from every CPU and report
# success if any copy existed; return ENOENT only when none existed anywhere.
path = root / 'accel/tcg/tcg-accel-ops.c'
body = path.read_text()
old = '\n'.join([
    '    case GDB_BREAKPOINT_SW:',
    '    case GDB_BREAKPOINT_HW:',
    '        CPU_FOREACH(cpu) {',
    '            err = cpu_breakpoint_remove(cpu, addr, BP_GDB);',
    '            if (err) {',
    '                break;',
    '            }',
    '        }',
    '        return err;',
]) + '\n'
new = '\n'.join([
    '    case GDB_BREAKPOINT_SW:',
    '    case GDB_BREAKPOINT_HW: {',
    '        int removed = 0;',
    '',
    '        CPU_FOREACH(cpu) {',
    '            err = cpu_breakpoint_remove(cpu, addr, BP_GDB);',
    '            if (!err) {',
    '                removed++;',
    '            } else if (err != -ENOENT) {',
    '                return err;',
    '            }',
    '        }',
    '        return removed ? 0 : -ENOENT;',
    '    }',
]) + '\n'
if new not in body:
    if body.count(old) != 1:
        raise SystemExit('unexpected TCG breakpoint-removal implementation')
    write_changed(path, body.replace(old, new, 1))

# Optional ZR microSD: ACMD22 SEND_NUM_WR_BLOCKS returns the 32-bit count
# MSB first (SD Physical Layer spec 4.3.4); upstream sends host order. The
# original ZR driver verifies every CMD24/25 with ACMD22 and retries on a
# mismatch, so formatting/writing never completes without this.
path = root / 'hw/sd/sd.c'
body = path.read_text()
old = '''    return sd_cmd_to_sendingdata(sd, req, 0,
                                 &sd->blk_written, sizeof(sd->blk_written));
'''
new = '''    uint32_t blk_written_be = cpu_to_be32(sd->blk_written);

    return sd_cmd_to_sendingdata(sd, req, 0,
                                 &blk_written_be, sizeof(blk_written_be));
'''
if new not in body:
    if body.count(old) != 1:
        raise SystemExit('unexpected SD ACMD22 implementation')
    write_changed(path, body.replace(old, new, 1))
