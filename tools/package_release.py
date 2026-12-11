#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""Assemble the flashable Magisk/KernelSU module ZIP from freshly built artifacts."""
import argparse
import hashlib
import io
from pathlib import Path
import stat
import struct
import zipfile

ROOT = Path(__file__).resolve().parents[1]
CORE_FILES = [
    'LICENSE',
    'NOTICE.md',
    'action.sh',
    'api.sh',
    'app_categories.conf',
    'app_modes.conf',
    'customize.sh',
    'games.txt',
    'module.prop',
    'post-fs-data.sh',
    'service.sh',
    'socfreq.conf',
    'uninstall.sh',
    'vendors.txt',
    'META-INF/com/google/android/updater-script',
    'META-INF/com/google/android/update-binary',
    'tools/collect_crash.sh',
    'tools/fix_metamodule.sh',
    'tools/safemode.sh',
]


def verify_static_arm64_elf(path: Path, require_tls: bool) -> bytes:
    body = path.read_bytes()
    if len(body) < 64 or not body.startswith(b'\x7fELF\x02\x01\x01'):
        raise ValueError(f'{path}: not a little-endian ELF64 binary')
    e_type, machine = struct.unpack_from('<HH', body, 16)
    phoff = struct.unpack_from('<Q', body, 32)[0]
    phentsize, phnum = struct.unpack_from('<HH', body, 54)
    if (e_type, machine, phentsize) != (2, 183, 56) or not 1 <= phnum <= 64 or phoff + phnum * phentsize > len(body):
        raise ValueError(f'{path}: unexpected ELF header (e_type={e_type}, machine={machine})')
    segs = [struct.unpack_from('<IIQQQQQQ', body, phoff + i * phentsize) for i in range(phnum)]
    if any(p[0] in (2, 3) for p in segs):
        raise ValueError(f'{path}: binary must be statically linked without PT_DYNAMIC/PT_INTERP')
    loads = [p for p in segs if p[0] == 1]
    if not loads or any(p[7] < 16384 or (p[2] - p[3]) % 16384 for p in loads):
        raise ValueError(f'{path}: PT_LOAD segments must support 16 KiB pages')
    tls = [p for p in segs if p[0] == 7]
    if require_tls and not tls:
        raise ValueError(f'{path}: missing PT_TLS segment for Android static Bionic')
    if tls and (any(p[7] < 64 for p in tls) or any(p[3] % p[7] != 0 for p in tls)):
        raise ValueError(f'{path}: PT_TLS must have p_align >= 64 and p_vaddr % p_align == 0 (skew == 0)')
    return body


def is_executable(name: str) -> bool:
    return name.endswith('.sh') or name in (
        'META-INF/com/google/android/update-binary',
        'socfreqd',
        'ktufps',
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--daemon', type=Path, required=True)
    parser.add_argument('--probe', type=Path, required=True)
    parser.add_argument('--apk', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()

    daemon_bytes = verify_static_arm64_elf(args.daemon, require_tls=True)
    probe_bytes = verify_static_arm64_elf(args.probe, require_tls=False)
    apk_bytes = args.apk.read_bytes()
    if not apk_bytes.startswith(b'PK\x03\x04'):
        raise ValueError(f'{args.apk}: invalid APK archive')

    paths = list(CORE_FILES)
    paths.extend('adapt/' + p.name for p in sorted((ROOT / 'adapt').glob('*.conf')))
    paths.extend('scripts/' + p.name for p in sorted((ROOT / 'scripts').iterdir()) if p.is_file())

    items: dict[str, tuple[bytes, bool]] = {}
    for rel in paths:
        full = ROOT / rel
        if not full.is_file():
            raise FileNotFoundError(f'Missing required module file: {rel}')
        items[rel] = (full.read_bytes(), is_executable(rel))

    items['socfreqd'] = (daemon_bytes, True)
    items['ktufps'] = (probe_bytes, True)
    items['soc_freqcap.apk'] = (apk_bytes, False)

    buf = io.BytesIO()
    with zipfile.ZipFile(buf, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as zf:
        for name, (data, exe) in sorted(items.items()):
            info = zipfile.ZipInfo(name, (2026, 12, 11, 0, 0, 0))
            info.create_system = 3
            info.external_attr = (stat.S_IFREG | (0o755 if exe else 0o644)) << 16
            zf.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED, compresslevel=9)

    archive = buf.getvalue()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_bytes(archive)

    with zipfile.ZipFile(args.out) as zf:
        bad = zf.testzip()
        if bad is not None:
            raise RuntimeError(f'Corrupted entry in ZIP: {bad}')
        assert set(zf.namelist()) == set(items)
        assert zf.read('socfreqd') == daemon_bytes
        assert zf.read('ktufps') == probe_bytes
        assert zf.read('soc_freqcap.apk') == apk_bytes
        for exe_name in ('socfreqd', 'ktufps', 'service.sh', 'scripts/deep_sleep.sh', 'META-INF/com/google/android/update-binary'):
            assert (zf.getinfo(exe_name).external_attr >> 16) & 0o111, f'{exe_name} missing +x'

    digest = hashlib.sha256(archive).hexdigest()
    print(f'Built {args.out} ({len(archive)} bytes, {len(items)} files, sha256={digest})')


if __name__ == '__main__':
    main()
