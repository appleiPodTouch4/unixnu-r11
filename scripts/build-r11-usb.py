#!/usr/bin/env python3
"""Build OPPO R11 (SDM660, Synopsys DWC3 HS + Apple USBMux + CDC-ACM) archive."""
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _board_root():
    for parent in ROOT.parents:
        candidate = parent / 'r11-baseline-clean'
        if (candidate / 'drivers/R11Usb/R11UsbDwc3.cpp').is_file():
            return candidate
    return (ROOT / '../r11-baseline-clean').resolve()


BOARD = _board_root()
USB_DIR = BOARD / 'drivers/R11Usb'
OUT = ROOT / 'build/r11-usb'
OUT.mkdir(parents=True, exist_ok=True)
RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'


def compile_cxx(record, src, dst):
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
        '-I', str(ROOT / '.cache/xnu-work/bsd'),
        '-I', str(USB_DIR),
    ])
    r = subprocess.run(cmd, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        sys.stderr.write(r.stdout[-4000:])
        raise SystemExit(f'Compile failed for {src}')


def main():
    record = json.loads(RECORD.read_text().strip().rstrip(','))
    obj = OUT / 'R11UsbDwc3.o'
    compile_cxx(record, USB_DIR / 'R11UsbDwc3.cpp', obj)
    archive = OUT / 'libR11Usb.a'
    archive.unlink(missing_ok=True)
    r = subprocess.run(['xcrun', 'ar', 'rcs', str(archive), str(obj)],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        sys.stderr.write(r.stdout[-4000:])
        raise SystemExit('ar failed for libR11Usb.a')
    print(f'R11Usb: built {archive}')


if __name__ == '__main__':
    main()
