// Evaluated material binding on the serialized title execution owner.
// Source: generated .65 sub_828C8F38, sub_828C8DB0 and sub_828C8E80.
// These host loops replace generated state/parameter traversal, not the
// side-effecting setters. Each setter still publishes its exact effective state
// for scene capture, cached-list replay and CPU-visible device bookkeeping.
namespace scene_materials {
struct BindingCounters {
  std::atomic<uint64_t> passes{0}, vertex_stages{0}, pixel_stages{0};
  std::atomic<uint64_t> state_pairs{0}, parameters{0}, fallback{0};
};
BindingCounters binding_counters;

bool BindingEligible(uint8_t* base, const PPCContext& ctx, size_t header_size) {
  return rex::graphics::gta4_native::scene::UsesSceneBackend() && ctx.r1.u32 >= 144 &&
      scene_host::Readable(base, ctx.r3.u32, header_size);
}

void ApplyPassBody(PPCContext& ctx, uint8_t* base) {
  const uint64_t pass = ctx.r3.u64, vertex_table = ctx.r4.u64, pixel_table = ctx.r5.u64;
  const uint64_t values = ctx.r6.u64, definitions = ctx.r7.u64;
  GuestFrame frame(ctx, base, 144, 0x828C8F40, __savegprlr_25, __restgprlr_25);
  binding_counters.passes.fetch_add(1, std::memory_order_relaxed);
  const uint32_t count = REX_LOAD_U16(uint32_t(pass) + 28);
  // Nested generated setters save these nonvolatile working registers in their
  // own guest frames. Preserve those save-area bytes as well as the outer ABI.
  ctx.r31.u64=pass; ctx.r26.u64=vertex_table; ctx.r25.u64=pixel_table;
  ctx.r28.u64=values; ctx.r27.u64=definitions; ctx.r30.u64=count;
  if(count) ctx.r29.u64=0;
  for (uint32_t i = 0; i < count; ++i) {
    // A setter may replace the list. Keep the selected count, but reread its
    // pointer at the same point as retail before every state pair.
    const uint32_t pair = LoadU32(base, uint32_t(pass) + 24) + i * 8;
    ctx.r4.u64 = LoadU32(base, pair + 4);
    ctx.r3.u64 = LoadU32(base, pair);
    ctx.lr = 0x828C8F7C; sub_828E02E8(ctx, base);
    --ctx.r30.s64; ctx.r29.s64+=8;
  }
  binding_counters.state_pairs.fetch_add(count, std::memory_order_relaxed);
  uint32_t shader = LoadU32(base, uint32_t(pass));
  ctx.r6.u64 = definitions; ctx.r5.u64 = values; ctx.r3.u64 = pass;
  ctx.r4.u64 = uint64_t(LoadU32(base, uint32_t(vertex_table))) + uint32_t(shader * 12);
  ctx.lr = 0x828C8FB4; sub_828C8DB0(ctx, base);
  // Vertex evaluation can modify the pixel selection/table. It must be read
  // after vertex evaluation, not compiled into a stale immutable pass plan.
  shader = LoadU32(base, uint32_t(pass) + 12);
  ctx.r3.u64 = pass + 12; ctx.r6.u64 = definitions; ctx.r5.u64 = values;
  ctx.r4.u64 = uint64_t(LoadU32(base, uint32_t(pixel_table))) + uint32_t(shader * 12);
  ctx.lr = 0x828C8FDC; sub_828C8E80(ctx, base);
}

template <bool pixel> void BindStageBody(PPCContext& ctx, uint8_t* base) {
  const uint64_t stage = ctx.r3.u64, shader = ctx.r4.u64;
  const uint64_t values = ctx.r5.u64, definitions = ctx.r6.u64;
  GuestFrame frame(ctx, base, 144, pixel ? 0x828C8E88 : 0x828C8DB8,
      __savegprlr_26, __restgprlr_26);
  uint32_t count = 0;
  ctx.r31.u64=values; ctx.r27.u64=definitions;
  if constexpr(pixel) { ctx.r26.u64=stage; ctx.r30.u64=shader; }
  else { ctx.r28.u64=stage; ctx.r29.u64=shader; }
  // Retail snapshots the pixel count before shader selection, but the vertex
  // count after it. Preserve this observable distinction.
  if constexpr (pixel) { count = REX_LOAD_U16(uint32_t(stage) + 8); ctx.r29.u64=count; }
  ctx.r3.u64 = shader;
  if constexpr (pixel) {
    ctx.lr = 0x828C8EA8; sub_828DFF28(ctx, base);
    binding_counters.pixel_stages.fetch_add(1, std::memory_order_relaxed);
  } else {
    ctx.lr = 0x828C8DD4; sub_828DFF00(ctx, base);
    count = REX_LOAD_U16(uint32_t(stage) + 8);
    binding_counters.vertex_stages.fetch_add(1, std::memory_order_relaxed);
  }
  if(count) {
    if constexpr(pixel) ctx.r28.u64=0;
    else { ctx.r30.u64=0; ctx.r26.u64=count; }
  }
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t pair = LoadU32(base, uint32_t(stage) + 4) + i * 2;
    const uint32_t overrides = LoadU32(base, uint32_t(values) + 16);
    uint32_t parameter = LoadU8(base, pair);
    const uint32_t override_count = LoadU8(base, overrides + parameter);
    ctx.r3.u64 = shader;
    if constexpr (pixel) {
      ctx.r4.u64 = LoadU8(base, pair + 1); ctx.r6.u64 = override_count;
    }
    if (!override_count) {
      if constexpr (!pixel) ctx.r4.u64 = LoadU8(base, pair + 1);
      const uint32_t definition = LoadU32(base, uint32_t(definitions)) + parameter * 48;
      const uint32_t source = LoadU32(base, uint32_t(values));
      ctx.r5.u64 = LoadU32(base, source + parameter * 4);
      ctx.r6.u64 = LoadU8(base, definition + 2) >> 1;
      ctx.r7.u64 = LoadU32(base, definition + 24);
      if constexpr (pixel) { ctx.lr = 0x828C8F08; sub_828E02B0(ctx, base); }
      else { ctx.lr = 0x828C8E3C; sub_828E01B8(ctx, base); }
    } else {
      if constexpr (!pixel) {
        pair = LoadU32(base, uint32_t(stage) + 4) + i * 2;
        parameter = LoadU8(base, pair);
        ctx.r4.u64 = LoadU8(base, pair + 1);
        ctx.r6.u64 = LoadU8(base, overrides + parameter);
      }
      ctx.r5.u64 = LoadU32(base, LoadU32(base, uint32_t(values)) + parameter * 4);
      if constexpr (pixel) { ctx.lr = 0x828C8F1C; sub_828E0360(ctx, base); }
      else { ctx.lr = 0x828C8E64; sub_828E0348(ctx, base); }
    }
    if constexpr(pixel) { --ctx.r29.s64; ctx.r28.s64+=2; }
    else { --ctx.r26.s64; ctx.r30.s64+=2; }
  }
  binding_counters.parameters.fetch_add(count, std::memory_order_relaxed);
}

