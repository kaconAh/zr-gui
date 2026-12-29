# SPDX-License-Identifier: GPL-2.0-or-later
"""Fetch verified upstream QEMU, apply the source overlay, and build AArch64 TCG."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tarfile
import time
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
VERSION = '10.2.4'
SHA256 = '821b545b92f165e57dddccac5077d76d4d436a226595b8813ad59306bbfd0746'

def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def sources():
    return {p.relative_to(ROOT).as_posix(): digest(p) for p in sorted((ROOT/'qemu').rglob('*'))
            if p.is_file() and '__pycache__' not in p.parts}


def source_filter(member, destination):
    # This target builds neither EDK2 nor any other ROM. Preserve the separate
    # pc-bios directory, which contains QEMU's runtime data files.
    if member.name.startswith(f'qemu-{VERSION}/roms/'):
        return None
    try:
        return tarfile.data_filter(member, destination)
    except (tarfile.AbsoluteLinkError, tarfile.LinkOutsideDestinationError):
        return None


def upstream_inputs(source):
    # Include every patch target, and the files changed directly by prepare_source.py.
    names = {'hw/arm/Kconfig', 'hw/arm/meson.build', 'configs/devices/aarch64-softmmu/default.mak',
             'accel/tcg/tcg-accel-ops.c', 'hw/sd/sd.c'}
    for patch in (ROOT/'qemu').glob('*.patch'):
        if not patch.name.startswith('public-he-'):
            names.update(re.findall(r'^\+\+\+ b/(\S+)', patch.read_text(), re.M))
    return {name: digest(source/name) for name in sorted(names)}


def compiled_overlay(source):
    return {p.name: digest(p) for p in sorted((source/'hw/arm').glob('nikon-*')) if p.suffix in ('.c', '.h')}


def prepare(source, he, inventory, sidecar):
    """Reuse a verified patch result only while both sides still match by content."""
    try:
        prior = json.loads(sidecar.read_text())
    except (OSError, ValueError):
        prior = {}
    if not isinstance(prior, dict):
        prior = {}
    # Ninja can regard a replaced executable as current based on mtime alone.
    # Mark the private board copy dirty before asking Ninja to relink it.
    binary = sidecar.with_name(sidecar.name.removesuffix('.build-manifest.json'))
    board = source/'hw/arm/nikon-z9-lab.c'
    if (prior.get('binary_sha256') and binary.is_file() and board.is_file()
            and digest(binary) != prior['binary_sha256']):
        board.touch()
    if (os.getenv('ZR_PERF_CACHE') != '0'
            and prior.get('sources') == inventory and prior.get('he_codec_dependency') == he
            and prior.get('compiled_upstream') == upstream_inputs(source)
            and prior.get('compiled_sources') == compiled_overlay(source)):
        return True
    subprocess.run([sys.executable, '-B', str(ROOT/'qemu/prepare_source.py'), str(source),
                    '--he-library', he['library']], check=True)
    return False


def patches_changed(inventory, sidecar):
    """Whether the last build of this work directory used other patches."""
    try:
        prior = json.loads(sidecar.read_text())['sources']
        return {k: v for k, v in prior.items() if k.endswith('.patch')} != {
            k: v for k, v in inventory.items() if k.endswith('.patch')}
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return False


def configure_matches(build, source, options):
    if not (build/'build.ninja').is_file():
        return False
    try:
        command = next(line for line in (build/'config.status').read_text().splitlines() if line.startswith('exec '))
        return shlex.split(command) == ['exec', str(source/'configure'), *options, '$@']
    except (OSError, ValueError, StopIteration):
        return False


def dtc_inputs(path):
    files = [path/'meson.build', path/'meson_options.txt', *sorted((path/'libfdt').glob('*'))]
    return {p.relative_to(path).as_posix(): digest(p) for p in files if p.is_file()}


def local_dtc(source, original):
    """Use the same local libfdt sources offline when the QEMU tarball omits DTC."""
    dest = source/'subprojects/dtc'
    if not dest.exists():
        shutil.copytree(original, dest, ignore=shutil.ignore_patterns('.git'))
    inputs = dtc_inputs(dest)
    if not inputs or inputs != dtc_inputs(original):
        raise RuntimeError('Local DTC inputs differ from the working tree; choose a different work directory')
    return inputs


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--work-dir',type=Path,default=ROOT/'.local/build')
    p.add_argument('--archive',type=Path,help='Optional pre-downloaded original upstream tarball')
    p.add_argument('--offline', action='store_true', help='Disable archive and configure-time downloads')
    p.add_argument('--dtc-source', type=Path, help='Local DTC tree for internal libfdt')
    p.add_argument('--manifest', type=Path, default=ROOT/'.local/build-manifest.json',
                   help='Output receipt in addition to the one beside the binary')
    p.add_argument('--jobs',type=int,default=4)
    a = p.parse_args()
    if os.name == 'nt': p.error('Build in Linux or an explicitly selected WSL distribution')
    if os.environ.get('WSL_DISTRO_NAME') == 'ubuntu-noble':
        p.error('This coursework distribution is excluded; use ubuntu-noble-nikon')
    if not 1 <= a.jobs <= 64: p.error('--jobs must be 1..64')
    work = a.work_dir.resolve()
    work.mkdir(parents=True,exist_ok=True)
    # Serialize overlay updates, Ninja and publication for this work tree only.
    import fcntl
    with (work/'.build.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        build_qemu(a, work)


def build_qemu(a, work):
    from build_he_codec import atomic_json, build as build_he_codec
    begin = time.monotonic()
    stats = {}
    archive = a.archive.resolve() if a.archive else work/f'qemu-{VERSION}.tar.xz'
    source = work/f'qemu-{VERSION}'
    marker = source/'.wonderlantern-extracted'
    extracted = marker.is_file() and marker.read_text().strip() == SHA256
    build = work/'build'
    binary = build/'qemu-system-aarch64'
    sidecar = Path(str(binary) + '.build-manifest.json')
    inventory = sources()
    if extracted and patches_changed(inventory, sidecar):
        # A new patch does not apply on top of the old one. Both directories hold only
        # what this script made; without the archive they stay until it is there again.
        if a.offline and not archive.is_file():
            raise FileNotFoundError(f'The QEMU patches changed. Missing QEMU archive: {archive}')
        print('The QEMU patches changed, building from a fresh source tree', flush=True)
        shutil.rmtree(source)
        shutil.rmtree(build)
        extracted = False
    if a.archive or not extracted:
        if not archive.exists():
            if a.archive or a.offline:
                raise FileNotFoundError(f'Missing QEMU archive: {archive}')
            print('Downloading original upstream QEMU', flush=True)
            urllib.request.urlretrieve(f'https://download.qemu.org/qemu-{VERSION}.tar.xz',archive)
        if digest(archive) != SHA256:
            raise RuntimeError('Upstream QEMU archive SHA-256 mismatch')
    if not extracted:
        with tarfile.open(archive, 'r:xz') as t:
            t.extractall(work, filter=source_filter)
        marker.write_text(SHA256+'\n')
    if (source/'VERSION').read_text().strip() != VERSION:
        raise RuntimeError('Unexpected upstream QEMU version')
    stats['archive_s'] = round(time.monotonic() - begin, 4)
    build.mkdir(exist_ok=True)
    step = time.monotonic()
    he_codec = build_he_codec(work, jobs=a.jobs, stats=stats)
    stats['he_s'] = round(time.monotonic() - step, 4)
    step = time.monotonic()
    stats['prepare_hit'] = prepare(source, he_codec, inventory, sidecar)
    stats['prepare_s'] = round(time.monotonic() - step, 4)
    options = ['--target-list=aarch64-softmmu','--without-default-devices','--disable-docs','--disable-tools','--disable-user','--disable-werror','--disable-gtk','--disable-sdl','--disable-vnc','--disable-opengl','--disable-guest-agent','--disable-slirp','--disable-rust','--disable-debug-info','--disable-cocoa']
    if a.offline:
        options.append('--disable-download')
    dtc = None
    if a.dtc_source:
        dtc = local_dtc(source, a.dtc_source.resolve())
        options.append('--enable-fdt=internal')
    elif sys.platform == 'darwin':
        for prefix in (Path('/opt/homebrew/opt/dtc'), Path('/usr/local/opt/dtc')):
            if (prefix/'include/libfdt.h').is_file() and (prefix/'lib/libfdt.dylib').is_file():
                options.extend([f'--extra-cflags=-I{prefix}/include', f'--extra-ldflags=-L{prefix}/lib'])
                break
    if not configure_matches(build, source, options):
        subprocess.run([str(source/'configure'),*options],cwd=build,check=True,
                       env={**os.environ, 'PYTHON': sys.executable})
    compiled = compiled_overlay(source)
    upstream = upstream_inputs(source)
    step = time.monotonic()
    subprocess.run(['ninja','-j',str(a.jobs),'qemu-system-aarch64'],cwd=build,check=True)
    stats['ninja_s'] = round(time.monotonic() - step, 4)
    subprocess.run([str(binary),'--version'],check=True)
    if (inventory != sources() or compiled != compiled_overlay(source) or upstream != upstream_inputs(source)
            or any(compiled.get(p.name) != inventory['qemu/' + p.name]
                   for p in (ROOT/'qemu').glob('nikon-*') if p.suffix in ('.c', '.h'))
            or digest(Path(he_codec['library'])) != he_codec['library_sha256']
            or (dtc is not None and dtc != dtc_inputs(source/'subprojects/dtc'))):
        raise RuntimeError('Sources changed during build; rerun before publishing a receipt')
    manifest = dict(qemu_version=VERSION, upstream_archive_sha256=SHA256, binary=str(binary),
                    binary_sha256=digest(binary), sources=inventory, configure=options,
                    he_codec_dependency=he_codec, compiled_sources=compiled, compiled_upstream=upstream,
                    local_dtc=dtc)
    destination = a.manifest.resolve()
    atomic_json(sidecar, manifest)
    if destination != sidecar:
        atomic_json(destination, manifest)
    stats['total_s'] = round(time.monotonic() - begin, 4)
    print('Build timings: ' + json.dumps(stats, sort_keys=True))
    print('Build manifest: '+str(destination),flush=True)

if __name__ == '__main__': main()
