#!/usr/bin/env python3
"""从本地提取的 OPPO R11 原厂 Adreno 512 固件生成构建期头文件 R11A512Fw.h。

默认读取目录: r11-baseline-clean/.cache/firmware/gpu/
必需文件:
  - a530_pfp.fw
  - a530_pm4.fw
  - a512_zap.mdt
  - a512_zap.b02

注意: 专有固件二进制与生成的头文件均不得提交到 Git。
"""
import argparse
import hashlib
from pathlib import Path

EXPECTED = [
    ("kA530PfpFw", "a530_pfp.fw", "ed2c860ae56c5061d630b40cbe0aae6b0c4c4d0422b91b838973fbee66a3b00e"),
    ("kA530Pm4Fw", "a530_pm4.fw", "6419f35956ec7307af83723fedfba752520bacd8389eda0d0120e185e4cb1d3f"),
    ("kA512ZapMdt", "a512_zap.mdt", "dfb986ecf0526c712970ecaf41d0f3277c08914bb2611e86493507bc394f7aaf"),
    ("kA512ZapB02", "a512_zap.b02", "c55a92430d150bf049a50aa95af83921c502d2bff151ba49a2d9056b30db9469"),
]


def fmt_c_array(name: str, data: bytes) -> str:
    rows = [
        "  " + ", ".join(f"0x{b:02x}" for b in data[i : i + 16]) + ","
        for i in range(0, len(data), 16)
    ]
    return f"static const uint8_t {name}[{len(data)}] = {{\n" + "\n".join(rows) + "\n};\n"


def main() -> None:
    repo = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fw-dir", type=Path, default=repo / ".cache/firmware/gpu")
    parser.add_argument("--output", type=Path, default=repo / "build/r11-adreno512/R11A512Fw.h")
    parser.add_argument("--no-verify", action="store_true", help="跳过 SHA-256 校验")
    args = parser.parse_args()

    chunks = [
        "/* 由 scripts/gen-r11-a512-fw.py 在构建期生成，禁止提交到 Git。 */\n"
        "#pragma once\n"
        "#include <stdint.h>\n"
    ]
    for sym, fname, expected_sha in EXPECTED:
        path = args.fw_dir / fname
        if not path.is_file():
            raise SystemExit(f"缺少专有 GPU 固件: {path}")
        data = path.read_bytes()
        digest = hashlib.sha256(data).hexdigest()
        if not args.no_verify and digest != expected_sha:
            raise SystemExit(f"{fname}: SHA-256 不匹配 (got {digest}, want {expected_sha})")
        chunks.append(fmt_c_array(sym, data))

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text("".join(chunks))
    print(f"generated {args.output}")


if __name__ == "__main__":
    main()
