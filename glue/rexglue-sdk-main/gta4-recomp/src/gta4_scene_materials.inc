#include "gta4_scene_guest_frame.h"
// Native multipass material evaluation for the executed scene. Technique
// resolution and each mutable pass application remain authoritative title
// calculations. Source: generated .65 sub_828C6620/sub_828C66E8.
namespace scene_materials {
constexpr uint32_t kCleanupEnabled = 0x831C3DD9;
constexpr uint32_t kActivePass = 0x831C3DDC;
constexpr uint32_t kActiveTechnique = 0x831C3DE0;
struct Counters {
  std::atomic<uint64_t> rigid_evaluations{0}, posed_evaluations{0}, passes{0};
  std::atomic<uint64_t> cleanup_calls{0}, fallback_rigid{0}, fallback_posed{0};
};
Counters counters;


template <bool posed> void EvaluateBody(PPCContext& ctx, uint8_t* base) {
  const uint32_t material = ctx.r3.u32, model = ctx.r4.u32, geometry = ctx.r5.u32;
  const uint32_t pose = ctx.r6.u32, cleanup = posed ? ctx.r8.u32 : ctx.r7.u32;
  GuestFrame frame(ctx, base, posed ? 176 : 160, posed ? 0x828C66F0 : 0x828C6628,
                   posed ? __savegprlr_22 : __savegprlr_23,
                   posed ? __restgprlr_22 : __restgprlr_23);
  if constexpr (posed) ++counters.posed_evaluations;
  else ++counters.rigid_evaluations;
  ctx.r4.u64 = posed ? 1 : 0; ctx.r5.u64 = cleanup; ctx.r6.u64 = 0;
  ctx.lr = posed ? 0x828C6714 : 0x828C6648;
  sub_828C6568(ctx, base);
  const int32_t pass_count = ctx.r3.s32;
  for (int32_t pass = 0; pass < pass_count; ++pass) {
    // Both pointers are mutable across geometry and cached replay. The count
    // is fixed by selection, while these resources are reread on each pass.
    const uint32_t technique = LoadU32(base, kActiveTechnique);
    const uint32_t resources = LoadU32(base, material + 24);
    ctx.r3.u64 = LoadU32(base, technique + 8) + uint32_t(pass) * 32;
    ctx.r4.u64 = resources + 16; ctx.r5.u64 = resources + 24;
    ctx.r6.u64 = material + 20; ctx.r7.u64 = resources + 8;
    REX_STORE_U32(kActivePass, ctx.r3.u32);
    ++counters.passes;
    gta4::scene_producer::SelectedMaterialScope selected(ctx.r3.u32);
    const level1::PassScope level1_pass(base, !posed, material, technique, uint32_t(pass));
    ctx.lr = posed ? 0x828C675C : 0x828C6690;
    {
      const level1::StageTimer timed(level1::timing.apply_ns, level1::timing.applies);
      sub_828C8F38(ctx, base);
    }
    ctx.r3.u64 = model; ctx.r4.u64 = geometry;
    {
      const level1::StageTimer timed(level1::timing.geometry_ns, level1::timing.geometries);
      if constexpr (posed) {
        ctx.r5.u64 = pose; ctx.lr = 0x828C676C;
        sub_828C4310(ctx, base);
      } else {
        ctx.lr = 0x828C669C;
        sub_828C42F0(ctx, base);
      }
    }
    if (LoadU8(base, kCleanupEnabled)) {
      // Geometry may replace the active pass and cleanup mode. Consume the
      // resulting state, not the pass originally selected above.
      ctx.r3.u64 = LoadU32(base, kActivePass);
      ctx.lr = posed ? 0x828C6780 : 0x828C66B0;
      ++counters.cleanup_calls;
      sub_827BAEE0(ctx, base);
    }
    REX_STORE_U32(kActivePass, 0);
  }
  // A missing/empty technique clears only this global in the retail path.
  // In particular it does not clear a previously active pass on that route.
  REX_STORE_U32(kActiveTechnique, 0);
}

bool Eligible(uint8_t* base, const PPCContext& ctx, uint32_t stack_size) {
  return rex::graphics::gta4_native::scene::UsesSceneBackend() && ctx.r1.u32 >= stack_size &&
      scene_host::Readable(base, ctx.r3.u32, 68);
}
void Rigid(PPCContext& ctx, uint8_t* base) {
  if (!Eligible(base, ctx, 160)) {
    ++counters.fallback_rigid; __imp__sub_828C6620(ctx, base); return;
  }
  EvaluateBody<false>(ctx, base);
}
void Posed(PPCContext& ctx, uint8_t* base) {
  if (!Eligible(base, ctx, 176)) {
    ++counters.fallback_posed; __imp__sub_828C66E8(ctx, base); return;
  }
  EvaluateBody<true>(ctx, base);
}
}  // namespace scene_materials
