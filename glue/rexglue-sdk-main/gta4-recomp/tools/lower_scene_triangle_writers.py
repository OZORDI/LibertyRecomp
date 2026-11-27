"""Compile the title's dynamic triangle emitters against the native scene sink."""
import argparse
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("--generated", required=True, type=Path)
parser.add_argument("--output", required=True, type=Path)
args = parser.parse_args()

# Keep the title's SIMD transforms, attribute stores, splitting and flush
# decisions in their original instruction order. Only the actual batch
# reservation/submission calls change. Guest and diagnostic builds retain the
# separately compiled original functions.
writers = [
    ("gta4_recomp.16.cpp", "8231FD20", "DrawTriangles", (1, 1)),
    ("gta4_recomp.17.cpp", "8233ED88", "AppendTriangles", (2, 1)),
    ("gta4_recomp.17.cpp", "8233F608", "DrawTriangleGroups", (0, 1)),
]
functions = []
for filename, address, name, expected in writers:
    unit = (args.generated / filename).read_text()
    marker = f"DEFINE_REX_FUNC(sub_{address}) {{"
    start = unit.index(marker)
    end = unit.index("\nDEFINE_REX_FUNC(", start + len(marker))
    body = unit[start:end].replace(marker, f"void {name}(PPCContext& ctx, uint8_t* base) {{", 1)
    for source, target, count in zip(("sub_82A3DAB0", "sub_82A3DF50"),
                                     ("BeginTriangles", "CommitTriangles"), expected):
        call = f"{source}(ctx, base);"
        if body.count(call) != count:
            raise ValueError(f"{filename} {address} has a changed {source} batch contract")
        body = body.replace(call, f"{target}(ctx, base);")
    if name == "DrawTriangleGroups":
        body = body.replace("sub_8233ED88(ctx, base);", "AppendTriangles(ctx, base);")
    functions.append(body)
args.output.write_text("\n".join(functions))
