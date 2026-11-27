// Native traversal of the executed rigid drawable/model relationship. This
// replaces the generated PPC loops, while preserving the title's world update,
// visibility calculation, custom collector, material evaluation and cleanup.
// Source: generated .66 sub_828D41A8 and .65 sub_828C4338, corroborated with
// liberty-decomp metadata. No guest draw/state stream is cached by this layer.
namespace scene_models {
constexpr uint32_t kViewState = 0x831C2200;
constexpr uint32_t kCustomCollector = 0x831C2F0C;
constexpr uint32_t kBoundsEnabled = 0x831C2F52;
constexpr uint32_t kMaterialOverride = 0x831C2F54;

struct Counters {
  std::atomic<uint64_t> drawables{0}, models{0}, material_evaluations{0};
  std::atomic<uint64_t> posed_drawables{0}, posed_models{0};
  std::atomic<uint64_t> bound_tests{0}, custom_collections{0};
  std::atomic<uint64_t> fallback_drawables{0}, fallback_models{0};
  std::atomic<uint64_t> fallback_posed_drawables{0}, fallback_posed_models{0};
};
Counters counters;

// Retain the exact guest stack depth and save/restore contract. Callees still
// receive the original guest return addresses, preserving caller-sensitive
// hooks and the locations of their transient matrices/palettes.
class GuestFrame {
 public:
  GuestFrame(PPCContext& ctx, uint8_t* base, uint32_t size, uint32_t prologue_return,
             PPCFunc* save, PPCFunc* restore)
      : ctx_(ctx), base_(base), stack_(ctx.r1.u64), restore_(restore) {
    ctx.r12.u64 = ctx.lr;
    ctx.lr = prologue_return;
    save(ctx, base);
    const uint32_t next = ctx.r1.u32 - size;
    REX_STORE_U32(next, ctx.r1.u32);
    ctx.r1.u32 = next;
  }
  ~GuestFrame() { ctx_.r1.u64 = stack_; restore_(ctx_, base_); }
  GuestFrame(const GuestFrame&) = delete;
  GuestFrame& operator=(const GuestFrame&) = delete;
 private:
  PPCContext& ctx_;
  uint8_t* base_;
  uint64_t stack_;
  PPCFunc* restore_;
};

void RigidDrawableBody(PPCContext& ctx, uint8_t* base) {
  const uint32_t drawable = ctx.r3.u32, materials = ctx.r4.u32, world = ctx.r5.u32;
  const uint32_t bucket = ctx.r6.u32, lod = ctx.r7.u32, visibility = ctx.r8.u32;
  const uint32_t list = LoadU32(base, drawable + (lod + 12) * sizeof(uint32_t));
  GuestFrame frame(ctx, base, 160, 0x828D41B0, __savegprlr_24, __restgprlr_24);
  ++counters.drawables;
  ctx.r3.u64 = LoadU32(base, kViewState);
  ctx.r4.u64 = world;
  ctx.lr = 0x828D41E4;
  sub_828BD250(ctx, base);
  // The count and table are reread where the generated loop rereads them.
  // A custom material collector may update title state during a model call.
  for (uint32_t index = 0; index < LoadU16(base, list + 4); ++index) {
    const uint32_t model = LoadU32(base, LoadU32(base, list) + index * sizeof(uint32_t));
    ctx.r3.u64 = model;
    if (!model) continue;
    if (visibility) {
      const uint32_t mask_words = LoadU32(base, visibility);
      const uint32_t word = LoadU32(base, mask_words + (lod >> 5) * sizeof(uint32_t));
      if (!(word & (uint32_t{1} << (lod & 31)))) continue;
    }
    ctx.r4.u64 = materials;
    ctx.r5.u64 = bucket;
    ctx.r6.u64 = lod;
    ctx.lr = 0x828D4248;
    sub_828C4338(ctx, base);
  }
}

uint32_t TestBounds(PPCContext& ctx, uint8_t* base, uint32_t bounds, uint32_t return_address) {
  ++counters.bound_tests;
  ctx.r3.u64 = LoadU32(base, kViewState);
  ctx.r4.u64 = bounds;
  ctx.r5.u64 = 0;
  ctx.lr = return_address;
  sub_828BD478(ctx, base);
  return ctx.r3.u32;
}

void RigidModelBody(PPCContext& ctx, uint8_t* base) {
  const uint32_t model = ctx.r3.u32, material_owner = ctx.r4.u32;
  const uint32_t bucket = ctx.r5.u32, lod = ctx.r6.u32;
  GuestFrame frame(ctx, base, 208, 0x828C4340, __savegprlr_18, __restgprlr_18);
  ++counters.models;
  const uint32_t bounds = LoadU32(base, model + 12);
  const uint32_t collector = LoadU32(base, kCustomCollector);
  uint32_t bound_result = 2;
  if (bounds && LoadU8(base, kBoundsEnabled)) {
    bound_result = TestBounds(ctx, base, bounds, 0x828C4388);
    if (!bound_result) return;
    if (LoadU16(base, model + 26) == 1) bound_result = 2;
  }
  bool next_culled = false;
  if (bound_result != 2)
    next_culled = TestBounds(ctx, base, LoadU32(base, model + 12) + 16, 0x828C43C4) == 0;
  uint32_t override_material = LoadU32(base, kMaterialOverride);
  // The original fixes this bucket override once, even if a later evaluator
  // changes the global material pointer. Preserve that distinction.
  int32_t override_bucket = -1;
  if (override_material && !LoadU8(base, override_material + 11))
    override_bucket = LoadU8(base, override_material + 9);
  const auto material_at = [&](uint32_t index) {
    const uint32_t indices = LoadU32(base, model + 16);
    const uint32_t table = LoadU32(base, material_owner + 8);
    return LoadU32(base, table + uint32_t(LoadU16(base, indices + index * sizeof(uint16_t))) * sizeof(uint32_t));
  };
  for (uint32_t index = 0; index < LoadU16(base, model + 26); ++index) {
    const bool current_culled = next_culled;
    if (bound_result != 2) {
      if (index + 1 < LoadU16(base, model + 26)) {
        next_culled = TestBounds(ctx, base, LoadU32(base, model + 12) + 32 + index * 16,
                                0x828C4434) == 0;
        override_material = LoadU32(base, kMaterialOverride);
      }
      if (current_culled) continue;
    }
    const uint32_t material = override_material ? override_material : material_at(index);
    ctx.r3.u64 = material;
    const uint32_t effective_bucket = override_bucket < 0 ? LoadU8(base, material_at(index) + 9)
                                                        : uint32_t(override_bucket);
    if (effective_bucket != bucket) continue;
    if (collector) {
      ++counters.custom_collections;
      ctx.r3.u64 = collector; ctx.r4.u64 = material; ctx.r5.u64 = model;
      ctx.r6.u64 = index; ctx.r7.u64 = lod; ctx.lr = 0x828C44C0;
      sub_828E12D0(ctx, base);
    } else {
      bool keep_state = override_material != 0;
      if (!keep_state && index + 1 < LoadU16(base, model + 26))
        keep_state = LoadU16(base, material + 14) == LoadU16(base, material_at(index + 1) + 14) &&
                     !next_culled;
      const bool cleanup = index + 1 == LoadU16(base, model + 26) || !keep_state;
      ++counters.material_evaluations;
      ctx.r3.u64 = material; ctx.r4.u64 = model; ctx.r5.u64 = index;
      ctx.r6.u64 = lod; ctx.r7.u64 = cleanup; ctx.lr = 0x828C4554;
      sub_828C6620(ctx, base);
    }
    override_material = LoadU32(base, kMaterialOverride);
  }
}

// The posed model loop has a separate evaluator and no rigid bounds/collector
// route. Keep its pose argument, pass grouping and mutable override behavior.
void PosedModelBody(PPCContext& ctx, uint8_t* base) {
  const uint32_t model = ctx.r3.u32, material_owner = ctx.r4.u32, pose = ctx.r5.u32;
  const uint32_t bucket = ctx.r6.u32, lod = ctx.r7.u32;
  GuestFrame frame(ctx, base, 160, 0x828C4580, __savegprlr_23, __restgprlr_23);
  ++counters.posed_models;
  uint32_t override_material = LoadU32(base, kMaterialOverride);
  int32_t override_bucket = -1;
  if (override_material && !LoadU8(base, override_material + 11))
    override_bucket = LoadU8(base, override_material + 9);
  const auto material_at = [&](uint32_t index) {
    const uint32_t indices = LoadU32(base, model + 16);
    const uint32_t table = LoadU32(base, material_owner + 8);
    return LoadU32(base, table + uint32_t(LoadU16(base, indices + index * sizeof(uint16_t))) * sizeof(uint32_t));
  };
  for (uint32_t index = 0; index < LoadU16(base, model + 26); ++index) {
    const uint32_t material = override_material ? override_material : material_at(index);
    ctx.r3.u64 = material;
    const uint32_t effective_bucket = override_bucket < 0 ? LoadU8(base, material_at(index) + 9)
                                                        : uint32_t(override_bucket);
    if (effective_bucket != bucket) continue;
    bool keep_state = override_material != 0;
    if (!keep_state && index + 1 < LoadU16(base, model + 26))
      keep_state = LoadU16(base, material + 14) == LoadU16(base, material_at(index + 1) + 14);
    const bool cleanup = index + 1 == LoadU16(base, model + 26) || !keep_state;
    ++counters.material_evaluations;
    ctx.r3.u64 = material; ctx.r4.u64 = model; ctx.r5.u64 = index;
    ctx.r6.u64 = pose; ctx.r7.u64 = lod; ctx.r8.u64 = cleanup; ctx.lr = 0x828C46A4;
    sub_828C66E8(ctx, base);
    override_material = LoadU32(base, kMaterialOverride);
  }
}

simde__m128 LoadVector([[maybe_unused]] uint8_t* base, uint32_t address) {
  const auto bytes = simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(REX_RAW_ADDR(address & ~uint32_t{15})));
  return simde_mm_castsi128_ps(simde_mm_shuffle_epi8(bytes,
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(VectorMaskL))));
}
void StoreVector([[maybe_unused]] uint8_t* base, uint32_t address, simde__m128 value) {
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(REX_RAW_ADDR(address & ~uint32_t{15})),
      simde_mm_shuffle_epi8(simde_mm_castps_si128(value),
          simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(VectorMaskL))));
}
void ComposeBone(PPCContext& ctx, uint8_t* base, uint32_t bone, uint32_t world) {
  // Preserve the original VMX evaluation order and separate multiply/add
  // operations, including translation's addition before its final two terms.
  const simde__m128 x = LoadVector(base, world), y = LoadVector(base, world + 16);
  const simde__m128 z = LoadVector(base, world + 32), translation = LoadVector(base, world + 48);
  std::array<simde__m128, 4> rows;
  for (uint32_t row = 0; row < rows.size(); ++row) rows[row] = LoadVector(base, bone + row * 16);
  ctx.fpscr.enableFlushMode();
  for (uint32_t row = 0; row < rows.size(); ++row) {
    const auto a = simde_mm_shuffle_ps(rows[row], rows[row], 0xFF);
    const auto b = simde_mm_shuffle_ps(rows[row], rows[row], 0xAA);
    const auto c = simde_mm_shuffle_ps(rows[row], rows[row], 0x55);
    auto result = simde_mm_mul_ps(x, a);
    if (row == 3) result = simde_mm_add_ps(result, translation);
    result = simde_mm_add_ps(simde_mm_mul_ps(y, b), result);
    result = simde_mm_add_ps(simde_mm_mul_ps(z, c), result);
    StoreVector(base, bone + row * 16, result);
  }
}

