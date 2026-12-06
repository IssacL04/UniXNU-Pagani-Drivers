#!/usr/bin/env python3
"""Build and qualify libPaganiUsb.a against 22H384 donor com.apple.iokit.IOUSBDeviceFamily."""
import argparse
from collections import Counter
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile

SOURCE = Path(__file__).resolve().parents[1]
PINNED_KERNELCACHE_SHA256 = '557ccde6e0a233594a7328df5177a77c2976e23e4c5dbb6132829bc0ed50fb70'
FAMILY = 'com.apple.iokit.IOUSBDeviceFamily'
BASE_CLASS = 'IOUSBDeviceController'
BASE_BYTES = 0x230
SLOT_COUNT = 235
IOSERVICE_SLOTS = 168

# Real Apple IOUSBDeviceController method signatures proven against 22H384 PAC diversities.
KNOWN_METHODS = {
    177: ('goOnBus', 'IOReturn', 'bool on', 'b'),
    180: ('handleStallEndpoint', 'IOReturn', 'int endpoint, bool stall', 'ib'),
    181: ('handleAbortEndpoint', 'IOReturn', 'int endpoint', 'i'),
    182: ('handleSetAddressPreStatusPhase', 'IOReturn', 'int address', 'i'),
    183: ('handleSetAddressPostStatusPhase', 'IOReturn', 'int address', 'i'),
    184: ('getConnectionSpeed', 'int', '', 'v'),
    186: ('prepareConfiguration', 'IOReturn', 'OSArray *interfaces', 'P7OSArray'),
    188: ('deactivateEndpoint', 'IOReturn', 'int endpoint', 'i'),
    192: ('isEndpointStalled', 'bool', 'int endpoint', 'i'),
    193: ('resetEndpointDataToggle', 'IOReturn', 'int endpoint', 'i'),
    194: ('handleTestMode', 'IOReturn', 'uint8_t mode', 'h'),
    195: ('handleUSBSuspend', 'void', '', 'v'),
    196: ('handleUSBReset', 'void', '', 'v'),
    198: ('handleUSBResume', 'void', '', 'v'),
    202: ('doRemoteWakeGated', 'IOReturn', '', 'v'),
    204: ('handleUSBCableConnect', 'void', '', 'v'),
    205: ('handleUSBCableDisconnect', 'void', '', 'v'),
}

# Pure-virtual slots whose ABI signatures are verified from 22H384 AppleSynopsysOTGDevice
# and matched to their exact 16-bit PAC diversity via SipHash.
OPAQUE_SIGNATURES = {
    175: ('USB_DETACH_FROM_BUS', 'void', '', 'v'),
    179: ('USB_KEEP_CONFIGURATIONS', 'bool', '', 'v'),
    185: ('USB_PROVIDE_ENDPOINT_IDS', 'IOReturn', 'OSArray *interfaces, uint8_t *endpointIDs', 'P7OSArrayPh'),
    187: ('USB_ACTIVATE_ENDPOINT', 'IOReturn', 'int endpoint, int type, int mps, int interval', 'iiii'),
    189: ('USB_ALLOC_BUFFER', 'IOBufferMemoryDescriptor *', 'IOOptionBits options, mach_vm_size_t capacity', 'jy'),
    199: ('USB_HALT_HARDWARE', 'void', '', 'v'),
    228: ('USB_IO_GATED', 'IOReturn', 'PaganiUsbIoParam *param', 'P16PaganiUsbIoParam'),
}

# Verified 22H384 IOUSBDeviceFamily helper functions (checked against function_starts in IOUSBDeviceFamily).
DONOR_HELPERS = {
    '_pagani_usb_complete_io': 0xfffffff009c29348,
    '_pagani_usb_ctrl_reset': 0xfffffff009c1cac0,
    '_pagani_usb_ctrl_setup_packet': 0xfffffff009c1d044,
    '_pagani_usb_ctrl_process_setup': 0xfffffff009c1d3e8,
    '_pagani_usb_ctrl_input_data': 0xfffffff009c1da7c,
    '_pagani_usb_iface_alt_count': 0xfffffff009c13194,
    '_pagani_usb_iface_ep_count': 0xfffffff009c132a4,
    '_pagani_usb_iface_get_ep': 0xfffffff009c133b8,
    '_pagani_usb_ep_direction': 0xfffffff009c1a510,
}

PAGANI_USB_START_SOURCE = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/debug.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
volatile uint32_t pagani_usb_registered = 0;

