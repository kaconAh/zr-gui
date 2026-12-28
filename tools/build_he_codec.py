# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the functional codec without camera firmware or private SDKs."""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile

HERE=Path(__file__).resolve().parents[1]
CXX_FLAGS = ['-std=c++17', '-O2', '-fPIC', '-Wall', '-Wextra']


def atomic_json(path, record):
    """Keep the previous receipt readable until every byte of the next is ready."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile('w', dir=path.parent, delete=False, encoding='utf-8') as f:
        tmp = Path(f.name)
        try:
            json.dump(record, f, indent=2)
            f.write('\n')
            f.close()
            tmp.replace(path)
        finally:
            tmp.unlink(missing_ok=True)


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def darwin_executable_in_use(target):
    """Check executable paths and hard links without listing every open descriptor."""
    import ctypes
    lib = ctypes.CDLL('/usr/lib/libproc.dylib')
    # proc_listpids(PROC_ALL_PIDS, ...) returns a byte count. Leave room for
    # processes started between the sizing call and the actual enumeration.
    size = lib.proc_listpids(1, 0, None, 0)
    if size <= 0:
        raise OSError('proc_listpids size unavailable')
    pids = (ctypes.c_int * (size // ctypes.sizeof(ctypes.c_int) + 64))()
    used = lib.proc_listpids(1, 0, pids, ctypes.sizeof(pids))
    if not 0 < used < ctypes.sizeof(pids):
        raise OSError('incomplete proc_listpids result')
    buf = ctypes.create_string_buffer(4096)  # PROC_PIDPATHINFO_MAXSIZE
    stat, path = target.stat(), os.fsencode(target)
    basename = os.path.basename(path).lower()
    for pid in pids[:used // ctypes.sizeof(ctypes.c_int)]:
        if pid and lib.proc_pidpath(pid, buf, len(buf)) > 0:
            if path == buf.value:
                return True
            # Only hard links may have a completely different executable name.
            if stat.st_nlink == 1 and os.path.basename(buf.value).lower() != basename:
                continue
            try:
                if os.path.samestat(stat, os.stat(buf.value)):
                    return True
            except OSError:
                continue  # process exited or its executable has been unlinked
    return False


def running_qemu_conflict(binary):
    """Return True if the exact built binary is currently executing.

    Guards against clobbering a running qemu-system-aarch64 while it is
    rebuilt. Linux exposes the mapping via /proc. macOS uses libproc with an
    lsof fallback when process enumeration is unavailable.
    """
    if not binary.exists():
        return False
    target=binary.resolve()
    if sys.platform.startswith('linux'):
        for p in Path('/proc').glob('[0-9]*/exe'):
            try:
                if p.resolve()==target:
                    return True
            except (FileNotFoundError,ProcessLookupError,PermissionError):
                pass
        return False
    if sys.platform=='darwin':
        try:
            return darwin_executable_in_use(target)
        except (OSError, AttributeError):
            pass
        try:
            out=subprocess.run(['lsof','-t','--',str(target)],
                stdout=subprocess.PIPE,stderr=subprocess.DEVNULL,text=True)
        except (FileNotFoundError,OSError):
            return False
        return bool(out.stdout.strip())
    return False


def build(work_root, jobs=1, *, stats=None):
    if os.name=='nt' or os.environ.get('WSL_DISTRO_NAME')=='ubuntu-noble':
        raise ValueError('Use Linux or the explicitly authorized Nikon distribution')
    WORK=Path(work_root).resolve()
    binary=WORK/'build/qemu-system-aarch64'
    if running_qemu_conflict(binary):
        raise RuntimeError('Stop this build\'s QEMU before rebuilding')
    source=HERE/'qemu';public=source/'nikon-he-public'
    receipt=json.loads((public/'runtime-source-receipt.json').read_text())
    paths=[source/'nikon-he-runtime.cpp',source/'nikon-he-runtime.h',source/'nikon-he-forward.inc',source/'nikon-he-parallel.h']
    paths+=sorted(p for p in public.iterdir() if p.is_file())
    inventory={str(p.relative_to(source)):sha(p) for p in paths}
    for name, digest in receipt['files'].items():
        if inventory.get('nikon-he-public/' + name) != digest:
            raise ValueError(f'HE runtime source mismatch: {name}')
    work=WORK/'he-runtime';work.mkdir(exist_ok=True)
    manifest=work/'build-manifest.json';library=work/'libnikon-he-runtime.a'
    version = subprocess.check_output(['g++', '--version'], text=True).strip()
    toolchain = dict(compiler=shutil.which('g++'), version=version, flags=CXX_FLAGS,
                     env={k: os.getenv(k) for k in ('SDKROOT', 'MACOSX_DEPLOYMENT_TARGET',
                                                    'CPATH', 'CPLUS_INCLUDE_PATH', 'DEVELOPER_DIR')})
    try:
        prior = json.loads(manifest.read_text())
    except (OSError, ValueError):
        prior = {}
    hit = (os.environ.get('ZR_PERF_CACHE') != '0' and isinstance(prior, dict)
           and prior.get('toolchain') == toolchain and prior.get('sources') == inventory
           and prior.get('library') == str(library) and library.is_file()
           and prior.get('library_sha256') == sha(library))
    if stats is not None:
        stats['he_hit'] = hit
    if hit:
        return prior
    # Build a fresh archive in member order. Updating in place with ar rcs
    # leaves deleted members behind, and exposes partial data on failure.
    units = [source / 'nikon-he-runtime.cpp', *sorted(public.glob('*.cpp'))]
    with tempfile.TemporaryDirectory(dir=work) as tmp, (work/'build.log').open('w') as log:
        def compile_one(p):
            obj = Path(tmp) / (p.stem + '.o')
            subprocess.run(['g++', *CXX_FLAGS, '-c', str(p), '-o', str(obj)],
                           stdout=log, stderr=subprocess.STDOUT, check=True)
            return str(obj)
        with ThreadPoolExecutor(max_workers=min(jobs, len(units))) as pool:
            objects = list(pool.map(compile_one, units))
        archive = Path(tmp) / library.name
        subprocess.run(['ar', 'rcs', str(archive), *objects], check=True)
        if any(sha(source / name) != digest for name, digest in inventory.items()):
            raise RuntimeError('HE sources changed during build; run the build again')
        archive.replace(library)
    record=dict(sources=inventory,library=str(library),library_sha256=sha(library),
        compiler=version.splitlines()[0],toolchain=toolchain,
        classification='authored functional HE forward encoder and pinned public inverse; original Nikon arithmetic unverified')
    atomic_json(manifest, record)
    return record


if __name__=='__main__':
    import argparse
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--work-dir',type=Path,required=True)
    p.add_argument('--jobs', type=int, default=1)
    args = p.parse_args()
    print(json.dumps(build(args.work_dir, args.jobs)))