// CDrawEntityDC resolves the resident drawable when the command executes. Its
// packed rotation is normalized in-place before the title's matrix conversion.
void DrawEntityBody(PPCContext& ctx, uint8_t* base) {
  const uint32_t command = ctx.r3.u32;
  const uint32_t stack = ctx.r1.u32;
  GuestFrame frame(ctx, base, 208, 0x821BB6E0, __savegprlr_29, __restgprlr_29);
  ctx.fpscr.disableFlushMode();
  REX_STORE_U64(stack - 40, ctx.f31.u64);
  struct RestoreF31 {
    PPCContext& ctx;
    uint8_t* base;
    uint32_t slot;
    ~RestoreF31() {ctx.fpscr.disableFlushMode();ctx.f31.u64 = REX_LOAD_U64(slot);}
  } restore{ctx, base, stack - 40};

  ctx.r30.u64 = ctx.r3.u64;
  const uint32_t model = REX_LOAD_U32(0x82B3A1A0u + LoadU16(base, command + 48) * 4);
  if (!model) return;
  const uint32_t primary = LoadU32(base, model + 8);
  const uint32_t secondary = primary ? 0 : LoadU32(base, model + 12);
  ctx.r29.u64 = primary ? LoadU32(base, primary + 180) : secondary ? LoadU32(base, secondary) : 0;
  const uint32_t fade = LoadU8(base, command + 50), variation = LoadU8(base, command + 51);
  REX_STORE_U64(ctx.r1.u32 + 80, fade);
  REX_STORE_U64(ctx.r1.u32 + 88, variation);
  const double scale = std::bit_cast<float>(LoadU32(base, 0x820BEF94));
  ctx.f1.f64 = float(fade * scale);
  ctx.f31.f64 = float(variation * scale);
  if (!ctx.r29.u32) return;

  ctx.r31.u64 = ctx.r30.u64 + 16;
  std::array<double, 4> rotation;
  for (size_t i = 0; i < rotation.size(); ++i)
    rotation[i] = std::bit_cast<float>(REX_LOAD_U32(ctx.r31.u32 + i * sizeof(float)));
  double square = float(rotation[1] * rotation[1]);
  for (auto i : {0, 2, 3}) square = float(std::fma(rotation[i], rotation[i], square));
  double inverse = float(1.0 / std::sqrt(square));
  const double half = std::bit_cast<double>(REX_LOAD_U64(0x820BED20));
  const double one = std::bit_cast<double>(REX_LOAD_U64(0x820BED18));
  for (unsigned step = 0; step < 2; ++step)
    inverse = std::fma(-std::fma(inverse * inverse, square, -one), inverse * half, inverse);
  inverse = float(-square >= 0 ? std::bit_cast<double>(REX_LOAD_U64(0x820BED10)) : inverse);
  for (size_t i = 0; i < rotation.size(); ++i)
    REX_STORE_U32(ctx.r31.u32 + i * sizeof(float), std::bit_cast<uint32_t>(float(rotation[i] * inverse)));

  ctx.lr = 0x821BB800; sub_8235CA58(ctx, base);
  ctx.f1.f64 = ctx.f31.f64;
  ctx.lr = 0x821BB808; sub_8235CAC8(ctx, base);
  ctx.r3.u64 = LoadU8(base, command + 52);
  ctx.lr = 0x821BB810; sub_8235CF60(ctx, base);
  ctx.r4.u64 = ctx.r31.u64; ctx.r3.u64 = ctx.r1.u32 + 96;
  ctx.lr = 0x821BB81C; sub_82860058(ctx, base);
  const uint32_t flags = LoadU8(base, command + 54);
  StoreVector(base, ctx.r1.u32 + 144, LoadVector(base, command + 32));
  bool extended = (flags & 3) != 0;
  if (!extended) {
    ctx.lr = 0x821BB840; sub_828C4078(ctx, base);
    extended = ctx.r3.u32 != 0;
  }
  const uint32_t category = LoadU8(base, command + 53);
  ctx.r3.u64 = ctx.r29.u64; ctx.r4.u64 = ctx.r1.u32 + 96;
  ctx.r5.u64 = extended ? 0 : category; ctx.r6.u64 = extended ? category : 0;
  ctx.r7.u64 = 0;
  ctx.ctr.u64 = REX_LOAD_U32(LoadU32(base, ctx.r29.u32) + (extended ? 44 : 32));
  ctx.lr = 0x821BB880;
  REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
  ctx.r3.u64 = 0;
  ctx.lr = 0x821BB888; sub_8235CF60(ctx, base);
}

