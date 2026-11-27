#!/usr/bin/env python3
"""Extract current generated PPC bodies for native material differential tests."""

import argparse
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("--generated", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
parser.add_argument("--bindings", action="store_true", help="Extract material pass/stage binding bodies")
args = parser.parse_args()

functions = {
    "gta4_recomp.65.cpp": [("sub_828C6620", "ReferenceRigid"),
                           ("sub_828C66E8", "ReferencePosed")],
    "gta4_recomp.78.cpp": [(name, name) for name in
                           ("__savegprlr_22", "__restgprlr_22",
                            "__savegprlr_23", "__restgprlr_23")],
}
if args.bindings:
    functions = {
        "gta4_recomp.65.cpp": [("sub_828C8F38", "ReferencePass"),
                               ("sub_828C8DB0", "ReferenceVertex"),
                               ("sub_828C8E80", "ReferencePixel")],
        "gta4_recomp.66.cpp": [("sub_828E0048", "ReferenceTextureOwner")],
        "gta4_recomp.78.cpp": [(name, name) for name in
                               ("__savegprlr_27", "__restgprlr_27", "__savegprlr_25", "__restgprlr_25",
                                "__savegprlr_26", "__restgprlr_26")],
    }
bodies = ["// Test-only extraction from current authoritative generated PPC.\n"]
for filename, symbols in functions.items():
    source = (args.generated / filename).read_text()
    for symbol, test_name in symbols:
        marker = f"DEFINE_REX_FUNC({symbol}) {{"
        if source.count(marker) != 1:
            raise SystemExit(f"expected exactly one {symbol} in {filename}")
        start = source.index(marker)
        end = source.find("\nDEFINE_REX_FUNC(", start + len(marker))
        if end < 0:
            raise SystemExit(f"missing function end for {symbol}")
        bodies.append(source[start:end].replace(marker, f"DEFINE_REX_FUNC({test_name}) {{", 1))

args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_text("\n".join(bodies))
