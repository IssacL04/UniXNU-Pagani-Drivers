#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU contributors. All rights reserved.
"""Build build/pagani-torch/libPaganiTorch.a (the OnePlus 13T torch) with the actual XNU compile records of a tree.

Run by the UniXNU kernel step as the PaganiTorch component recipe ("{component}/scripts/build-pagani-torch.py", cwd = the tree), like
PaganiHaptics'. The archive holds the portable core (TorchSpmi.c, TorchCore.c, TorchIos.c), the sysctl (PaganiTorchSysctl.c, compiled with the
BSD flags for the real struct sysctl_oid), the kernel glue PaganiTorch.cpp and PaganiTorchIos.cpp, whose class initializer is taken out of
__mod_init_func and exported for the late registration in pagani_torch_ios_commit (as PaganiAudioService.cpp's); no other object may carry
a static initializer, so a kernel without pagani-torch-ios has no such classes. Kernel code here never uses floating point
(-mgeneral-regs-only).

Linking: with --append-to ARCHIVE (the device's recipe passes build/adreno830/libAdreno830.a, which the kernel link force-loads) the
objects also go into that archive, checked for strong symbols defined twice, so no link setting changes. Without it, link
build/pagani-torch/libPaganiTorch.a with -force_load (CONFIG_XNU_EXTRA_LD_ARCHIVES). For Darwin 24, ArmDTPlatform links the standalone PMIC driver and its BSD control.

  build-pagani-torch.py [--tree TREE] [--source DIR] [--out DIR] [--append-to ARCHIVE]

--out defaults to TREE/build/pagani-torch; a check build passes another directory and leaves the tree as it is (the compile records
are only read). Zero warnings: -Wall -Wextra -Werror with the policy of the reference drivers."""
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
CXX_RECORD = RECORD_DIR / f'iokit/{KERNEL_CONFIG}/IOPlatformExpert.cpo.json'
C_RECORD = RECORD_DIR / f'bsd/{KERNEL_CONFIG}/bsd_init.o.json'
C_SOURCES = ['TorchSpmi.c', 'TorchCore.c', 'TorchIos.c', 'PaganiTorchSysctl.c']
CXX_SOURCES = ['PaganiTorch.cpp']
STAGED = 'PaganiTorchIos.cpp'
HEADERS = ['TorchRegs.h', 'TorchText.h', 'TorchSpmi.h', 'TorchCore.h', 'TorchIos.h', 'PaganiTorch.h', 'PaganiTorchBoard.h']
WARNINGS = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
            '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier', '-Wno-sign-conversion',
            '-Wno-shorten-64-to-32']
INITIALIZER = '__GLOBAL__sub_I_PaganiTorchIos.cpp'
REQUIRED = ['_pagani_torch_start', '_pagani_torch_status', '_pagani_torch_set', '_pagani_torch_request', '_pagani_torch_level',
            '_pagani_torch_sysctl_register', '_pgt_core_init', '_pgt_core_set', '_pgt_core_poll', '_pgt_spmi_write',
            '_pgt_spmi_emergency_stop']
CAMERA_REQUIRED = ['_pagani_torch_ios_plan', '_pagani_torch_ios_commit', '_pagani_torch_ios_status', '_pgt_ios_plan',
                   '_pgt_ios_final', INITIALIZER]