void PrepareRootWorld(PPCContext& ctx, uint8_t* base, uint32_t root_world,
                      uint32_t world, uint32_t pose) {
  if (world) {
    for (uint32_t row = 0; row < 4; ++row)
      StoreVector(base, root_world + row * 16, LoadVector(base, world + row * 16));
  } else {
    // The retail code writes only xyz in the three basis rows. Their w words
    // retain their incoming stack bytes; the translation is the full pose row.
    ctx.fpscr.disableFlushMode();
    const uint32_t one = LoadU32(base, 0x82000D48), zero = LoadU32(base, 0x82000A34);
    for (uint32_t row = 0; row < 3; ++row)
      for (uint32_t column = 0; column < 3; ++column)
        REX_STORE_U32(root_world + row * 16 + column * sizeof(uint32_t), row == column ? one : zero);
    StoreVector(base, root_world + 48, LoadVector(base, pose + 16));
  }
}

// The filtered drawable path selects geometry directly under the enclosing
// pass material. Its model and geometry loops run in reverse retail order.
void FilteredDrawableBody(PPCContext& ctx, uint8_t* base) {
  const uint32_t drawable = ctx.r3.u32, world = ctx.r4.u32, pose = ctx.r5.u32;
  const uint32_t lod = ctx.r6.u32, modes = ctx.r7.u32, filter = ctx.r8.u32;
  GuestFrame frame(ctx, base, 352, 0x828CC2A0, __savegprlr_15, __restgprlr_15);
  const uint32_t root_world = ctx.r1.u32 + 80, bone_world = ctx.r1.u32 + 144;
  PrepareRootWorld(ctx, base, root_world, world, pose);
  ctx.r4.u64 = root_world; ctx.r3.u64 = LoadU32(base, kViewState);
  ctx.lr = 0x828CC354; sub_828BD250(ctx, base);
  gta4::scene_producer::FilteredMaterialScope::ParametersChanged();
  const uint32_t list = LoadU32(base, drawable + (lod + 16) * uint32_t(sizeof(uint32_t)));
  int32_t last_bone = -2;
  auto& source = rex::graphics::gta4_native::scene::current;
  for (uint32_t m = LoadU16(base, list + 4); m > 0; --m) {
    const uint32_t model = LoadU32(base, LoadU32(base, list) + (m - 1) * sizeof(uint32_t));
    const uint32_t bone = LoadU8(base, model + 23);
    for (uint32_t g = LoadU16(base, model + 26); g > 0; --g) {
      const uint32_t slot = g - 1;
      if (filter != UINT32_MAX) {
        const uint32_t index = LoadU16(base, LoadU32(base, model + 16) + slot * sizeof(uint16_t));
        const uint32_t owner = LoadU32(base, drawable + 8);
        const uint32_t material = LoadU32(base, LoadU32(base, owner + 8) + index * sizeof(uint32_t));
        if (LoadU8(base, material + 9) != filter) continue;
      }
      // A model's skinning flag is live across geometry callbacks.
      const bool posed = LoadU8(base, model + 25) != 0;
      if (!(modes & (posed ? 1u : 2u))) continue;
      source.model = model;
      source.kind = posed ? rex::graphics::gta4_native::scene::GeometryKind::kPosed :
                            rex::graphics::gta4_native::scene::GeometryKind::kRigid;
      if (posed) {
        if (last_bone != -1) {
          ctx.r3.u64 = LoadU32(base, kViewState); ctx.r4.u64 = root_world;
          ctx.lr = 0x828CC3F0; sub_828BD250(ctx, base);
          gta4::scene_producer::FilteredMaterialScope::ParametersChanged();
          last_bone = -1;
        }
        ctx.r3.u64 = model; ctx.r4.u64 = slot; ctx.r5.u64 = pose;
        ctx.lr = 0x828CC404; sub_828C4310(ctx, base);
      } else {
        if (last_bone != int32_t(bone)) {
          ctx.r3.u64 = pose; ctx.r4.u64 = bone_world; ctx.r5.u64 = bone;
          last_bone = int32_t(bone);
          ctx.lr = 0x828CC430; sub_828CAF58(ctx, base);
          if (world) ComposeBone(ctx, base, bone_world, world);
          ctx.r3.u64 = LoadU32(base, kViewState); ctx.r4.u64 = bone_world;
          ctx.lr = 0x828CC4F4; sub_828BD250(ctx, base);
          gta4::scene_producer::FilteredMaterialScope::ParametersChanged();
        }
        ctx.r3.u64 = model; ctx.r4.u64 = slot;
        ctx.lr = 0x828CC500; sub_828C42F0(ctx, base);
      }
    }
  }
}