void pagani_usb_controller_static_init(void) __asm__("__GLOBAL__sub_I_PaganiUsbController.cpp");
void pagani_usb_start(void);
}

extern "C" void pagani_usb_start(void) {
    kern_return_t status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBDeviceFamily");
    if (status != KERN_SUCCESS) {
        panic("PaganiUSB: com.apple.iokit.IOUSBDeviceFamily load failed: %d", status);
    }
    const OSSymbol *usbName = OSSymbol::withCStringNoCopy("IOUSBDeviceController");
    const OSMetaClass *usbMeta = usbName ? OSMetaClass::getMetaClassWithName(usbName) : nullptr;
    if (usbName) {
        usbName->release();
    }
    if (!usbMeta || usbMeta->getClassSize() != PAGANI_DONOR_USB_BYTES) {
        panic("PaganiUSB: donor IOUSBDeviceController metaclass mismatch (%u)",
              usbMeta ? usbMeta->getClassSize() : 0u);
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        panic("PaganiUSB: OSMetaClass::preModLoad failed");
    }
    pagani_usb_controller_static_init();
    status = OSMetaClass::postModLoad(handle);
    if (status != KERN_SUCCESS) {
        panic("PaganiUSB: OSMetaClass::postModLoad failed: %d", status);
    }
    pagani_usb_registered = 1;
    if (OSDictionary *matching = IOService::nameMatching("usb-device")) {
        if (OSIterator *iter = IOService::getMatchingServices(matching)) {
            while (OSObject *obj = iter->getNextObject()) {
                if (IOService *nub = OSDynamicCast(IOService, obj)) {
                    nub->registerService();
                }
            }
            iter->release();
        }
        matching->release();
    }
    IOLog("PaganiUSB: registered PaganiUsbController against donor IOUSBDeviceFamily\\n");
}
'''


def fail(message):
    sys.exit(f'build-pagani-usb: {message}')


def discriminator(name):
    mask = (1 << 64) - 1
    rotl = lambda x, b: ((x << b) | (x >> (64 - b))) & mask  # noqa: E731
    key = bytes([0xb5, 0xd4, 0xc9, 0xeb, 0x79, 0x10, 0x4a, 0x79, 0x6f, 0xec, 0x8b, 0x1b, 0x42, 0x87, 0x81, 0xd4])
    k0, k1 = struct.unpack('<2Q', key)
    v = [0x736f6d6570736575 ^ k0, 0x646f72616e646f6d ^ k1, 0x6c7967656e657261 ^ k0, 0x7465646279746573 ^ k1]

    def rounds(n):
        for _ in range(n):
            v[0] = (v[0] + v[1]) & mask; v[1] = rotl(v[1], 13) ^ v[0]; v[0] = rotl(v[0], 32)
            v[2] = (v[2] + v[3]) & mask; v[3] = rotl(v[3], 16) ^ v[2]
            v[0] = (v[0] + v[3]) & mask; v[3] = rotl(v[3], 21) ^ v[0]
            v[2] = (v[2] + v[1]) & mask; v[1] = rotl(v[1], 17) ^ v[2]; v[2] = rotl(v[2], 32)

    data = name.encode()
    full = len(data) & ~7
    for i in range(0, full, 8):
        m = struct.unpack_from('<Q', data, i)[0]
        v[3] ^= m; rounds(2); v[0] ^= m
    b = (len(data) << 56) & mask
    for i, c in enumerate(data[full:]):
        b |= c << (8 * i)
    v[3] ^= b; rounds(2); v[0] ^= b; v[2] ^= 0xff; rounds(4)
    return (v[0] ^ v[1] ^ v[2] ^ v[3]) % 0xffff + 1


# Precomputed 22H384 SipHash PAC-matched method names; every slot is still verified against
# discriminator(mangled) == donor_div on each run.
PINNED_OPAQUE_NAMES = {
    168: 'usbSlot168_221213', 169: 'usbSlot169_58782', 170: 'usbSlot170_33138', 171: 'usbSlot171_100015',
    172: 'usbSlot172_50753', 173: 'usbSlot173_73008', 174: 'usbSlot174_37449', 175: 'usbSlot175_11186',
    176: 'usbSlot176_124870', 178: 'usbSlot178_105131', 179: 'usbSlot179_25878', 185: 'usbSlot185_35143',
    187: 'usbSlot187_28398', 189: 'usbSlot189_482049', 190: 'usbSlot190_57529', 191: 'usbSlot191_6235',
    197: 'usbSlot197_53977', 199: 'usbSlot199_30847', 200: 'usbSlot200_19453', 201: 'usbSlot201_121529',
    203: 'usbSlot203_12845', 206: 'usbSlot206_105296', 207: 'usbSlot207_7119', 208: 'usbSlot208_6120',
    209: 'usbSlot209_14542', 210: 'usbSlot210_44164', 211: 'usbSlot211_25175', 212: 'usbSlot212_167804',
    213: 'usbSlot213_11623', 214: 'usbSlot214_64737', 215: 'usbSlot215_22328', 216: 'usbSlot216_154938',
    217: 'usbSlot217_47312', 218: 'usbSlot218_435290', 219: 'usbSlot219_30199', 220: 'usbSlot220_52715',
    221: 'usbSlot221_22375', 222: 'usbSlot222_10395', 223: 'usbSlot223_56953', 224: 'usbSlot224_27497',
    225: 'usbSlot225_46295', 226: 'usbSlot226_189418', 227: 'usbSlot227_49307', 228: 'usbSlot228_8540',
    229: 'usbSlot229_48379', 230: 'usbSlot230_71777', 231: 'usbSlot231_148510', 232: 'usbSlot232_22112',
    233: 'usbSlot233_52649', 234: 'usbSlot234_55411',
}


def find_opaque_name(slot, mangled_params, want_div):
    pinned = PINNED_OPAQUE_NAMES.get(slot)
    if pinned is not None:
        sym = f'_ZN{len(BASE_CLASS)}{BASE_CLASS}{len(pinned)}{pinned}E{mangled_params}'
        if discriminator(sym) == want_div:
            return pinned
    for n in range(4000000):
        name = f'usbSlot{slot}_{n}'
        sym = f'_ZN{len(BASE_CLASS)}{BASE_CLASS}{len(name)}{name}E{mangled_params}'
        if discriminator(sym) == want_div:
            return name
    fail(f'unable to find PAC discriminator {want_div:#x} for slot {slot}')


def inspect_donor_controller(kc_bytes, prelink_dir):
    sys.path.insert(0, str(prelink_dir))
    from kc_image import Image, scan

    digest = hashlib.sha256(kc_bytes).hexdigest()
    if digest != PINNED_KERNELCACHE_SHA256:
        fail(f'expected pinned 22H384 kernelcache ({PINNED_KERNELCACHE_SHA256}), got {digest}')
    kc = Image(kc_bytes)
    member = Image(kc.data, kc.entries[FAMILY][1])
    kern = Image(kc.data, kc.entries['com.apple.kernel'][1])
    fixups = kc.fixups()

    text = next(s for s in member.segments if s['name'] == '__TEXT_EXEC')
    const = next(s for s in member.segments if s['name'] == '__DATA_CONST')
    fam_exec = [(s['va'], s['va'] + s['size']) for s in member.segments if s['name'] == '__TEXT_EXEC' and s['size']]
    kern_exec = [(s['va'], s['va'] + s['size']) for s in kern.segments if s['name'] == '__TEXT_EXEC' and s['size']]
    in_ranges = lambda va, spans: any(b <= va < e for b, e in spans)  # noqa: E731

    starts = member.function_starts()
    starts_set = set(starts)
    for helper_name, va in DONOR_HELPERS.items():
        if va not in starts_set or not in_ranges(va, fam_exec):
            fail(f'donor helper {helper_name} @ {va:#x} is not a function start in {FAMILY}')

    # Locate IOUSBDeviceController metaclass registration and instance size.
    meta_refs = set()
    reg_size = None
    for start, end in zip(starts, starts[1:] + [text['va'] + text['filesize']]):
        code = kc.read(start, end - start)
        _, refs, _ = scan(code, start)
        for at, target, kind in refs:
            if kind == 'add' and member.cstring(target) == BASE_CLASS and at + 20 <= end:
                w = struct.unpack_from('<4I', code, at - start)
                if w[0] & 0xffc003ff == 0x91000021 and w[3] & 0xffe0001f == 0x52800003:
                    reg_size = (w[3] >> 5) & 0xffff
                    addr = next((v for s, v, k in refs if s == at - 8 and k == 'add'), None)
                    if addr is not None:
                        meta_refs.add(addr)
    if reg_size != BASE_BYTES or len(meta_refs) != 1:
        fail(f'unexpected {BASE_CLASS} metaclass registration: size={reg_size}, refs={meta_refs}')
    metaclass = next(iter(meta_refs))

    # Locate IOUSBDeviceController vtable via slot 7 getMetaClass().
    matched = []
    for va in range(const['va'], const['va'] + const['size'] - SLOT_COUNT * 8, 8):
        if va not in fixups or va - 16 in fixups or va - 8 in fixups:
            continue
        if struct.unpack('<2Q', kc.read(va - 16, 16)) != (0, 0):
            continue
        if va + 7 * 8 not in fixups:
            continue
        getter = fixups[va + 7 * 8][0]
        if not in_ranges(getter, fam_exec):
            continue
        _, refs, _ = scan(kc.read(getter, 20), getter)
        if any(k == 'add' and t == metaclass for _, t, k in refs):
            matched.append(va)
    if len(matched) != 1:
        fail(f'expected one {BASE_CLASS} vtable, found {len(matched)}')
    vtable_slots = matched[0]
    vtable = vtable_slots - 16

    slots = []
    for i in range(SLOT_COUNT):
        target, auth, key, div, addrdiv = fixups[vtable_slots + i * 8]
        if (auth, key, addrdiv) != (1, 0, 1):
            fail(f'{BASE_CLASS} slot {i} unexpected PAC tuple {(auth, key, addrdiv)}')
        slots.append((target, div))
    if vtable_slots + SLOT_COUNT * 8 in fixups:
        fail(f'{BASE_CLASS} vtable has more than {SLOT_COUNT} slots')

    pure_va, pure_cnt = Counter(t for t, _ in slots).most_common(1)[0]
    if pure_cnt != 18:
        fail(f'expected 18 pure virtual slots on {BASE_CLASS}, found {pure_cnt}')

    # Locate C2 and D2 programmatically.
    d1 = slots[0][0]
    d2 = d1 - 8
    d2_bti, d2_branch = struct.unpack('<2I', kc.read(d2, 8))
    if d2_bti != 0xd503245f or (d2_branch & 0xfc000000) != 0x14000000:
        fail(f'unexpected {BASE_CLASS} D2 at {d2:#x}')
    ctors = []
    for start, end in zip(starts, starts[1:] + [text['va'] + text['filesize']]):
        code = kc.read(start, end - start)
        if not (32 <= len(code) <= 80):
            continue
        calls, refs, _ = scan(code, start)
        if len(calls) == 1 and calls[0][2] and in_ranges(calls[0][1], kern_exec) and \
                len(refs) == 1 and refs[0][2] == 'add' and refs[0][1] == vtable:
            words = struct.unpack(f'<{len(code) // 4}I', code)
            if 0xf2f9b431 in words and 0xdac10a30 in words:
                ctors.append(start)
    if len(ctors) != 1:
        fail(f'expected one {BASE_CLASS} C2 constructor, found {len(ctors)}')

    return dict(
        kernelcache_sha256=digest,
        metaclass=metaclass,
        vtable=vtable,
        vtable_slots=vtable_slots,
        ctor=ctors[0],
        dtor=d2,
        pure_virtual=pure_va,
        slots=slots,
        fam_exec=fam_exec,
        kern_exec=kern_exec,
    )


def generate_abi_header(out_path, abi):
    lines = [
        '#pragma once',
        '#include <IOKit/IOBufferMemoryDescriptor.h>',
        '#include <IOKit/IOService.h>',
        '#include <libkern/c++/OSArray.h>',
        '',
        'struct PaganiUsbIoParam {',
        '    int32_t  endpoint;',
        '    uint32_t pad04;',
        '    IOMemoryDescriptor *mem;',
        '    uint8_t  opaque10[0x18];',
        '    IOReturn status;',
        '    uint32_t timeoutMs;',
        '    uint8_t  isWideAction;',
        '    uint8_t  keepParam;',
        '    uint8_t  pad32[14];',
        '    uint64_t requestLength;',
        '    uint64_t bytesTransferred;',
        '    void    *owner;',
        '    void    *action;',
        '    void    *parameter;',
        '};',
        'static_assert(offsetof(PaganiUsbIoParam, endpoint) == 0x00, "ep");',
        'static_assert(offsetof(PaganiUsbIoParam, mem) == 0x08, "mem");',
        'static_assert(offsetof(PaganiUsbIoParam, status) == 0x28, "status");',
        'static_assert(offsetof(PaganiUsbIoParam, requestLength) == 0x40, "reqLen");',
        'static_assert(offsetof(PaganiUsbIoParam, bytesTransferred) == 0x48, "bytesXfer");',
        '',
    ]
    method_decls = []
    macro_lines = []
    for slot in range(IOSERVICE_SLOTS, SLOT_COUNT):
        target, want_div = abi['slots'][slot]
        is_pure = (target == abi['pure_virtual'])
        pure_suffix = ' = 0' if is_pure else ''
        if slot in KNOWN_METHODS:
            name, ret, params, mangled = KNOWN_METHODS[slot]
            sym = f'_ZN{len(BASE_CLASS)}{BASE_CLASS}{len(name)}{name}E{mangled}'
            if discriminator(sym) != want_div:
                fail(f'known method {sym} diversity mismatch: got {discriminator(sym):#x}, want {want_div:#x}')
            method_decls.append(f'    virtual {ret} {name}({params}){pure_suffix};')
        elif slot in OPAQUE_SIGNATURES:
            macro, ret, params, mangled = OPAQUE_SIGNATURES[slot]
            name = find_opaque_name(slot, mangled, want_div)
            macro_lines.append(f'#define {macro} {name}')
            method_decls.append(f'    virtual {ret} {name}({params}){pure_suffix};')
        else:
            name = find_opaque_name(slot, 'v', want_div)
            method_decls.append(f'    virtual void {name}(){pure_suffix};')

    lines.extend(macro_lines)
    lines.extend([
        '',
        'class IOUSBDeviceController : public IOService {',
        '    OSDeclareAbstractStructors(IOUSBDeviceController)',
        '    unsigned char originalPrivate[0x230 - sizeof(IOService)];',
        'public:',
        '    void free() override;',
        '    IOReturn setProperties(OSObject *properties) override;',
        '    bool start(IOService *provider) override;',
        '    void stop(IOService *provider) override;',
        '    IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3, void *param4) override;',
    ])
    lines.extend(method_decls)
    lines.extend([
        '};',
        'static_assert(sizeof(IOUSBDeviceController) == 0x230, "22H384 IOUSBDeviceController layout");',
        '',
    ])
    out_path.write_text('\n'.join(lines))


def section_bytes(path, segment_name, section_name):
    raw = path.read_bytes()
    cursor = 32
    for _ in range(struct.unpack_from('<I', raw, 16)[0]):
        cmd, size = struct.unpack_from('<II', raw, cursor)
        if cmd == 0x19:
            for index in range(struct.unpack_from('<I', raw, cursor + 64)[0]):
                sec = cursor + 72 + index * 80
                sec_name = raw[sec:sec + 16].split(b'\0', 1)[0].decode()
                seg_name = raw[sec + 16:sec + 32].split(b'\0', 1)[0].decode()
                if (seg_name, sec_name) == (segment_name, section_name):
                    _, sec_size, fileoff = struct.unpack_from('<QQI', raw, sec + 32)
                    return raw[fileoff:fileoff + sec_size]
        cursor += size
    return None


def object_vtable_slots(obj_path, table_symbol):
    raw = obj_path.read_bytes()
    sections, symbols, cursor = [], [], 32
    for _ in range(struct.unpack_from('<I', raw, 16)[0]):
        cmd, size = struct.unpack_from('<II', raw, cursor)
        if cmd == 0x19:
            for index in range(struct.unpack_from('<I', raw, cursor + 64)[0]):
                sec = cursor + 72 + index * 80
                va, sec_size, fileoff = struct.unpack_from('<QQI', raw, sec + 32)
                reloff, nreloc = struct.unpack_from('<II', raw, sec + 56)
                sections.append((va, sec_size, fileoff, reloff, nreloc))
        elif cmd == 2:
            symoff, nsyms, stroff, _ = struct.unpack_from('<4I', raw, cursor + 8)
            for index in range(nsyms):
                strx, kind, _, _, value = struct.unpack_from('<IBBHQ', raw, symoff + index * 16)
                name = raw[stroff + strx:raw.index(b'\0', stroff + strx)].decode()
                symbols.append((name, value, kind))
        cursor += size
    entries = {}
    for va, sec_size, fileoff, reloff, nreloc in sections:
        for index in range(nreloc):
            off, bits = struct.unpack_from('<II', raw, reloff + index * 8)
            if (bits >> 27) & 1 and (bits >> 28) == 11 and ((bits >> 25) & 3) == 3:
                word, = struct.unpack_from('<Q', raw, fileoff + off)
                entries[va + off] = (symbols[bits & 0xffffff][0], word)
    vtable = next(val for name, val, kind in symbols if (kind & 0x0e) == 0x0e and name == table_symbol)
    slots = []
    for i in range(SLOT_COUNT):
        if vtable + 16 + i * 8 not in entries:
            fail(f'{table_symbol} missing vtable slot {i}')
        slots.append(entries[vtable + 16 + i * 8])
    if vtable + 16 + SLOT_COUNT * 8 in entries:
        fail(f'{table_symbol} has more than {SLOT_COUNT} slots')
    return slots, symbols


def load_record(tree, relpath):
    cfg = os.environ.get('XNU_KERNEL_CONFIG', 'RELEASE')
    path = tree / f'build/xnu/ios-obj/{cfg}_ARM64_BCM2837' / relpath.format(cfg=cfg)
    if not path.is_file():
        fail(f'compile record not found: {path}')
    return json.loads(path.read_text().strip().rstrip(','))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=Path.cwd())
    parser.add_argument('--source', type=Path, default=SOURCE)
    parser.add_argument('--kernelcache', type=Path, required=True)
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()

    tree = args.tree.resolve()
    source = args.source.resolve()
    out = (args.out or tree / 'build/pagani-usb').resolve()
    out.mkdir(parents=True, exist_ok=True)

    sys.path.insert(0, str(tree / 'scripts'))
    from kernel_target import TRIPLE, check_object
    if TRIPLE != 'arm64e-apple-ios18.0':
        fail(f'expected arm64e-apple-ios18.0 profile, got {TRIPLE}')

    abi = inspect_donor_controller(args.kernelcache.read_bytes(), tree / 'kits/XnuPrelink')
    cxx_record = load_record(tree, 'iokit/{cfg}/IOPlatformExpert.cpo.json')
    c_record = load_record(tree, 'bsd/{cfg}/ah_core.o.json')
    compile_command = runpy.run_path(str(tree / 'scripts/build-arm-platform.py'))['compile_command']
    clang = cxx_record['arguments'][0]
    sm8750 = tree / 'kits/Sm8750Platform'
    if not (sm8750 / 'Rpmh.h').is_file():
        fail(f'Sm8750Platform kit not found at {sm8750}')

    with tempfile.TemporaryDirectory(dir=out) as temporary:
        work = Path(temporary)
        header = work / 'OriginalUsbControllerABI.h'
        generate_abi_header(header, abi)

        # 1. Compile Dwc3Core.c
        dwc_obj = work / 'Dwc3Core.o'
        c_cmd = compile_command(c_record, source / 'Dwc3Core.c', dwc_obj)
        subprocess.run([*c_cmd, '-I', str(source), '-Wno-unknown-warning-option'],
                       cwd=c_record['directory'], check=True)
        check_object(dwc_obj.read_bytes(), dwc_obj.name)

        # 2. Compile PaganiUsbController.cpp
        ctrl_obj = work / 'PaganiUsbController.o'
        cxx_cmd = compile_command(cxx_record, source / 'PaganiUsbController.cpp', ctrl_obj)
        subprocess.run([*cxx_cmd, '-I', str(work), '-I', str(source), '-I', str(sm8750),
                        '-Wno-unknown-warning-option', '-Wno-missing-designated-field-initializers',
                        '-Wno-unused-but-set-global', '-Wno-unsafe-buffer-usage'],
                       cwd=cxx_record['directory'], check=True)
        check_object(ctrl_obj.read_bytes(), ctrl_obj.name)

        # 3. Verify all 235 PAC vtable slots match 22H384 IOUSBDeviceController 100% bit-for-bit!
        compiled_slots, symbols = object_vtable_slots(ctrl_obj, '__ZTV19PaganiUsbController')
        original_stubs = dict(DONOR_HELPERS)
        original_stubs['__ZN21IOUSBDeviceControllerC2EPK11OSMetaClass'] = abi['ctor']
        original_stubs['__ZN21IOUSBDeviceControllerD2Ev'] = abi['dtor']
        in_fam = lambda va: any(b <= va < e for b, e in abi['fam_exec'])  # noqa: E731
        for i, (sym_name, word) in enumerate(compiled_slots):
            donor_target, donor_div = abi['slots'][i]
            auth = (word >> 63) & 1
            key = (word >> 49) & 3
            addrdiv = (word >> 48) & 1
            div = (word >> 32) & 0xffff
            if (auth, key, addrdiv, div) != (1, 0, 1, donor_div):
                fail(f'PaganiUsbController slot {i} ({sym_name}) PAC mismatch: '
                     f'got {(auth, key, addrdiv, div):#x if False else (auth, key, addrdiv, hex(div))}, '
                     f'want (1, 0, 1, {donor_div:#x})')
            if '21IOUSBDeviceController' in sym_name:
                if donor_target == abi['pure_virtual']:
                    fail(f'PaganiUsbController left pure virtual slot {i} ({sym_name}) unimplemented')
                if not in_fam(donor_target):
                    fail(f'unexpected non-IOUSBDeviceFamily target {donor_target:#x} at slot {i} ({sym_name})')
                original_stubs[sym_name] = donor_target

        # Check every undefined IOUSBDeviceController import is accounted for!
        data_symbols = {
            '__ZN21IOUSBDeviceController10gMetaClassE': abi['metaclass'],
            '__ZTV21IOUSBDeviceController': abi['vtable'],
        }
        # Also include direct calls (start, stop, free, handleUSBReset, handleUSBCableConnect, etc.)
        for i in (14, 44, 86, 87, 117, 195, 196, 198, 204, 205):
            donor_target, _ = abi['slots'][i]
            if not in_fam(donor_target):
                fail(f'expected slot {i} in {FAMILY}')
        direct_methods = {
            '__ZN21IOUSBDeviceController4freeEv': abi['slots'][14][0],
            '__ZN21IOUSBDeviceController13setPropertiesEP8OSObject': abi['slots'][44][0],
            '__ZN21IOUSBDeviceController5startEP9IOService': abi['slots'][86][0],
            '__ZN21IOUSBDeviceController4stopEP9IOService': abi['slots'][87][0],
            '__ZN21IOUSBDeviceController20callPlatformFunctionEPK8OSSymbolbPvS3_S3_S3_': abi['slots'][117][0],
            '__ZN21IOUSBDeviceController16handleUSBSuspendEv': abi['slots'][195][0],
            '__ZN21IOUSBDeviceController14handleUSBResetEv': abi['slots'][196][0],
            '__ZN21IOUSBDeviceController15handleUSBResumeEv': abi['slots'][198][0],
            '__ZN21IOUSBDeviceController21handleUSBCableConnectEv': abi['slots'][204][0],
            '__ZN21IOUSBDeviceController24handleUSBCableDisconnectEv': abi['slots'][205][0],
        }
        undef_ctrl = {name for name, _, kind in symbols
                      if (kind & 0x0e) == 0 and '21IOUSBDeviceController' in name and not name.startswith('l')}
        for sym in sorted(undef_ctrl):
            if sym in data_symbols or sym in original_stubs:
                continue
            if sym in direct_methods:
                original_stubs[sym] = direct_methods[sym]
            else:
                fail(f'unbound IOUSBDeviceController import: {sym}')

        # 4. Strip __DATA,__mod_init_func and globalize __GLOBAL__sub_I_PaganiUsbController.cpp
        llvm_objcopy = shutil.which('llvm-objcopy')
        objcopy_cmd = [llvm_objcopy] if llvm_objcopy else ['xcrun', 'llvm-objcopy']
        ctrl_late = work / 'PaganiUsbController.late.o'
        init_sym = '__GLOBAL__sub_I_PaganiUsbController.cpp'
        subprocess.run([*objcopy_cmd, '--remove-section=__DATA,__mod_init_func',
                        f'--globalize-symbol={init_sym}', str(ctrl_obj), str(ctrl_late)], check=True)
        if section_bytes(ctrl_late, '__DATA', '__mod_init_func') is not None:
            fail('PaganiUsbController.late.o still contains __DATA,__mod_init_func')
        if section_bytes(ctrl_obj, '__TEXT', '__text') != section_bytes(ctrl_late, '__TEXT', '__text'):
            fail('PaganiUsbController.late.o altered __text bytes')
        check_object(ctrl_late.read_bytes(), ctrl_late.name)

        # 5. Emit and assemble .original BTI/B stubs + N_ABS addresses
        text_lines = ['.text', '.p2align 2']
        addr_lines = []
        for sym, target in sorted(original_stubs.items()):
            addr_lines.extend([f'.globl {sym}.original', f'.set {sym}.original, {target:#x}'])
            text_lines.extend([f'.globl {sym}', f'{sym}:', '\tbti c', f'\tb {sym}.original'])
        for sym, target in sorted(data_symbols.items()):
            addr_lines.extend([f'.globl {sym}', f'.set {sym}, {target:#x}'])
        bindings_asm = work / 'usb-donor-bindings.S'
        addresses_asm = work / 'usb-donor-addresses.S'
        bindings_asm.write_text('\n'.join(text_lines) + '\n')
        addresses_asm.write_text('\n'.join(addr_lines) + '\n')
        bindings_obj = work / 'usb-donor-bindings.o'
        addresses_obj = work / 'usb-donor-addresses.o'
        for asm, obj in ((bindings_asm, bindings_obj), (addresses_asm, addresses_obj)):
            subprocess.run([clang, '-target', TRIPLE, '-mkernel', '-miphoneos-version-min=18.0',
                            '-c', str(asm), '-o', str(obj)], cwd=cxx_record['directory'], check=True)
            check_object(obj.read_bytes(), obj.name)

        # 6. Compile PaganiUsbStart.cpp
        start_src = work / 'PaganiUsbStart.cpp'
        start_obj = work / 'PaganiUsbStart.o'
        start_src.write_text(PAGANI_USB_START_SOURCE)
        start_cmd = compile_command(cxx_record, start_src, start_obj)
        subprocess.run([*start_cmd, f'-DPAGANI_DONOR_USB_BYTES={BASE_BYTES}',
                        '-Wno-unknown-warning-option', '-Wno-missing-designated-field-initializers',
                        '-Wno-unused-but-set-global'],
                       cwd=cxx_record['directory'], check=True)
        check_object(start_obj.read_bytes(), start_obj.name)

        # 7. Link-check with ld -r and verify zero unresolved IOUSBDeviceController or donor helper symbols
        objects = [dwc_obj, ctrl_late, bindings_obj, addresses_obj, start_obj]
        check_link = work / 'usb-link-check.o'
        subprocess.run(['xcrun', 'ld', '-r', '-arch', 'arm64e', '-platform_version', 'ios', '18.0', '18.0',
                        '-o', str(check_link), *map(str, objects)], check=True)
        check_object(check_link.read_bytes(), check_link.name)
        nm_u = ['llvm-nm', '-ju'] if shutil.which('llvm-nm') else ['xcrun', 'nm', '-ju']
        remaining = {line.strip() for line in subprocess.check_output([*nm_u, str(check_link)], text=True).splitlines()
                     if ('21IOUSBDeviceController' in line or '_pagani_usb_' in line) and not line.strip().startswith('l')}
        if remaining:
            fail(f'unresolved USB symbols after binding: {sorted(remaining)}')

        # 8. Archive libPaganiUsb.a and verify zero N_SECT IOUSBDeviceController::gMetaClass
        archive = work / 'libPaganiUsb.a'
        ar_cmd = ['llvm-ar', 'rcs', '--format=darwin', str(archive), *map(str, objects)] \
            if (shutil.which('llvm-ar') and os.uname().sysname == 'Linux') else ['xcrun', 'ar', 'rcs', str(archive), *map(str, objects)]
        subprocess.run(ar_cmd, check=True, env=dict(os.environ, ZERO_AR_DATE='1'))
        nm_m = ['llvm-nm', '-m'] if shutil.which('llvm-nm') else ['xcrun', 'nm', '-m']
        listing = subprocess.check_output([*nm_m, str(archive)], text=True)
        if re.search(r'\(__\w+,[^)]+\)[^\n]*\b__ZN21IOUSBDeviceController10gMetaClassE\b', listing):
            fail('libPaganiUsb.a defines IOUSBDeviceController::gMetaClass in a native section')

        report = dict(
            archive=str(out / archive.name),
            archive_sha256=hashlib.sha256(archive.read_bytes()).hexdigest(),
            kernelcache_sha256=abi['kernelcache_sha256'],
            family=FAMILY,
            base_class=BASE_CLASS,
            base_instance_bytes=BASE_BYTES,
            authenticated_virtual_slots=SLOT_COUNT,
            donor_metaclass=hex(abi['metaclass']),
            donor_vtable=hex(abi['vtable']),
            donor_vtable_slots=hex(abi['vtable_slots']),
            donor_ctor=hex(abi['ctor']),
            donor_dtor=hex(abi['dtor']),
            original_stub_count=len(original_stubs),
            donor_helpers={k: hex(v) for k, v in DONOR_HELPERS.items()},
            objects=[o.name for o in objects],
        )
        temp_report = work / 'build-report.json'
        temp_report.write_text(json.dumps(report, indent=2) + '\n')
        archive.replace(out / archive.name)
        temp_report.replace(out / 'build-report.json')

    print(f'PASS: {len(objects)} arm64e objects in {out / "libPaganiUsb.a"} '
          f'({SLOT_COUNT} PAC vtable slots, {len(original_stubs)} donor .original stubs)')


if __name__ == '__main__':
    main()
