#!/usr/bin/env python3
"""构建 OPPO R11 Adreno 512 内核静态库 (libR11Adreno512.a)。"""
import json
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def _board_root():
    for parent in ROOT.parents:
        candidate = parent / 'r11-baseline-clean'
        if (candidate / 'drivers/R11Adreno512/R11Adreno512.cpp').is_file():
            return candidate
    return (ROOT / '../r11-baseline-clean').resolve()


BOARD = _board_root()
GPU_DIR = BOARD / 'drivers/R11Adreno512'
FW_DIR = BOARD / '.cache/firmware/gpu'
OUT = ROOT / 'build/r11-adreno512'
OUT.mkdir(parents=True, exist_ok=True)
RECORD = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
MACHO_COPY = BOARD / 'scripts/macho-object-copy.py'
GEN_FW = BOARD / 'scripts/gen-r11-a512-fw.py'
GEN_METAL = BOARD / 'scripts/gen-r11-metal-plugin.py'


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
        '-I', str(GPU_DIR),
        '-I', str(OUT),
    ])
    r = subprocess.run(cmd, cwd=record['directory'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        sys.stderr.write(r.stdout[-4000:])
        raise SystemExit(f'Compile failed for {src}')


def main():
    if not (FW_DIR / 'a530_pfp.fw').is_file():
        print(f'R11Adreno512: missing firmware under {FW_DIR}, skipping archive')
        return
    fw_hdr = OUT / 'R11A512Fw.h'
    run([sys.executable, GEN_FW, '--fw-dir', FW_DIR, '--output', fw_hdr])
    metal_hdr = OUT / 'R11MetalPluginBlob.h'
    run([
        sys.executable, GEN_METAL,
        '--src', GPU_DIR / 'NativeAdrenoMetalB4.mm',
        '--include-dir', GPU_DIR,
        '--out-dir', OUT / 'metal-b4',
        '--header', metal_hdr,
    ])

    record = json.loads(RECORD.read_text().strip().rstrip(','))
    raw_obj = OUT / 'R11Adreno512.o'
    compile_cxx(record, GPU_DIR / 'R11Adreno512.cpp', raw_obj)
    kmd_raw = OUT / 'R11Adreno512Kmd.o'
    kmd_late = OUT / 'R11Adreno512Kmd.late.o'
    compile_cxx(record, GPU_DIR / 'R11Adreno512Kmd.cpp', kmd_raw)
    run([
        sys.executable, MACHO_COPY,
        '--remove-section=__DATA,__mod_init_func',
        '--globalize-symbol=__GLOBAL__sub_I_R11Adreno512Kmd.cpp',
        kmd_raw, kmd_late,
    ])
    archive = OUT / 'libR11Adreno512.a'
    archive.unlink(missing_ok=True)
    run(['xcrun', 'ar', 'rcs', archive, raw_obj, kmd_late])
    print(f'R11Adreno512: built {archive}')


if __name__ == '__main__':
    main()
