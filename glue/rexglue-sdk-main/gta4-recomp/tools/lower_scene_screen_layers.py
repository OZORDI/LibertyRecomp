"""Compile complete RAGE loading/HUD material dispatchers with a native quad sink."""
from pathlib import Path
import argparse
import re

parser = argparse.ArgumentParser()
parser.add_argument("--generated", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()
functions = []
for unit, symbol, name in [(0, "82143C88", "Loading"), (10, "8227F2E8", "TexturedHud"),
                           (10, "8227F458", "SolidHud")]:
    source = (args.generated / f"gta4_recomp.{unit}.cpp").read_text()
    header = f"DEFINE_REX_FUNC(sub_{symbol}) {{"
    start = source.index(header)
    body = source[start:source.index("\n}\n", start) + 2]
    begin = "sub_828C21D0(ctx, base);"
    end = "sub_828C2300(ctx, base);"
    corner = "sub_828C2290(ctx, base);"
    if body.count(begin) != 1 or body.count(end) != 1:
        raise ValueError(f"{name} no longer has one immediate strip")
    strip = body[body.index(begin) + len(begin):body.index(end)]
    # These strips are entirely private between begin and commit. Refuse a
    # changed writer before allowing another callback to see host-only vertices.
    if re.findall(r"\b\w+\(ctx, base\);", strip) != [corner] * 4 or re.search(r"\bgoto\b|REX_CALL_INDIRECT_FUNC", strip):
        raise ValueError(f"{name} strip callback or control flow changed")
    for i in range(4):
        body = body.replace(corner, f"quad.Vertex({i}, ctx);", 1)
    body = body.replace(header, f"void {name}(Quad<>& quad, PPCContext& ctx, uint8_t* base) {{")
    body = body.replace(begin, "quad.Begin(ctx, base);").replace(end, "quad.Publish(ctx, base);")
    if name != "Loading":
        apply = "sub_828C6568(ctx, base);"
        select = "sub_828C64C8(ctx, base);"
        if body.count(apply) != 1 or body.count(select) != 1:
            raise ValueError(f"{name} material dispatcher changed")
        body = body.replace(apply, "quad.material.effect_owner = ctx.r3.u32;\n\tquad.material.technique = ctx.r6.u32;\n\t" + apply)
        body = body.replace(select, "quad.material.pass = ctx.r4.u32;\n\t" + select)
    functions.append(body)
args.output.write_text("\n\n".join(functions) + "\n")
