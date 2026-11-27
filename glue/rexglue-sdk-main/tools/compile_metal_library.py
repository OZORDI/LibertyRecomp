#!/usr/bin/env python3
"""Compile a Metal source into an embedded library without modifying source assets."""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile


def run(command: list[str]) -> None:
    subprocess.run(command, check=True)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--symbol", required=True)
    parser.add_argument("--sdk", default="macosx")
    parser.add_argument("--deployment-target", default="26.0")
    parser.add_argument("--strict-math", action="store_true",
                        help="Preserve NaN/Inf checks and ordered temporal validation math")
    args = parser.parse_args()
    if not re.fullmatch(r"[A-Za-z_][A-Za-z_0-9]*", args.symbol):
        parser.error("invalid C++ symbol")
    if args.sdk not in ("macosx", "iphoneos", "iphonesimulator"):
        parser.error("unsupported Metal SDK")
    source = args.source.resolve(strict=True)
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    sdk = subprocess.check_output(
        ["xcrun", "--sdk", args.sdk, "--show-sdk-path"], text=True
    ).strip()
    target_flag = {
        "macosx": "-mmacosx-version-min=",
        "iphoneos": "-mios-version-min=",
        "iphonesimulator": "-mios-simulator-version-min=",
    }[args.sdk] + args.deployment_target
    with tempfile.TemporaryDirectory(prefix="liberty-metal-", dir=output.parent) as directory:
        work = Path(directory)
        intermediate, library = work / "source.air", work / "source.metallib"
        # Let xcrun find the installed Metal toolchain; the sysroot selects the platform.
        run(["xcrun", "metal", "-std=metal3.0", "-O2",
             *(["-fno-fast-math"] if args.strict_math else []), "-isysroot", sdk,
             target_flag, "-I", str(source.parent), "-c", str(source), "-o", str(intermediate)])
        run(["xcrun", "metallib", str(intermediate), "-o", str(library)])
        payload = library.read_bytes()
        if not payload.startswith(b"MTLB"):
            raise RuntimeError("compiler output is not a Metal library")
        rows = [", ".join(f"0x{byte:02x}" for byte in payload[offset:offset + 16])
                for offset in range(0, len(payload), 16)]
        text = ("#pragma once\n#include <cstdint>\n\n"
                f"alignas(16) inline constexpr uint8_t {args.symbol}[] = {{\n    "
                + ",\n    ".join(rows) + "\n};\n")
        if not output.exists() or output.read_text() != text:
            temporary = work / "library.h"
            temporary.write_text(text)
            os.replace(temporary, output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
