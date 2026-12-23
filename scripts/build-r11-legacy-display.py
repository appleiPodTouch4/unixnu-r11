#!/usr/bin/env python3
"""Build the OPPO R11 (SDM660, iOS 16.5 / 20F66) NativeLegacyDisplay + AppleKeyStoreState late archive.

Generates OriginalLegacyFramebufferABI.h (338 virtual slots, 0x1660 bytes) and
original-bindings.S from scripts/data/ios165-mobile-graphics-legacy-abi.json,
compiles R11LegacyDisplay.cpp, R11LegacyDisplayProbe.cpp, and NativeKeyStoreEvents.cpp
against the recorded XNU IOPlatformExpert.cpo.json ABI, defers C++ static initializers
out of __DATA,__mod_init_func, and archives build/native-legacy-display/libNativeLegacyDisplay.late.a
with build-report.json for build-xnu-4k-baseline.sh.
"""
import hashlib
import json
import os
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _board_root():
    override = os.environ.get('R11_BOARD')
    if override:
        return Path(override).resolve()
    for parent in ROOT.parents:
        candidate = parent / 'r11-baseline-clean'
        if (candidate / 'drivers/R11Display/R11LegacyDisplay.cpp').is_file():
            return candidate
    return (ROOT / '../r11-baseline-clean').resolve()


BOARD = _board_root()
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
ABI_JSON = BOARD / 'scripts/data/ios165-mobile-graphics-legacy-abi.json'
RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
DISPLAY_SRC = BOARD / 'drivers/R11Display/R11LegacyDisplay.cpp'
PROBE_SRC = BOARD / 'drivers/R11Display/R11LegacyDisplayProbe.cpp'
AKS_SRC = BOARD / 'drivers/R11Display/NativeKeyStoreEvents.cpp'
if not AKS_SRC.is_file():
    AKS_SRC = ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp'
if not AKS_SRC.is_file():
    AKS_SRC = BOARD.parent / 'UniXNU/drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp'
GOP_HDR_DIR = ROOT / 'drivers/GopFramebuffer'
if not (GOP_HDR_DIR / 'NativeLegacyRequest.h').is_file():
    GOP_HDR_DIR = BOARD.parent / 'UniXNU/drivers/GopFramebuffer'
MACHO_COPY = BOARD / 'scripts/macho-object-copy.py'

_kit = next((p for p in (ROOT / 'kits/XnuPrelink', ROOT / 'kits/NativePrelink',
                         BOARD.parent / 'UniXNU/kits/XnuPrelink')
             if (p / 'native_prelink.py').is_file()), None)
if _kit is None:
    raise SystemExit('native_prelink.py not found')
sys.path.insert(0, str(_kit))
from native_prelink import macho  # noqa: E402


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def run(cmd, cwd=None):
    try:
        return subprocess.run([str(x) for x in cmd], cwd=cwd, check=True,
                              capture_output=True, text=True, timeout=600).stdout
    except subprocess.CalledProcessError as e:
        (OUT / 'compile.log').write_text((e.stdout or '') + (e.stderr or ''))
        sys.stderr.write(e.stdout or '')
        sys.stderr.write(e.stderr or '')
        raise SystemExit(f'R11Display build failed (rc={e.returncode}); see {OUT / "compile.log"}')


def compile_cxx(record, source, obj, extra):
    cmd = []
    args = record['arguments']
    i = 0
    while i < len(args):
        val = args[i]
        if val == record['file']:
            cmd.append(str(source))
        elif val in ('-o', '-MF', '-MT', '-MJ'):
            if val == '-o':
                cmd += ['-o', str(obj)]
            i += 1
        elif val == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
            i += 1
        elif not val.startswith('-W'):
            cmd.append(val)
        i += 1
    cmd += [
        '-Wall', '-Wextra', '-Werror',
        '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wno-unknown-warning-option',
        '-Wno-unnecessary-virtual-specifier', '-Wno-missing-designated-field-initializers',
        '-Wno-pre-c11-compat', '-Wno-reserved-identifier', '-Wno-extern-c-compat',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(OUT),
        '-I', str(GOP_HDR_DIR),
    ] + extra
    run(cmd, cwd=record['directory'])


