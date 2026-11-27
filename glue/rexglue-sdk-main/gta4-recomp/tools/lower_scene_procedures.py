"""Bind RAGE material passes and executed scene commands to their native geometry sinks."""
import argparse
import re
from pathlib import Path

parser = argparse.ArgumentParser()
parser.add_argument("--generated", type=Path, required=True)
parser.add_argument("--output", type=Path, required=True)
args = parser.parse_args()

# Unit, entry, number of straight-line private vertices (zero for retail
# split/nested batches), material dispatcher or independent render phase.
# Pure geometry helpers inherit the currently executing RAGE DC.
procedures = [
    (4, "821BD0A0", 0, True), (6, "822072D0", 0, True),
    (10, "82272428", 0, True), (10, "822728E0", 0, True),
    (10, "8227E948", 4, False), (10, "8227EA50", 4, False), (10, "8227EB58", 4, False),
    (11, "822906F0", 4, True), (12, "822AC680", 4, False),
    (17, "823339E0", 0, False), (17, "82334C98", 8, False),
    (19, "82369F08", 4, True), (32, "824F56F8", 0, True),
    (32, "824F7328", 0, True), (32, "824F76C8", 0, True),
    (56, "827BF3C0", 0, True), (56, "827C0C08", 6, True),
    (57, "827D27D0", 6, True), (65, "828CF020", 0, True),
    (0, "82150E08", 0, False),
    (0, "82152938", 0, False),
    (0, "82154DE0", 0, False),
    (2, "8218DB88", 0, False),
    (2, "8218DF48", 0, False),
    (4, "821BD138", 0, True),
    (4, "821BD238", 0, True),
    (4, "821C4148", 0, False),
    (4, "821CB218", 0, False),
    (4, "821CE978", 0, False),
    (5, "821E6AB8", 0, False),
    (9, "8224D1E0", 0, False),
    (9, "8224D770", 0, False),
    (9, "82254A78", 0, False),
    (9, "82263E68", 0, False),
    (10, "82276518", 0, False),
    (11, "8228BCF8", 0, False),
    (11, "82291FA8", 0, False),
    (12, "822AEF88", 0, False),
    (13, "822BCF20", 0, True),
    (13, "822BD7F0", 0, True),
    (13, "822BD978", 0, True),
    (17, "82333068", 0, False),
    (17, "82336048", 0, False),
    (17, "8233A7C0", 0, False),
    (17, "8234A600", 0, True),
    (18, "8235DA70", 0, False),
    (19, "82369BE8", 0, False),
    (20, "8238DDA8", 0, False),
    (20, "823935D0", 0, False),
    (57, "827D55F0", 0, True),
    (57, "827E6918", 0, False),
    (57, "827E7068", 0, False),
    (57, "827E7DB0", 0, False),
]
output = ['namespace scene_procedures {\nthread_local bool active_grid = false;\ntemplate <uint32_t Entry> void Execute(PPCContext&, uint8_t*);']
for unit, symbol, vertices, independent in procedures:
    src = (args.generated / f"gta4_recomp.{unit}.cpp").read_text()
    header = f"DEFINE_REX_FUNC(sub_{symbol}) {{"
    start = src.index(header)
    body = src[start:src.index("\n}\n", start) + 2]
    gate = "UsesSceneInlineWriter() && !g_fire_context.occurrence"
    if not independent:
        gate += (" && (scene::executing_command.occurrence || active_grid)"
                 if symbol in ("827E6918", "827E7068", "827E7DB0") else " && (scene::executing_command.occurrence || InheritedMaterial(base))")
    if vertices:
        gate += " && !g_pending_draw_primitive_up.vertex_data"
    body = body.replace(header, f"template <> void Execute<0x{symbol}>(PPCContext& ctx, uint8_t* base) {{\n"
                                f"  if (!({gate})) return __imp__sub_{symbol}(ctx, base);")
    begin = "sub_828C21D0(ctx, base);"
    vertex = "sub_828C2290(ctx, base);"
    commit = "sub_828C2300(ctx, base);"
    if vertices:
        if body.count(begin) != 1 or body.count(commit) != 1:
            raise ValueError(f"{symbol}: private strip lifetime changed")
        strip = body[body.index(begin) + len(begin):body.index(commit)]
        if re.findall(r"\b\w+\(ctx, base\);", strip) != [vertex] * vertices or re.search(r"\bgoto\b|REX_CALL_INDIRECT_FUNC", strip):
            raise ValueError(f"{symbol}: private strip no longer contains exactly {vertices} corners")
        # The allocation count is passed in r4. Capture its last title write
        # before the verified private interval and reject a changed extent.
        assignments = re.findall(r"ctx\.r4\.[us]64 = (.*?);", body[:body.index(begin)])
        if not assignments or assignments[-1] != str(vertices):
            raise ValueError(f"{symbol}: declared vertex count changed")
        decl = f"scene_screen::Quad<{vertices}> quad{{}};\n  auto& material = quad.material;"
        body = body.replace(begin, "quad.Begin(ctx, base);")
        for i in range(vertices):
            body = body.replace(vertex, f"quad.Vertex({i}, ctx);", 1)
        body = body.replace(commit, "quad.Publish(ctx, base);")
    else:
        decl = "scene::MaterialDispatch material{};"
        sinks = {commit: "EndImmediate(ctx, base, &material);",
                 "sub_828CD4B0(ctx, base);": "EndImmediate(ctx, base, &material);",
                 "sub_827EFE38(ctx, base);": "if (!CommitRageInline(ctx, base, &material)) sub_827EFE38(ctx, base);",
                 "sub_828BF270(ctx, base);": "if (!CommitRageInline(ctx, base, &material)) sub_828BF270(ctx, base);"}
        if not any(call in body for call in sinks):
            raise ValueError(f"{symbol}: lost its geometry submission")
        for call, sink in sinks.items():
            body = body.replace(call, sink)
    if not independent:
        decl += "\n  if (const auto* bound = InheritedMaterial(base)) material = *bound;"
    body = body.replace("REX_FUNC_PROLOGUE();", f"REX_FUNC_PROLOGUE();\n  {decl}\n"
                        f"  material.kind = scene::PassSource::kProcedure;\n  material.procedure = 0x{symbol};")
    apply = "sub_828C6568(ctx, base);"
    select = "sub_828C64C8(ctx, base);"
    body = body.replace(apply, "material.effect_owner = ctx.r3.u32;\n\tmaterial.technique = ctx.r6.u32;\n\t" + apply)
    body = body.replace(select, "material.pass = ctx.r4.u32;\n\t" + select)
    output.append(body)