# Default for a kernel without BootProgress (weak, the real one wins).
WEAK = ['_boot_progress_trace']
# What the archive may take from the kernel besides IOKit/libkern C++ symbols: anything else is a typo or a dependency to review.
KERNEL_IMPORTS = {'_IOLog', '_IODelay', '_IOSleep', '_IOLockAlloc', '_IOLockLock', '_IOLockUnlock', '_IOMalloc_internal', '_KHEAP_DEFAULT',
                  '_PE_parse_boot_argn', '_absolutetime_to_nanoseconds', '_mach_absolute_time', '_assert_wait_timeout', '_clear_wait',
                  '_current_thread', '_thread_block', '_thread_wakeup_prim', '_kernel_thread_start', '_thread_deallocate',
                  '_thread_set_thread_name', '_memcpy', '_memset', '_bzero', '_lck_mtx_lock', '_lck_mtx_unlock', '___stack_chk_fail',
                  '___stack_chk_guard',
                  # kern.pagani_torch
                  '_sysctl_register_oid', '_sysctl__kern_children', '_sysctl_io_number',
                  # the iOS service: the device tree plane, late class registration, IOService's allocation, the opener's name
                  '_gIODTPlane', '_g_kernel_kmod_info', '_OSObject_typed_operator_new', '_OSObject_typed_operator_delete', '_proc_selfname',
                  # the record's -fsanitize=signed-integer-overflow (minimal runtime)
                  '___ubsan_handle_add_overflow_minimal', '___ubsan_handle_sub_overflow_minimal',
                  '___ubsan_handle_mul_overflow_minimal', '___ubsan_handle_divrem_overflow_minimal',
                  '___ubsan_handle_negate_overflow_minimal'}


def fail(message):
    raise SystemExit('build-pagani-torch: ' + message)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def load_record(tree, relative):
    path = tree / relative
    if not path.is_file():
        fail(f'{path} missing; the XNU bootstrap pass (XNU_BOOTSTRAP=1) leaves the compile records this build replays')
    return json.loads(path.read_text().strip().rstrip(','))


def command(record, source, obj, extra):
    """The record's command for another source and object: its ABI flags, without its warning and dependency options."""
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


def sections(obj):
    """{(segment, section): (fileoff, size)} of an MH_OBJECT's one LC_SEGMENT_64."""
    data = obj.read_bytes()
    count = struct.unpack_from('<I', data, 16)[0]
    offset, result = 32, {}
    for _ in range(count):
        cmd, size = struct.unpack_from('<II', data, offset)
        if cmd == 0x19:
            nsects = struct.unpack_from('<I', data, offset + 64)[0]
            for k in range(nsects):
                at = offset + 72 + 80 * k
                sect = data[at:at + 16].rstrip(b'\0').decode()
                seg = data[at + 16:at + 32].rstrip(b'\0').decode()
                _, length, fileoff = struct.unpack_from('<QQI', data, at + 32)
                result[(seg, sect)] = (fileoff, length)
        offset += size
    return result


def audit(obj, darwin24):
    """Require the selected iOS kernel ABI and deployment target."""
    data = obj.read_bytes()
    magic, cpu, subtype, kind, count, _ = struct.unpack_from('<6I', data)
    if (magic, cpu, subtype, kind) != (0xfeedfacf, 0x100000c, 0xc0000002 if darwin24 else 0, 1):
        fail(f'{obj}: unexpected Mach-O CPU subtype or object type')
    offset, version = 32, None
    for _ in range(count):
        cmd, size = struct.unpack_from('<II', data, offset)
        if cmd == 0x32:
            version = struct.unpack_from('<II', data, offset + 8)
        offset += size
    if version != (2, 0x120000 if darwin24 else 0x110000):
        fail(f'{obj}: LC_BUILD_VERSION {version} does not match the selected iOS target')


def tool(name):
    found = shutil.which(name)
    if found:
        return found
    prefix = subprocess.run(['brew', '--prefix', 'llvm'], capture_output=True, text=True).stdout.strip()
    candidate = Path(prefix) / 'bin' / name
    if prefix and candidate.is_file():
        return str(candidate)
    fail(f'{name} not found (brew install llvm)')


def text(obj):
    fileoff, length = sections(obj)[('__TEXT', '__text')]
    return obj.read_bytes()[fileoff:fileoff + length]


def compile_one(record, source, obj, extra, darwin24):
    obj.parent.mkdir(parents=True, exist_ok=True)
    obj.unlink(missing_ok=True)
    result = subprocess.run(command(record, source, obj, extra), cwd=record['directory'], capture_output=True, text=True)
    output = (result.stdout + result.stderr).strip()
    if result.returncode:
        fail(f'{source}:\n{output[-6000:]}')
    if 'warning:' in output:
        fail(f'{source} compiled with warnings:\n{output[-6000:]}')
    audit(obj, darwin24)
    return obj