def main():
    if not RECORD.is_file():
        raise SystemExit(f'Missing {RECORD}')
    audit = json.loads(ABI_JSON.read_text())
    pure = set(audit['abstract_slots'])
    methods = audit['methods']
    n_slots = audit['legacy_virtual_entries']
    inst_bytes = audit['legacy_instance_bytes']
    if n_slots != 338 or inst_bytes != 0x1660:
        raise SystemExit(f'Unexpected iOS 16.5 ABI: slots={n_slots} bytes={hex(inst_bytes)}')

    # 1. Generate OriginalLegacyFramebufferABI.h for iOS 16.5 (20F66)
    header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Auto-generated iOS 16.5 (20F66) IOMobileFramebufferLegacy ABI header (338 slots, 0x1660 bytes).
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
struct OriginalLegacySwapRequest;
class IOMobileFramebufferLegacy : public IOService {{
    OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
    unsigned char originalPrivate[{hex(inst_bytes)} - sizeof(IOService)];
public:
    // Verified in slot 246 (getDisplayDimensions): width=+5208 (0x1458), height=+5212 (0x145c)
    void installBootDimensions(uint32_t width, uint32_t height) {{
        *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this) + 5208) = width;
        *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this) + 5212) = height;
    }}
    // Verified in completeCurrentSwap (slot 330/281): current=+4872, pendingQueue=+4880/+4888,
    // request tqe_next=+2408, tqe_prev=+2416.
    const OriginalLegacySwapRequest *pendingSwapRequest() const {{
        const OriginalLegacySwapRequest *request = nullptr;
        memcpy(&request, reinterpret_cast<const unsigned char *>(this) + 4880, sizeof(request));
        return request;
    }}
    bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
        auto self = reinterpret_cast<unsigned char *>(this);
        auto bytes = reinterpret_cast<const unsigned char *>(request);
        const void *current = nullptr, *head = nullptr, *tail = nullptr, *next = nullptr, *previous = nullptr;
        memcpy(&current, self + 4872, 8);
        memcpy(&head, self + 4880, 8);
        memcpy(&tail, self + 4888, 8);
        if (!request || current || head != request) return false;
        memcpy(&next, bytes + 2408, 8);
        memcpy(&previous, bytes + 2416, 8);
        if (previous != self + 4880) return false;
        if (next) {{
            const void *link = self + 4880;
            memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next)) + 2416, &link, 8);
        }} else if (tail != bytes + 2408) return false;
        memcpy(self + 4872, &request, 8);
        if (next) {{
            memcpy(self + 4880, &next, 8);
        }} else {{
            const void *empty = nullptr, *emptyTail = self + 4880;
            memcpy(self + 4880, &empty, 8);
            memcpy(self + 4888, &emptyTail, 8);
        }}
        return true;
    }}
    void free() override;
    bool init(OSDictionary *properties = nullptr) override;
    IOReturn setProperties(OSObject *) override;
    void systemWillShutdown(IOOptionBits) override;
    IOService *probe(IOService *, SInt32 *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) override;
    IOReturn setPowerState(unsigned long, IOService *) override;
