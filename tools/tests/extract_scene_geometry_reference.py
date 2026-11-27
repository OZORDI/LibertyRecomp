#!/usr/bin/env python3
"""Extract current generated instructions for native geometry differential tests."""
import argparse
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("--generated", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
functions = {
    "gta4_recomp.65.cpp": [("sub_828BFC00", "ReferenceIndexed")],
    "gta4_recomp.66.cpp": [("sub_828E7000", "ReferenceGeometry")],
    "gta4_recomp.78.cpp": [(name, name) for name in ("__savegprlr_26", "__restgprlr_26")],
}
bodies = []
for filename, symbols in functions.items():
    source = (args.generated / filename).read_text()
    for symbol, replacement in symbols:
        marker = f"DEFINE_REX_FUNC({symbol}) {{"
        if source.count(marker) != 1:
            raise SystemExit(f"expected exactly one {symbol} in {filename}")
        start = source.index(marker)
        end = source.find("\nDEFINE_REX_FUNC(", start + len(marker))
        if end < 0:
            raise SystemExit(f"missing end of {symbol}")
        bodies.append(source[start:end].replace(marker, f"DEFINE_REX_FUNC({replacement}) {{", 1))
args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_text("\n".join(bodies))