def symbols(paths):
    """{name: 'weak'|'strong'} defined and {name} undefined over objects or archives, from nm -m."""
    output = subprocess.run(['xcrun', 'nm', '-m', *map(str, paths)], check=True, capture_output=True, text=True).stdout
    defined, undefined = {}, set()
    for line in output.splitlines():
        match = re.search(r'\(undefined\) (?:weak )?external (?:\[[^\]]*\] )*(\S+)', line)
        if match:
            undefined.add(match.group(1))
            continue
        match = re.search(r'\((?:__\w+,[^)]+|absolute|common)\) (weak )?(?:private )?external (?:\[[^\]]*\] )*'
                          r'(?:automatically hidden )?(\S+)', line)
        if match:
            name = match.group(2)
            kind = 'weak' if match.group(1) else 'strong'
            defined[name] = 'strong' if defined.get(name) == 'strong' else kind
    return defined, undefined - set(defined)


def unused_ptrauth_labels(objects):
    """LLVM can emit weak labels for signed pointers whose relocations name the actual symbol."""
    labels, referenced = set(), set()
    for obj in objects:
        table = subprocess.check_output(['xcrun', 'nm', '-m', obj], text=True)
        relocations = subprocess.check_output(['xcrun', 'otool', '-rvI', obj], text=True)
        targets = set(re.findall(r'[\w.$]+', relocations))
        for label in re.findall(r'\(undefined\) weak external (l\w+\.ptrauth)$', table, re.M):
            if label[1:-len('.ptrauth')] in targets:
                labels.add(label)
        referenced.update(targets)
    return labels - referenced


