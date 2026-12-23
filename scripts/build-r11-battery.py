#!/usr/bin/env python3
"""Build OPPO R11 battery/charger archive (QUP2 bq27541 + SPMI v3 SMB2 + IOPMPowerSource)."""
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _board_root():
    for parent in ROOT.parents:
        candidate = parent / 'r11-baseline-clean'
        if (candidate / 'drivers/R11Battery/R11Battery.cpp').is_file():
            return candidate
    return (ROOT / '../r11-baseline-clean').resolve()


BOARD = _board_root()
BAT_DIR = BOARD / 'drivers/R11Battery'
OUT = ROOT / 'build/r11-battery'
OUT.mkdir(parents=True, exist_ok=True)
RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
MACHO_COPY = BOARD / 'scripts/macho-object-copy.py'


def run(cmd):
    r = subprocess.run([str(x) for x in cmd], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        sys.stderr.write(r.stdout[-4000:])
        raise SystemExit(f'Command failed ({r.returncode}): {cmd[0]}')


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
        '-I', str(BAT_DIR),
    ])
    r = subprocess.run(cmd, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        sys.stderr.write(r.stdout[-4000:])
        raise SystemExit(f'Compile failed for {src}')


def main():
    record = json.loads(RECORD.read_text().strip().rstrip(','))
    raw_obj = OUT / 'R11Battery.o'
    late_obj = OUT / 'R11Battery.late.o'
    compile_cxx(record, BAT_DIR / 'R11Battery.cpp', raw_obj)
    run([
        sys.executable, MACHO_COPY,
        '--remove-section=__DATA,__mod_init_func',
        '--globalize-symbol=__GLOBAL__sub_I_R11Battery.cpp',
        raw_obj, late_obj,
    ])
    archive = OUT / 'libR11Battery.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, late_obj])
    print(f'R11Battery: built {archive}')


if __name__ == '__main__':
    main()
