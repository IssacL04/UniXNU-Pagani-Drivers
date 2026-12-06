#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build build/pagani-smmu/libPaganiSmmu.a for Darwin 24 using XNU's actual compile records."""
import argparse
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

SOURCE = Path(__file__).resolve().parents[1]
KERNEL_CONFIG = os.environ.get('XNU_KERNEL_CONFIG', 'DEVELOPMENT')
RECORD_DIR = Path(f'build/xnu/ios-obj/{KERNEL_CONFIG}_ARM64_BCM2837')
CXX_RECORD = RECORD_DIR / f'iokit/{KERNEL_CONFIG}/IOMapper.cpo.json'
C_RECORD = RECORD_DIR / f'bsd/{KERNEL_CONFIG}/bsd_init.o.json'

ARMSMMU_SOURCES = [
    'ArmSmmu4K.c',
    'ArmSmmu4KContext.c',
    'ArmSmmu4KProgram.c',
    'ArmSmmu4KLive.c',
    'ArmSmmu4KMmio.c',
]
CORE_C_SOURCES = ['PaganiSmmuCore.c']
CXX_SOURCES = ['PaganiSmmu.cpp']

WARNINGS = [
    '-Wall', '-Wextra', '-Werror',
    '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
    '-Wno-missing-designated-field-initializers',
    '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
    '-Wno-sign-conversion', '-Wno-shorten-64-to-32',
]

REQUIRED_SYMBOLS = [
    '_pagani_smmu_init',
    '_pagani_smmu_domain_create',
    '_pagani_smmu_domain_map',
    '_pagani_smmu_domain_unmap',
    '_pagani_smmu_domain_reserve',
    '_pagani_smmu_domain_insert',
    '_pagani_smmu_domain_translate',
    '_pagani_smmu_handle_global_fault',
    '_pagani_smmu_handle_context_fault',
    '__ZN14PaganiAppsSmmu10gMetaClassE',
    '__ZN16PaganiSmmuMapper10gMetaClassE',
]


def fail(msg):
    raise SystemExit('build-pagani-smmu: ' + msg)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def load_record(tree, relative):
    path = tree / relative
    if not path.is_file():
        fail(f'{path} missing; run XNU bootstrap pass first')
    return json.loads(path.read_text().strip().rstrip(','))


def command(record, source, obj, extra):
    arguments, result, i = record['arguments'], [], 0
    while i < len(arguments):
        value = arguments[i]
        if value == record['file']:
            result.append(str(source))
        elif value == '-o':
            result += ['-o', str(obj)]
            i += 1
        elif value in ('-MF', '-MJ', '-MT', '-MQ'):
            i += 1
        elif value == '-Xclang' and i + 1 < len(arguments) and arguments[i + 1].startswith('-W'):
            i += 1
        elif not value.startswith('-W') and value not in ('-MD', '-MP', '-MMD'):
            result.append(value)
        i += 1
    return result + extra


def audit(obj):
    data = obj.read_bytes()
    magic, cpu, subtype, kind, count, _ = struct.unpack_from('<6I', data)
    if (magic, cpu, subtype, kind) != (0xfeedfacf, 0x100000c, 0xc0000002, 1):
        fail(f'{obj}: unexpected Mach-O CPU subtype ({subtype:#x}) or type ({kind})')
    offset, version = 32, None
    for _ in range(count):
        cmd, size = struct.unpack_from('<II', data, offset)
        if cmd == 0x32:
            version = struct.unpack_from('<II', data, offset + 8)
        offset += size
    if version != (2, 0x120000):
        fail(f'{obj}: LC_BUILD_VERSION {version} does not match iOS 18.0')


def compile_one(record, source, obj, extra):
    obj.parent.mkdir(parents=True, exist_ok=True)
    obj.unlink(missing_ok=True)
    result = subprocess.run(command(record, source, obj, extra), cwd=record['directory'],
                            capture_output=True, text=True)
    output = (result.stdout + result.stderr).strip()
    if result.returncode:
        fail(f'{source}:\n{output[-6000:]}')
    if 'warning:' in output:
        fail(f'{source} compiled with warnings:\n{output[-6000:]}')
    audit(obj)
    return obj


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=Path.cwd())
    parser.add_argument('--source', type=Path, default=SOURCE)
    parser.add_argument('--armsmmu', type=Path)
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()

    tree = args.tree.resolve()
    source = args.source.resolve()
    armsmmu = (args.armsmmu or tree / 'kits/ArmSmmu4K').resolve()
    if not (armsmmu / 'ArmSmmu4KLive.c').is_file():
        fail(f'ArmSmmu4K kit not found at {armsmmu}')

    out = (args.out or tree / 'build/pagani-smmu').resolve()
    shutil.rmtree(out / 'obj', ignore_errors=True)
    out.mkdir(parents=True, exist_ok=True)

    cxx_record = load_record(tree, CXX_RECORD)
    c_record = load_record(tree, C_RECORD)

    common = ['-I', str(source), '-I', str(armsmmu), '-mgeneral-regs-only', '-Wno-unknown-warning-option'] + WARNINGS
    objects = []
    for name in ARMSMMU_SOURCES:
        objects.append(compile_one(c_record, armsmmu / name, out / 'obj' / (Path(name).stem + '.smmu.o'), common))
    for name in CORE_C_SOURCES:
        objects.append(compile_one(c_record, source / name, out / 'obj' / (Path(name).stem + '.smmu.o'), common))
    for name in CXX_SOURCES:
        objects.append(compile_one(cxx_record, source / name, out / 'obj' / (Path(name).stem + '.smmu.o'), common))

    archive = out / 'libPaganiSmmu.a'
    with tempfile.TemporaryDirectory(dir=out) as temporary:
        candidate = Path(temporary) / archive.name
        ar_cmd = ['xcrun', 'ar', 'rcs', str(candidate), *map(str, objects)]
        if shutil.which('llvm-ar') and os.uname().sysname == 'Linux':
            ar_cmd = ['llvm-ar', 'rcs', '--format=darwin', str(candidate), *map(str, objects)]
        subprocess.run(ar_cmd, check=True)
        nm_tool = ['llvm-nm', '-m'] if shutil.which('llvm-nm') else ['xcrun', 'nm', '-m']
        nm = subprocess.check_output([*nm_tool, str(candidate)], text=True)
        defined = set(re.findall(r'\((?:__\w+,[^)]+|absolute|common)\) (?:weak )?(?:private )?external (?:\[[^\]]*\] )*'
                                 r'(?:automatically hidden )?(\S+)', nm))
        missing = [sym for sym in REQUIRED_SYMBOLS if sym not in defined]
        if missing:
            fail('missing required symbols: ' + ', '.join(missing))
        candidate.replace(archive)

    report = {
        'archive': str(archive),
        'archive_sha256': sha(archive),
        'objects': [o.name for o in objects],
        'armsmmu_dir': str(armsmmu),
        'required_symbols': REQUIRED_SYMBOLS,
    }
    (out / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'PASS: {len(objects)} objects in {archive} ({len(REQUIRED_SYMBOLS)} verified symbols)')


if __name__ == '__main__':
    main()
