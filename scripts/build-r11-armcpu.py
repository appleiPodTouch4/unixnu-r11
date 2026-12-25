#!/usr/bin/env python3
"""Build OPPO R11 ArmCpu archive from patches/armcpu/ArmCpu.cpp.r11 without touching UniXNU."""
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _board_root():
    for parent in ROOT.parents:
        candidate = parent / 'r11-baseline-clean'
        if (candidate / 'patches/armcpu/ArmCpu.cpp.r11').is_file():
            return candidate
    return (ROOT / '../r11-baseline-clean').resolve()


BOARD = _board_root()
SRC = BOARD / 'patches/armcpu/ArmCpu.cpp.r11'
OUT = ROOT / 'build/armcpu'
OUT.mkdir(parents=True, exist_ok=True)
RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'


def main():
    record = json.loads(RECORD.read_text().strip().rstrip(','))
    args = record['arguments']
    obj = OUT / 'ArmCpu.o'
    cmd = []
    i = 0
    while i < len(args):
        v = args[i]
        if v == record['file']:
            cmd.append(str(SRC))
        elif v == '-o':
            cmd.extend(['-o', str(obj)])
            i += 1
        elif v == '-Xclang' and args[i + 1].startswith('-W'):
            i += 1
        elif not v.startswith('-W'):
            cmd.append(v)
        i += 1
    cmd.extend([
        '-Wall', '-Wextra', '-Werror',
        '-Wno-unused-parameter', '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wno-unknown-warning-option',
        '-Wno-pre-c11-compat', '-Wno-reserved-identifier', '-Wno-documentation',
        '-Wno-inconsistent-missing-override',
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
    ])
    r = subprocess.run(cmd, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        sys.stderr.write(r.stdout[-4000:])
        raise SystemExit(f'Compile failed for {SRC}')
    archive = OUT / 'libArmCpu.a'
    archive.unlink(missing_ok=True)
    ar = subprocess.run(['xcrun', 'ar', 'rcs', str(archive), str(obj)],
                        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if ar.returncode:
        sys.stderr.write(ar.stdout[-4000:])
        raise SystemExit(f'ar failed for {archive}')
    print(f'R11ArmCpu: built {archive} from {SRC}')


if __name__ == '__main__':
    main()