void PosedDrawableBody(PPCContext& ctx, uint8_t* base) {
  const uint32_t drawable = ctx.r3.u32, materials = ctx.r4.u32, world = ctx.r5.u32;
  const uint32_t pose = ctx.r6.u32, bucket = ctx.r7.u32, lod = ctx.r8.u32, visibility = ctx.r9.u32;
  const uint32_t list = LoadU32(base, drawable + (lod + 12) * sizeof(uint32_t));
  GuestFrame frame(ctx, base, 352, 0x828D4270, __savegprlr_16, __restgprlr_16);
  ++counters.posed_drawables;
  const uint32_t root_world = ctx.r1.u32 + 80, bone_world = ctx.r1.u32 + 144;
  PrepareRootWorld(ctx, base, root_world, world, pose);
  int32_t last_bone = -2;
  for (uint32_t index = 0; index < LoadU16(base, list + 4); ++index) {
    const uint32_t model = LoadU32(base, LoadU32(base, list) + index * sizeof(uint32_t));
    if (!model) continue;
    const uint32_t bone = LoadU8(base, model + 23);
    if (visibility) {
      const uint32_t word = LoadU32(base, LoadU32(base, visibility) + (index >> 5) * sizeof(uint32_t));
      if (!(word & (uint32_t{1} << (index & 31)))) continue;
    }
    if (LoadU8(base, model + 25)) {
      if (last_bone != -1) {
        ctx.r3.u64 = LoadU32(base, kViewState); ctx.r4.u64 = root_world; ctx.lr = 0x828D43A0;
        sub_828BD250(ctx, base);
        last_bone = -1;
      }
      ctx.r3.u64 = model; ctx.r4.u64 = materials; ctx.r5.u64 = pose;
      ctx.r6.u64 = bucket; ctx.r7.u64 = lod; ctx.lr = 0x828D43BC;
      sub_828C4578(ctx, base);
    } else {
      if (int32_t(bone) != last_bone) {
        ctx.r3.u64 = pose; ctx.r4.u64 = bone_world; ctx.r5.u64 = bone; ctx.lr = 0x828D43D8;
        sub_828CAF58(ctx, base);
        last_bone = int32_t(bone);
        if (world) ComposeBone(ctx, base, bone_world, world);
        ctx.r3.u64 = LoadU32(base, kViewState); ctx.r4.u64 = bone_world; ctx.lr = 0x828D449C;
        sub_828BD250(ctx, base);
      }
      ctx.r3.u64 = model; ctx.r4.u64 = materials; ctx.r5.u64 = bucket;
      ctx.r6.u64 = lod; ctx.lr = 0x828D44B0;
      sub_828C4338(ctx, base);
    }
  }
}