'''
    for i in range(168, n_slots):
        if i == 184:
            header += '    virtual bool isMainDisplay();\n'
        elif i == 188:
            header += '    virtual IOReturn getDotPitch(uint32_t *);\n'
        elif i == 212:
            header += '    virtual IOReturn supportedFrameInfo(uint32_t, uint32_t *, char *, uint32_t *) = 0;\n'
        elif i == 246:
            header += '    virtual void getDisplayDimensions(uint32_t *, uint32_t *);\n'
        elif i == 274:
            header += '    virtual bool startHardware();\n'
        elif i == 276:
            header += '    virtual void kickSwapQueue();\n'
        elif i == 281:
            header += '    virtual void completeCurrentSwap();\n'
        elif i == 282:
            header += '    virtual bool validateSwap(const OriginalLegacySwapRequest *);\n'
        elif i == 287:
            header += '    virtual bool getRefreshAttributes(uint64_t *, bool);\n'
        elif i == 321:
            header += '    virtual IOReturn collectCompletionReports(uint32_t, void *, uint32_t *, uint32_t) = 0;\n'
        elif i in pure:
            header += f'    virtual __attribute__((noreturn)) void opaque{i}() = 0;\n'
        else:
            header += f'    virtual void opaque{i}();\n'
    header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy) == {hex(inst_bytes)}, "iOS 16.5 IOMobileFramebufferLegacy size");\n'
    (OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)

    # 2. Compile R11LegacyDisplay.cpp, R11LegacyDisplayProbe.cpp, NativeKeyStoreEvents.cpp
    record = json.loads(RECORD.read_text().strip().rstrip(','))
    disp_obj = OUT / 'R11LegacyDisplay.o'
    probe_obj = OUT / 'R11LegacyDisplayProbe.o'
    aks_obj = OUT / 'NativeKeyStoreEvents.o'

    compile_cxx(record, DISPLAY_SRC, disp_obj, [])
    compile_cxx(record, PROBE_SRC, probe_obj, [])
    compile_cxx(record, AKS_SRC, aks_obj, [])

    # 3. Inspect R11LegacyDisplay.o vtable and generate original-bindings.S
    raw = disp_obj.read_bytes()
    img = macho(raw)
    st = next(p for c, p, _ in img['commands'] if c == 2)
    symoff, nsyms, stroff, _ = struct.unpack_from('<4I', raw, st + 8)
    symbols = []
    for i in range(nsyms):
        ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, symoff + i * 16)
        name = raw[stroff + ix:raw.index(b'\0', stroff + ix)].decode()
        symbols.append((name, va, kind))
    vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
    relocs = {}
    for seg in img['segments']:
        for sec in seg['sections']:
            if sec['va'] <= vtable < sec['va'] + sec['size']:
                ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                    if (bits >> 27) & 1 and (bits >> 28) == 0 and ((bits >> 25) & 3) == 3:
                        relocs[sec['va'] + offset] = symbols[bits & 0xffffff][0]
    compiled = [relocs.get(vtable + 16 + i * 8) for i in range(n_slots)]
    if not all(compiled) or (vtable + 16 + n_slots * 8) in relocs:
        missing = [i for i, x in enumerate(compiled) if not x]
        raise SystemExit(f'R11LegacyDisplay vtable mismatch: missing={missing[:10]}, next_slot={(vtable + 16 + n_slots * 8) in relocs}')

    bindings = {
        '__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass': int(audit['legacy_ctor'], 16),
        '__ZN25IOMobileFramebufferLegacyD2Ev': 0xfffffff004c0dc08,
        '__ZN25IOMobileFramebufferLegacy10gMetaClassE': int(audit['legacy_gMetaClass'], 16),
        '__ZTV25IOMobileFramebufferLegacy': int(audit['legacy_vptr'], 16) - 16,
        # Audited iOS 16.5 (20F66) com.apple.iokit.IOSurface getters
        # +0x38 是 IOMemoryDescriptor*（见 0xfffffff004a50560 与 IOSurface vtable 0xfffffff005deaca0）；
        # 原 0xfffffff004a5083c 读的是 +0x30（仅外部地址范围路径使用，普通 IOSurface 为 NULL）。
        '_native_legacy_surface_descriptor': 0xfffffff004a5071c,
        '_native_legacy_surface_width':      0xfffffff004a507ec,
        '_native_legacy_surface_height':     0xfffffff004a507f4,
        '_native_legacy_surface_stride':     0xfffffff004a50804,
        '_native_legacy_surface_format':     0xfffffff004a507bc,
        '_native_legacy_surface_allocation': 0xfffffff004a5082c,
        '_native_legacy_surface_planes':     0xfffffff004a50824,
        # Audited iOS 16.5 (20F66) IOMobileFramebufferLegacy helpers
        '_native_legacy_vsync_notify':           0xfffffff004c1d838,
        '_native_legacy_set_refresh_properties': 0xfffffff004c25610,
    }
    owned = []
    for i, name in enumerate(compiled):
        expected = int(methods[i]['address'], 16)
        if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
            owned.append(i)
        elif '25IOMobileFramebufferLegacy' in name:
            if i in pure:
                raise SystemExit(f'Abstract slot {i} left unbound in NativeLegacyDisplay')
            bindings[name] = expected

    # Also bind any direct non-vtable references to IOMobileFramebufferLegacy methods (e.g. super:: calls)
    for name, _, kind in symbols:
        if kind == 1 and '25IOMobileFramebufferLegacy' in name and name not in bindings:
            # Map known super:: calls by slot
            if '4freeEv' in name:
                bindings[name] = int(methods[14]['address'], 16)
            elif '4stopEP9IOService' in name:
                bindings[name] = int(methods[87]['address'], 16)
            elif '5startEP9IOService' in name:
                bindings[name] = int(methods[86]['address'], 16)
            elif '13setPowerStateEmP9IOService' in name:
                bindings[name] = int(methods[155]['address'], 16)
            elif '13newUserClientEP4taskPvjPP12IOUserClient' in name:
                bindings[name] = int(methods[141]['address'], 16)
            elif '20getRefreshAttributesEPyb' in name:
                bindings[name] = int(methods[287]['address'], 16)
            elif '19completeCurrentSwapEv' in name:
                bindings[name] = int(methods[281]['address'], 16)
            else:
                raise SystemExit(f'Unmapped IOMobileFramebufferLegacy symbol: {name}')

    asm = OUT / 'original-bindings.S'
    asm.write_text(''.join(f'.globl {k}\n.set {k}, {v:#x}\n' for k, v in sorted(bindings.items())))
    bindings_obj = OUT / 'original-bindings.o'
    run(['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64', '-miphoneos-version-min=17.0',
         '-c', asm, '-o', bindings_obj])

    # 4. Strip __DATA,__mod_init_func and globalize __GLOBAL__sub_I_* for late registration
    disp_late = OUT / 'R11LegacyDisplay.late.o'
    aks_late = OUT / 'NativeKeyStoreEvents.late.o'
    run([sys.executable, MACHO_COPY, '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_R11LegacyDisplay.cpp', disp_obj, disp_late])
    run([sys.executable, MACHO_COPY, '--remove-section=__DATA,__mod_init_func',
         '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp', aks_obj, aks_late])

    # 5. Archive into libNativeLegacyDisplay.late.a and write build-report.json
    archive = OUT / 'libNativeLegacyDisplay.late.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, disp_late, probe_obj, aks_late, bindings_obj])

    report = {
        'os_profile': 'ios-16.5-20F66',
        'archive_sha256': sha(archive),
        'source_sha256': {},
        'virtual_entries': n_slots,
        'owned_entries': owned,
        'bindings_count': len(bindings),
    }
    (OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    print(f'R11LegacyDisplay: built {archive} ({len(bindings)} bindings, {len(owned)} owned slots)')


if __name__ == '__main__':
    main()