void ApplyPass(PPCContext& ctx, uint8_t* base) {
  if (!BindingEligible(base, ctx, 32)) {
    binding_counters.fallback.fetch_add(1, std::memory_order_relaxed);
    __imp__sub_828C8F38(ctx, base); return;
  }
  ApplyPassBody(ctx, base);
  const auto passes = binding_counters.passes.load(std::memory_order_relaxed);
  if (passes <= 4 || passes % 4096 == 0)
    REXLOG_INFO("gta4-scene-material: native-passes={} vertex-stages={} pixel-stages={} state-pairs={} parameters={}",
        passes, binding_counters.vertex_stages.load(std::memory_order_relaxed),
        binding_counters.pixel_stages.load(std::memory_order_relaxed),
        binding_counters.state_pairs.load(std::memory_order_relaxed),
        binding_counters.parameters.load(std::memory_order_relaxed));
}
void BindVertex(PPCContext& ctx, uint8_t* base) {
  if (!BindingEligible(base, ctx, 12)) {
    binding_counters.fallback.fetch_add(1, std::memory_order_relaxed);
    __imp__sub_828C8DB0(ctx, base); return;
  }
  BindStageBody<false>(ctx, base);
}
void BindPixel(PPCContext& ctx, uint8_t* base) {
  if (!BindingEligible(base, ctx, 12)) {
    binding_counters.fallback.fetch_add(1, std::memory_order_relaxed);
    __imp__sub_828C8E80(ctx, base); return;
  }
  BindStageBody<true>(ctx, base);
}
}  // namespace scene_materials