// Admission precedes the first title side effect. Once admitted, each loop
// executes exactly once. There is no fallback after a partially rendered model.
void RigidDrawable(PPCContext& ctx, uint8_t* base) {
  const uint64_t offset = (uint64_t(ctx.r7.u32) + 12) * sizeof(uint32_t);
  if (!rex::graphics::gta4_native::scene::UsesSceneBackend() || ctx.r1.u32 < 160 || offset > UINT32_MAX ||
      uint64_t(ctx.r3.u32) + offset > UINT32_MAX ||
      !scene_host::Readable(base, ctx.r3.u32 + uint32_t(offset), sizeof(uint32_t))) {
    ++counters.fallback_drawables; __imp__sub_828D41A8(ctx, base); return;
  }
  const uint32_t list = LoadU32(base, ctx.r3.u32 + uint32_t(offset));
  if (!scene_host::Readable(base, list, 6)) {
    ++counters.fallback_drawables; __imp__sub_828D41A8(ctx, base); return;
  }
  RigidDrawableBody(ctx, base);
}
void RigidModel(PPCContext& ctx, uint8_t* base) {
  if (!rex::graphics::gta4_native::scene::UsesSceneBackend() || ctx.r1.u32 < 208 || !scene_host::Readable(base, ctx.r3.u32, 28) ||
      !scene_host::Readable(base, ctx.r4.u32, 12)) {
    ++counters.fallback_models; __imp__sub_828C4338(ctx, base); return;
  }
  RigidModelBody(ctx, base);
}
void PosedModel(PPCContext& ctx, uint8_t* base) {
  if (!rex::graphics::gta4_native::scene::UsesSceneBackend() || ctx.r1.u32 < 160 || !scene_host::Readable(base, ctx.r3.u32, 28) ||
      !scene_host::Readable(base, ctx.r4.u32, 12)) {
    ++counters.fallback_posed_models; __imp__sub_828C4578(ctx, base); return;
  }
  PosedModelBody(ctx, base);
}
void PosedDrawable(PPCContext& ctx, uint8_t* base) {
  const uint64_t offset = (uint64_t(ctx.r8.u32) + 12) * sizeof(uint32_t);
  if (!rex::graphics::gta4_native::scene::UsesSceneBackend() || ctx.r1.u32 < 352 || offset > UINT32_MAX ||
      uint64_t(ctx.r3.u32) + offset > UINT32_MAX ||
      !scene_host::Readable(base, ctx.r3.u32 + uint32_t(offset), sizeof(uint32_t))) {
    ++counters.fallback_posed_drawables; __imp__sub_828D4268(ctx, base); return;
  }
  const uint32_t list = LoadU32(base, ctx.r3.u32 + uint32_t(offset));
  if (!scene_host::Readable(base, list, 6) ||
      (ctx.r5.u32 && !scene_host::Readable(base, ctx.r5.u32, 64)) ||
      (!ctx.r5.u32 && (uint64_t(ctx.r6.u32) + 16 > UINT32_MAX ||
                      !scene_host::Readable(base, ctx.r6.u32 + 16, 16)))) {
    ++counters.fallback_posed_drawables; __imp__sub_828D4268(ctx, base); return;
  }
  PosedDrawableBody(ctx, base);
}
}  // namespace scene_models
