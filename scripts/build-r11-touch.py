#!/usr/bin/env python3
"""Build OPPO R11 (SDM660, Synaptics S3508 RMI4 + self-contained HID) archive.

Compiles R11TouchLive.cpp, R11TouchBootstrap.cpp, and the self-contained
IOHIDEvent / IOHIDEventServiceQueue / IOHIDEventServiceUserClient / WayneHID
sources against IOPlatformExpert.cpo.json, strips __DATA,__mod_init_func from
the four HID C++ objects so R11TouchBootstrap can register their MetaClasses
explicitly after IOKitBSDInit(), and archives build/r11-touch/libR11Touch.a.
"""
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _board_root():
    for parent in ROOT.parents:
        candidate = parent / 'r11-baseline-clean'
        if (candidate / 'drivers/R11Touch/R11TouchLive.cpp').is_file():
            return candidate
    return (ROOT / '../r11-baseline-clean').resolve()


BOARD = _board_root()
TOUCH_DIR = BOARD / 'drivers/R11Touch'
HID_DIR = TOUCH_DIR / 'hid'
OUT = ROOT / 'build/r11-touch'
OUT.mkdir(parents=True, exist_ok=True)
RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
MACHO_COPY = BOARD / 'scripts/macho-object-copy.py'


def run(cmd):
    r = subprocess.run([str(x) for x in cmd], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        sys.stderr.write(r.stdout[-4000:])
        raise SystemExit(f'Command failed ({r.returncode}): {cmd[0]}')
    return r.stdout


def compile_cxx(record, src, dst, extra):
    args = record['arguments']
    cmd = []
    i = 0
    while i < len(args):
        v = args[i]
        if v == record['file']:
            cmd.append(str(src))
        elif v == '-o':
            cmd.extend(['-o', str(dst)])
            i += 1
        elif v == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not v.startswith('-W'):
            cmd.append(v)
        i += 1
    cmd.extend([
        '-Wall', '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-unused-variable',
        '-Wno-c99-designator', '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
        '-Wno-unnecessary-virtual-specifier', '-Wno-missing-designated-field-initializers',
        '-Wno-pre-c11-compat', '-Wno-reserved-identifier', '-Wno-documentation',
        '-Wno-inconsistent-missing-override', '-Wno-switch', '-Wno-sign-compare',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-I', str(TOUCH_DIR),
        '-I', str(HID_DIR),
    ])
    cmd.extend(extra)
    r = subprocess.run(cmd, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        sys.stderr.write(r.stdout[-4000:])
        raise SystemExit(f'Compile failed for {src}')


def main():
    record = json.loads(RECORD.read_text().strip().rstrip(','))
    live_obj = OUT / 'R11TouchLive.o'
    boot_obj = OUT / 'R11TouchBootstrap.o'
    compile_cxx(record, TOUCH_DIR / 'R11TouchLive.cpp', live_obj, [])
    compile_cxx(record, TOUCH_DIR / 'R11TouchBootstrap.cpp', boot_obj, [])

    objs = [live_obj, boot_obj]
    hid_sources = [
        'IOHIDEvent.cpp',
        'IOHIDEventServiceQueue.cpp',
        'IOHIDEventServiceUserClient.cpp',
        'WayneHID.cpp',
    ]
    for name in hid_sources:
        raw_obj = OUT / (name.replace('.cpp', '.o'))
        late_obj = OUT / (name.replace('.cpp', '.late.o'))
        compile_cxx(record, HID_DIR / name, raw_obj, [])
        run([
            sys.executable, MACHO_COPY,
            '--remove-section=__DATA,__mod_init_func',
            f'--globalize-symbol=__GLOBAL__sub_I_{name}',
            raw_obj, late_obj,
        ])
        objs.append(late_obj)

    archive = OUT / 'libR11Touch.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, *objs])
    print(f'R11Touch: built {archive} ({len(objs)} objects)')


if __name__ == '__main__':
    main()