# The parent owns the complete grid scene pass, including the virtual
# visibility test and its material setup. Nested callbacks keep their owner.
unit = (args.generated / "gta4_recomp.57.cpp").read_text()
header = "DEFINE_REX_FUNC(sub_827EBDB8) {"
start = unit.index(header)
parent = unit[start:unit.index("\n}\n", start) + 2]
parent = parent.replace(header, "void GridPass(PPCContext& ctx, uint8_t* base) {\n"
    "  struct Scope { bool previous = active_grid; ~Scope() { active_grid = previous; } } scope;\n"
    "  active_grid = true;")
for child in ("827E6918", "827E7068", "827E7DB0"):
    call = f"sub_{child}(ctx, base);"
    if parent.count(call) != 1:
        raise ValueError(f"grid dispatch changed for {child}")
    parent = parent.replace(call, f"Execute<0x{child}>(ctx, base);")
output.append(parent + "\n}  // namespace scene_procedures")
output.append('extern "C" void sub_827EBDB8(PPCContext& ctx, uint8_t* base) {\n'
              '  if (UsesSceneInlineWriter()) scene_procedures::GridPass(ctx, base);\n'
              '  else __imp__sub_827EBDB8(ctx, base);\n}')
# These entries already have title-specific instrumentation or aspect handling.
wrapped = {"8227E948", "8227EA50", "82369F08", "821BD0A0", "822072D0", "824F7328",
           "821BD138", "821BD238", "8224D1E0", "8234A600"}
for _, symbol, _, _ in procedures:
    if symbol not in wrapped:
        output.append(f'extern "C" void sub_{symbol}(PPCContext& ctx, uint8_t* base) {{\n'
                      f'  scene_procedures::Execute<0x{symbol}>(ctx, base);\n}}')
args.output.write_text("\n\n".join(output) + "\n")
