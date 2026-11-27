"""Compile the game's target passes with their native attachment outputs."""
import argparse
from pathlib import Path
import re

parser = argparse.ArgumentParser()
parser.add_argument("--generated", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()

# Arguments below are title locals at the verified call sites. Zero indicates
# an absent rectangle, origin or clear color. Capture each before the next
# iteration of the title's mip, atlas or tile loop can overwrite its scratch.
passes = [
    (10, "82272240", "AtlasTile", {
        "82272408": "Atlas(base, ctx, 20)", "82272420": "Atlas(base, ctx, 0)"}),
    (32, "824F6EA8", "MipChain", {
        "824F72DC": "Mip(base, ctx, 0)", "824F72F0": "Mip(base, ctx, 256)"}),
    (65, "828C1228", "CloseTiledTargets", {
        "828C1368": "Tile(base, ctx)", "828C1408": "Tile(base, ctx)",
        "828C1454": "CloseTileBatch(ctx, base)"}),
    (65, "828C15C8", "Present", {
        "828C1894": "Swap(base, ctx, true)", "828C192C": "Swap(base, ctx, false)"}),
    (66, "828DAD60", "RenderTargetMip", {
        "828DB068": "TargetMip(base, ctx, true, true)", "828DB0A0": "TargetMip(base, ctx, true, false)",
        "828DB0F0": "TargetMip(base, ctx, false, true)", "828DB124": "TargetMip(base, ctx, false, false)"}),
    (66, "828DB160", "RenderTargetBlit", {"828DB318": "Blit(base, ctx)"}),
]
output = []
for unit, symbol, name, sites in passes:
    src = (args.generated / f"gta4_recomp.{unit}.cpp").read_text()
    header = f"DEFINE_REX_FUNC(sub_{symbol}) {{"
    start = src.index(header)
    body = src[start:src.index("\n}\n", start) + 2]
    body = body.replace(header, f"void {name}(PPCContext& ctx, uint8_t* base) {{", 1)
    pattern = r"(ctx\.lr = 0x([0-9A-F]+);\n\s*)(sub_82A3(?:CC68|EDA8))\(ctx, base\);"
    found = {m[1] for m in re.findall(pattern, body)}
    if found != sites.keys():
        raise ValueError(f"{name} attachment calls changed: {found}")
    body = re.sub(pattern, lambda m: m[1] + sites[m[2]] + ";", body)
    if name == "MipChain":
        # Both passes apply the same technique but select distinct material
        # passes. Capture the actual applied effect and technique before either
        # setter or virtual callback can change the global effect pointer.
        body = body.replace("REX_FUNC_PROLOGUE();", "REX_FUNC_PROLOGUE();\n\tscene::MaterialDispatch material{};")
        begin = "sub_828C6568(ctx, base);"
        select = "sub_828C64C8(ctx, base);"
        finish = "sub_828CD4B0(ctx, base);"
        if any(body.count(call) != 2 for call in (begin, select, finish)):
            raise ValueError("mip material selection changed")
        body = body.replace(begin, "material = {ctx.r3.u32, ctx.r26.u32, ctx.r6.u32, 0, scene::PassSource::kPostProcess};\n\t" + begin)
        body = body.replace(select, "material.pass = ctx.r4.u32;\n\t" + select)
        body = body.replace(finish, "EndImmediate(ctx, base, &material);")
    output.append(body)
args.output.write_text("\n\n".join(output) + "\n")
