// Each writer runs inside the RAGE pass that selected the target, before the
// title can change the target view or reuse its per-mip or per-tile scratch.
namespace scene_target_outputs {
void Write(uint8_t* base, PPCContext& ctx, uint32_t flags, uint32_t texture, uint32_t wrapper,
           uint32_t level, uint32_t rectangle, uint32_t origin, uint32_t color, uint32_t stencil) {
  if (VerifyScenePasses() &&
      (flags != ctx.r4.u32 || rectangle != ctx.r5.u32 || texture != ctx.r6.u32 ||
       origin != ctx.r7.u32 || level != ctx.r8.u32 || ctx.r9.u32 || color != ctx.r10.u32 ||
       stencil != LoadU32(base, ctx.r1.u32 + 92) || LoadU32(base, ctx.r1.u32 + 100))) {
    REXLOG_ERROR("gta4-scene-attachment: RAGE resolve argument mismatch at {:08X}", uint32_t(ctx.lr));
  }
  ResolveRectangle extent{};
  ResolvePoint point{};
  std::array<uint32_t,4> rgba{};
  if (rectangle) extent = LoadResolveRectangle(base, rectangle);
  if (origin) point = LoadResolvePoint(base, origin);
  if (color) {
    for (size_t i = 0; i < rgba.size(); ++i) rgba[i] = LoadU32(base, color + i * sizeof(uint32_t));
  }
  SubmitNativeResolve(AttachmentSource::kRagePass, base, ctx.r3.u32, flags, rectangle ? &extent : nullptr,
      texture, origin ? &point : nullptr, level, 0, color ? rgba.data() : nullptr, ctx.f1.f64,
      stencil, 0, 1, uint32_t(ctx.lr), wrapper);
}

void Atlas(uint8_t* base, PPCContext& ctx, uint32_t flags) {
  const auto stack = ctx.r1.u32;
  Write(base, ctx, flags, ctx.r26.u32, ctx.r30.u32, 0, stack + 144, stack + 112, stack + 128, 0);
}
void Mip(uint8_t* base, PPCContext& ctx, uint32_t flags) {
  const auto stack = ctx.r1.u32;
  Write(base, ctx, flags, ctx.r19.u32, ctx.r26.u32, ctx.r31.u32, stack + 160,
        stack + 128, stack + 144, 0);
}
void Tile(uint8_t* base, PPCContext& ctx) {
  const auto stack = ctx.r1.u32;
  Write(base, ctx, ctx.r4.u32, ctx.r6.u32, 0, 0, ctx.r30.u32, stack + 120,
        stack + 160, LoadU32(base, stack + 92));
}
void Swap(uint8_t* base, PPCContext& ctx, bool faded) {
  const auto stack = ctx.r1.u32;
  Write(base, ctx, ctx.r4.u32, ctx.r6.u32, 0, 0, 0, 0, faded ? stack + 144 : 0,
        faded ? LoadU32(base, ctx.r27.u32 + 12) : 0);
}
void TargetMip(uint8_t* base, PPCContext& ctx, bool color_target, bool clear) {
  const auto stack = ctx.r1.u32;
  Write(base, ctx, ctx.r4.u32, ctx.r6.u32, ctx.r31.u32, ctx.r30.u32,
        color_target ? stack + 176 : 0, color_target ? stack + 120 : 0,
        color_target && clear ? stack + 192 : 0, clear ? LoadU32(base, ctx.r27.u32 + 12) : 0);
}
void Blit(uint8_t* base, PPCContext& ctx) {
  const auto stack = ctx.r1.u32;
  Write(base, ctx, ctx.r4.u32, ctx.r6.u32, ctx.r31.u32, 0, stack + 176, ctx.r28.u32,
        stack + 160, LoadU32(base, ctx.r30.u32 + 12));
}

#include "gta4_scene_target_passes.inc"
}  // namespace scene_target_outputs
