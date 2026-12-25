#!/usr/bin/env python3
"""编译 OPPO R11 (iOS 16.5 / 20F66) Stage B4 NativeAdrenoMetal.bundle 并生成内嵌头文件。"""
import argparse
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path


def run(cmd):
    r = subprocess.run([str(x) for x in cmd], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if r.returncode:
        sys.stderr.write(r.stdout[-4000:])
        raise SystemExit(f'Command failed ({r.returncode}): {" ".join(map(str, cmd))}')
    return r.stdout


def format_c_array(name, data):
    lines = [f'static const unsigned char {name}[{len(data)}] = {{']
    for i in range(0, len(data), 16):
        chunk = ', '.join(f'0x{b:02x}' for b in data[i:i + 16])
        lines.append(f'  {chunk},')
    lines.append('};')
    return '\n'.join(lines)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--src', type=Path, required=True)
    ap.add_argument('--include-dir', type=Path, required=True)
    ap.add_argument('--out-dir', type=Path, required=True)
    ap.add_argument('--header', type=Path, required=True)
    args = ap.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path']).strip()
    bin_path = args.out_dir / 'NativeAdrenoMetal'

    # 编译为 arm64 iOS 16.5 bundle，动态符号（_MTLDevice / libSystem / dlopen）运行时从共享缓存解析。
    run([
        'xcrun', '--sdk', 'iphoneos', 'clang++',
        '-target', 'arm64-apple-ios16.5',
        '-isysroot', sdk,
        '-std=c++17',
        '-x', 'objective-c++',
        '-bundle',
        '-O2',
        '-fno-exceptions',
        '-fno-rtti',
        '-fobjc-abi-version=2',
        '-I', args.include_dir,
        '-lobjc',
        '-framework', 'Metal',
        '-Wl,-segalign,0x1000',
        '-Wl,-install_name,/System/Library/Extensions/NativeAdrenoMetal.bundle/NativeAdrenoMetal',
        '-o', bin_path,
        args.src,
    ])

    ldid = shutil.which('ldid')
    signed = False
    if ldid:
        r = subprocess.run([ldid, '-S', str(bin_path)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        signed = (r.returncode == 0)
    if not signed:
        run(['codesign', '-f', '-s', '-', '--identifier', 'com.apple.NativeAdrenoMetal', bin_path])

    plist_dict = {
        'CFBundleDevelopmentRegion': 'English',
        'CFBundleExecutable': 'NativeAdrenoMetal',
        'CFBundleIdentifier': 'com.apple.NativeAdrenoMetal',
        'CFBundleInfoDictionaryVersion': '6.0',
        'CFBundleName': 'NativeAdrenoMetal',
        'CFBundlePackageType': 'BNDL',
        'CFBundleShortVersionString': '1.0',
        'CFBundleSignature': '????',
        'CFBundleSupportedPlatforms': ['iPhoneOS'],
        'CFBundleVersion': '1',
        'MinimumOSVersion': '16.5',
        'NSPrincipalClass': 'NativeAdrenoMetalDevice',
        'UIDeviceFamily': [1],
        'UIRequiredDeviceCapabilities': ['arm64'],
    }
    plist_bytes = plistlib.dumps(plist_dict, fmt=plistlib.FMT_XML)
    (args.out_dir / 'Info.plist').write_bytes(plist_bytes)
    bin_bytes = bin_path.read_bytes()

    header_text = (
        '// 自动生成：Stage B4 NativeAdrenoMetal.bundle 内嵌载荷（iOS 16.5 / 20F66）\n'
        '#pragma once\n\n'
        + format_c_array('kNativeAdrenoMetalPlist', plist_bytes)
        + '\n\n'
        + format_c_array('kNativeAdrenoMetalBin', bin_bytes)
        + '\n'
    )
    args.header.write_text(header_text)
    print(f'gen-r11-metal-plugin: bin={len(bin_bytes)}B plist={len(plist_bytes)}B -> {args.header}')


if __name__ == '__main__':
    main()