def strong_per_member(archive):
    output = subprocess.run(['xcrun', 'nm', '-m', str(archive)], check=True, capture_output=True, text=True).stdout
    member, owners = None, {}
    for line in output.splitlines():
        header = re.match(r'^.*\((.+\.o)\):$', line)
        if header:
            member = header.group(1)
            continue
        match = re.search(r'\((?:__\w+,[^)]+|absolute|common)\) (weak )?(?:private )?external (?:\[[^\]]*\] )*'
                          r'(?:automatically hidden )?(\S+)', line)
        if match and not match.group(1):
            owners.setdefault(match.group(2), set()).add(member)
    return owners


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--tree', type=Path, default=Path.cwd(), help='UniXNU build tree (default: the working directory)')
    parser.add_argument('--source', type=Path, default=SOURCE, help='PaganiTorch sources (default: this directory)')
    parser.add_argument('--out', type=Path, help='output directory (default: TREE/build/pagani-torch)')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--darwin24', action='store_true', help='build the native PM8550 driver and BSD control for 22H384')
    mode.add_argument('--append-to', type=Path, help='also add the objects to this archive (libAdreno830.a)')
    args = parser.parse_args()
    tree, source = args.tree.resolve(), args.source.resolve()
    if not (tree / RECORD_DIR).is_dir():
        fail(f'{tree} has no XNU compile records ({RECORD_DIR}); run the UniXNU kernel step first')
    c_sources = [name for name in C_SOURCES if name != 'TorchIos.c'] if args.darwin24 else C_SOURCES
    sources = c_sources + CXX_SOURCES + ([] if args.darwin24 else [STAGED])
    missing = [name for name in sources + HEADERS if not (source / name).is_file()]
    if missing:
        fail('missing sources: ' + ', '.join(missing))
    out = (args.out or tree / 'build/pagani-torch').resolve()
    shutil.rmtree(out / 'obj', ignore_errors=True)
    out.mkdir(parents=True, exist_ok=True)
    cxx_record, c_record = load_record(tree, CXX_RECORD), load_record(tree, C_RECORD)
    extra = ['-I', str(source), '-I', str(tree / '.cache/xnu-work/osfmk'), '-mgeneral-regs-only', '-Wno-unknown-warning-option'] + WARNINGS
    if args.darwin24:
        extra.append('-DPAGANI_TORCH_KERNEL_ONLY=1')
    objects = [compile_one(c_record, source / name, out / 'obj' / (Path(name).stem + '.torch.o'), extra, args.darwin24) for name in c_sources]
    objects += [compile_one(cxx_record, source / name, out / 'obj' / (Path(name).stem + '.torch.o'), extra, args.darwin24) for name in CXX_SOURCES]
    for obj in objects:
        if any(sect == '__mod_init_func' for _, sect in sections(obj)):
            fail(f'{obj.name} has a static initializer; only {STAGED} may (registered late by pagani_torch_ios_commit)')
    if not args.darwin24:
        service = compile_one(cxx_record, source / STAGED, out / 'obj/PaganiTorchIos.torch.o', extra, False)
        late = out / 'obj/PaganiTorchIos.torch.late.o'
        late.unlink(missing_ok=True)
        subprocess.run([tool('llvm-objcopy'), '--remove-section=__DATA,__mod_init_func', '--globalize-symbol=' + INITIALIZER, str(service),
                        str(late)], check=True)
        if text(service) != text(late) or any(sect == '__mod_init_func' for _, sect in sections(late)):
            fail('staging the class initializer changed its instructions or kept __mod_init_func')
        objects.append(late)
    archive = out / 'libPaganiTorch.a'
    required = REQUIRED if args.darwin24 else REQUIRED + CAMERA_REQUIRED
    with tempfile.TemporaryDirectory(dir=out) as temporary:
        candidate = Path(temporary) / archive.name
        subprocess.run(['xcrun', 'ar', 'rcs', str(candidate), *map(str, objects)], check=True)
        defined, undefined = symbols([candidate])
        unused = unused_ptrauth_labels(objects) if args.darwin24 else set()
        undefined -= unused
        problems = [f'{name} not defined' for name in required if defined.get(name) != 'strong']
        problems += [f'{name} must be a weak definition' for name in WEAK if defined.get(name) != 'weak']
        unexpected = sorted(name for name in undefined if name not in KERNEL_IMPORTS and not name.startswith('__Z'))
        problems += [f'unexpected kernel import {name}' for name in unexpected]
        if problems:
            fail('archive symbol check failed:\n  ' + '\n  '.join(problems))
        candidate.replace(archive)
    listed = [source / name for name in sources + HEADERS] + [Path(__file__).resolve()]
    report = {'archive': str(archive), 'archive_sha256': sha(archive), 'darwin24': args.darwin24, 'objects': [obj.name for obj in objects],
              'source_sha256': {p.name: sha(p) for p in listed}, 'weak': WEAK, 'unused_ptrauth_labels': sorted(unused), 'undefined': sorted(undefined)}
    if args.append_to:
        target = args.append_to.resolve()
        if not target.is_file():
            fail(f'{target} missing; list the archive\'s own recipe (Adreno830) before PaganiTorch')
        target_defined, _ = symbols([target])
        clash = [name for name, kind in defined.items() if kind == 'strong' and target_defined.get(name) == 'strong']
        if clash:
            fail(f'strong symbols already in {target}: ' + ', '.join(sorted(clash)))
        subprocess.run(['xcrun', 'ar', 'rcs', str(target), *map(str, objects)], check=True)
        twice = {name: m for name, m in strong_per_member(target).items() if len(m) > 1}
        if twice:
            fail(f'{target}: symbols defined by more than one member: ' + ', '.join(sorted(twice)))
        report['appended_to'] = str(target)
        report['appended_sha256'] = sha(target)
    (out / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    where = f' and appended to {args.append_to}' if args.append_to else ''
    print(f'PASS: {len(objects)} objects in {archive}{where} ({len(required)} entry points, {len(WEAK)} weak defaults, '
          f'{len(undefined)} kernel imports)')


if __name__ == '__main__':
    main()