namespace scene_materials {
// grcTexture owner, per-stage overrides and the material's default sampler.
// An owner can replace the device or the setter table from its virtual accessor.
void BindTextureOwner(PPCContext& ctx, uint8_t* base) {
  GuestFrame frame(ctx, base, 208, 0x828E0050, __savegprlr_27, __restgprlr_27);
  constexpr uint32_t device_slot = 0x831C22A4, defaults = 0x82B0D24C;
  constexpr uint32_t sampler_slots = 0x82B0D8C0, applied = 0x831C5890;
  ctx.r29.u64 = ctx.r3.u64; ctx.r30.u64 = ctx.r5.u64; ctx.r28.u64 = ctx.r6.u64;
  const bool has_owner = ctx.r4.u32 != 0;
  const uint32_t device = LoadU32(base, device_slot);
  if (has_owner) {
    ctx.r27.s64 = int32_t(0x831C0000u); ctx.r31.u64 = device;
    ctx.r3.u64 = ctx.r4.u64;
    ctx.r11.u64 = LoadU32(base, LoadU32(base, ctx.r3.u32) + 60);
    ctx.ctr.u64 = ctx.r11.u64; ctx.lr = 0x828E00B4;
    REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
  }
  const auto shift = uint32_t(ctx.r29.u32 + 32) & 127;
  ctx.r6.u64 = shift < 64 ? (uint64_t{1} << 63) >> shift : 0;
  ctx.r5.u64 = has_owner ? ctx.r3.u64 : 0;
  ctx.r3.u64 = device; ctx.r4.u64 = ctx.r29.u64;
  ctx.lr = has_owner ? 0x828E00D8 : 0x828E0090;
  sub_82A44B78(ctx, base);
  if (!has_owner) return;

  const uint32_t values = ctx.r1.u32 + 96;
  for (uint32_t i = 0; i < 13; ++i)
    REX_STORE_U32(values + i * 4, LoadU32(base, defaults + i * 4));
  for (int32_t i = 0; i < ctx.r30.s32; ++i) {
    const uint32_t pair = ctx.r28.u32 + uint32_t(i) * 8;
    REX_STORE_U32(values + LoadU32(base, pair) * 4, LoadU32(base, pair + 4));
  }
  ctx.r31.u64 = 0;
  ctx.r30.s64 = int32_t(applied) + int64_t(ctx.r29.s32) * 52;
  ctx.r28.s64 = int32_t(sampler_slots);
  // RAGE initializes thirteen cache words but dispatches only twelve.
  for (; ctx.r31.u32 < 48; ctx.r31.u64 += 4, ctx.r30.u64 += 4) {
    ctx.r5.u64 = LoadU32(base, values + ctx.r31.u32);
    if (LoadU32(base, ctx.r30.u32) == ctx.r5.u32) continue;
    ctx.r3.u64 = LoadU32(base, device_slot); ctx.r4.u64 = ctx.r29.u64;
    const uint32_t selector = LoadU32(base, sampler_slots + ctx.r31.u32);
    REX_STORE_U32(ctx.r30.u32, ctx.r5.u32);
    REX_STORE_U32(ctx.r1.u32 + 80, ctx.r3.u32);
    ctx.r11.u64 = LoadU32(base, ctx.r3.u32 + selector + 468);
    ctx.ctr.u64 = ctx.r11.u64; ctx.lr = 0x828E0188;
    REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
  }
}
} // namespace scene_materials
