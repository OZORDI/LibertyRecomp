// The phase manager owns a live array. Phase virtuals may replace that array,
// grow it, or change a later entry while visibility is being built.
namespace scene_phases {
constexpr uint32_t kManagerGate = 0x830328B0;
constexpr uint32_t kScenePhases = 0x82BEF9B8;
constexpr uint32_t kScenePhaseCount = 0x82BEF9B0;
constexpr uint32_t kCommandSerial = 0x82A925F0;

uint32_t PhaseAt(uint8_t* base, uint32_t manager, uint32_t index) {
  return LoadU32(base, LoadU32(base, manager + 52) + index * sizeof(uint32_t));
}
void Invoke(PPCContext& ctx, uint8_t* base, uint32_t phase, uint32_t method, uint32_t caller) {
  ctx.r3.u64 = phase;
  ctx.r11.u64 = LoadU32(base, LoadU32(base, phase) + method);
  ctx.ctr.u64 = ctx.r11.u64;
  ctx.lr = caller;
  REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
}

void Prepare(PPCContext& ctx, uint8_t* base) {
  scene_materials::GuestFrame frame(ctx, base, 160, 0x8222DFE8, __savegprlr_23, __restgprlr_23);
  const uint32_t manager = ctx.r3.u32;
  ctx.r31.u64 = ctx.r3.u64;
  ctx.r24.s64 = int32_t(kManagerGate);
  ctx.r23.s64 = int32_t(0x82AA0000u);
  ctx.r25.s64 = int32_t(0x82A90000u);
  ctx.r26.u64 = ctx.r27.u64 = ctx.r29.u64 = 0;
  for (uint32_t slot : {0x82CDBB5Cu, 0x82CDBB60u, 0x82B74330u, 0x82B7432Cu, 0x82B74328u, 0x82B74334u})
    REX_STORE_U32(slot, 0);
  REX_STORE_U8(0x82AA1A40u, 0);
  REX_STORE_U8(0x82A9521Fu, 0);
  ctx.r3.u64 = ctx.r24.u64; ctx.r4.u64 = 1;
  ctx.lr = 0x8222E054; sub_822BCA90(ctx, base);
  for (uint32_t i = 0; i < LoadU16(base, manager + 56); ++i) {
    ctx.r28.u64 = i; ctx.r30.u64 = i * sizeof(uint32_t);
    REX_STORE_U8(PhaseAt(base, manager, i) + 27, 0);
    Invoke(ctx, base, PhaseAt(base, manager, i), 36, 0x8222E08C);
    if (ctx.r3.u32 == 17) { ctx.r26.u64 = PhaseAt(base, manager, i); continue; }
    Invoke(ctx, base, PhaseAt(base, manager, i), 36, 0x8222E0B4);
    if (ctx.r3.u32 == 31) ctx.r27.u64 = PhaseAt(base, manager, i);
    ctx.r3.u64 = PhaseAt(base, manager, i);
    ctx.lr = 0x8222E0D0; sub_8244E1F8(ctx, base);
  }
  if (ctx.r26.u32 && ctx.r27.u32 && (LoadU8(base, ctx.r27.u32 + 25) & 0x80) && !LoadU8(base, 0x83032952)) {
    ctx.r3.u64 = ctx.r26.u64;
    ctx.lr = 0x8222E11C; sub_8244E1F8(ctx, base);
  }
  ctx.r28.s64 = int32_t(kScenePhases);
  ctx.r3.u64 = ctx.r28.u64; ctx.r4.u64 = 0; ctx.r5.u64 = 128;
  ctx.lr = 0x8222E134; rexcrt_memset(ctx, base);
  if (LoadU8(base, 0x82A93172) && LoadU8(base, 0x82A93174) && !LoadU8(base, 0x82B742F3)) {
    int32_t count = 0;
    REX_STORE_U32(kScenePhaseCount, 0);
    for (uint32_t i = 0; i < LoadU16(base, manager + 56); ++i) {
      const auto phase = PhaseAt(base, manager, i);
      if (!LoadU8(base, phase + 27)) continue;
      REX_STORE_U32(kScenePhases + LoadU32(base, phase + 2344) * sizeof(uint32_t), phase);
      const uint32_t scene = LoadU32(base, phase + 2344);
      if (int32_t(scene) >= count) {
        count = int32_t(scene + 1u);
        REX_STORE_U32(kScenePhaseCount, uint32_t(count));
      }
    }
  }
  ctx.lr = 0x8222E1D4; sub_821C0C98(ctx, base);
  ctx.r3.u64 = ctx.r28.u64; ctx.r4.u64 = LoadU32(base, kScenePhaseCount);
  ctx.lr = 0x8222E1E0; sub_821E0500(ctx, base);
  REX_STORE_U8(0x82A9521Fu, 1);
  for (uint32_t i = 0; i < LoadU16(base, manager + 56); ++i) {
    ctx.r29.u64 = i; ctx.r30.u64 = i * sizeof(uint32_t);
    ctx.r3.u64 = PhaseAt(base, manager, i); ctx.r4.u64 = LoadU32(base, ctx.r3.u32 + 52);
    if (ctx.r4.u32) { ctx.lr = 0x8222E210; sub_822BCA90(ctx, base); }
  }
  REX_STORE_U32(0x82FEFDE0u, LoadU32(base, 0x82FFE798));
  REX_STORE_U8(0x82AA1A40u, 1);
  ctx.r3.u64 = ctx.r24.u64; ctx.r4.u64 = 0;
  ctx.lr = 0x8222E24C; sub_822BCA90(ctx, base);
}

void Emit(PPCContext& ctx, uint8_t* base) {
  scene_materials::GuestFrame frame(ctx, base, 128, 0x8222E340, __savegprlr_28, __restgprlr_28);
  const uint32_t manager = ctx.r3.u32;
  ctx.r28.u64 = ctx.r3.u64;
  ctx.lr = 0x8222E34C; sub_82222438(ctx, base);
  ctx.r3.u64 = 16; ctx.r4.u64 = 1;
  ctx.lr = 0x8222E358; sub_821BB3D8(ctx, base);
  if (ctx.r3.u32) { ctx.r4.u64 = 29; ctx.lr = 0x8222E368; sub_821BB4C8(ctx, base); }
  else ctx.r3.u64 = 0;
  ctx.lr = 0x8222E374; sub_82146790(ctx, base);
  ctx.r3.u64 = 12; ctx.r4.u64 = 0;
  ctx.lr = 0x8222E380; sub_821BB3D8(ctx, base);
  if (const auto dc = ctx.r3.u32) {
    const auto header = LoadU32(base, dc + 4);
    REX_STORE_U32(dc, 0x82000974u);
    REX_STORE_U32(dc + 4, (header & 0x3FFFFu) | (LoadU32(base, kCommandSerial) << 18));
    REX_STORE_U32(kCommandSerial, LoadU32(base, kCommandSerial) + 1u);
    REX_STORE_U32(dc, 0x820009B0u);
    REX_STORE_U32(dc + 8, 0x8222D780u);
  } else ctx.r3.u64 = 0;
  ctx.lr = 0x8222E3D8; sub_82146790(ctx, base);
  ctx.r3.u64 = 8; ctx.r4.u64 = 0;
  ctx.lr = 0x8222E3E4; sub_821BB3D8(ctx, base);
  if (ctx.r3.u32) { ctx.lr = 0x8222E3F0; sub_821BB568(ctx, base); }
  else ctx.r3.u64 = 0;
  ctx.lr = 0x8222E3FC; sub_82146790(ctx, base);
  ctx.lr = 0x8222E400; sub_8222E258(ctx, base);
  for (uint32_t i = 0; i < LoadU16(base, manager + 56); ++i) {
    ctx.r31.u64 = i; ctx.r30.u64 = i * sizeof(uint32_t); ctx.r29.s64 = int32_t(0x820050C8u);
    const uint32_t phase = PhaseAt(base, manager, i);
    if (phase) Invoke(ctx, base, phase, 28, 0x8222E43C);
    else {
      ctx.r4.u64 = i; ctx.r3.u64 = ctx.r29.u64;
      ctx.lr = 0x8222E44C; sub_82165060(ctx, base);
    }
  }
}

void Allocate(PPCContext& ctx, uint8_t* base, uint32_t size, uint32_t list, uint32_t caller) {
  ctx.r3.u64 = size; ctx.r4.u64 = list; ctx.lr = caller;
  sub_821BB3D8(ctx, base);
}
void Close(PPCContext& ctx, uint8_t* base, uint32_t caller) {
  ctx.lr = caller; sub_82146790(ctx, base);
}
// The base phase inlines the DC finalizer. The size virtual is called twice
// and can return a different value or change the object's header each time.
void FinalizeInline(PPCContext& ctx, uint8_t* base, uint32_t dc, uint32_t first, uint32_t second) {
  Invoke(ctx, base, dc, 8, first);
  const int32_t padding = (16 - (ctx.r3.s32 % 16)) % 16;
  ctx.r30.u64 = uint32_t(padding);
  Invoke(ctx, base, dc, 8, second);
  const auto units = uint32_t(int32_t(ctx.r3.u32 + uint32_t(padding)) / 16);
  const auto header = LoadU32(base, dc + 4);
  REX_STORE_U32(dc + 4, (header & ~0x3FF80u) | ((units << 7) & 0x3FF80u));
  gta4::scene_identity::Finalize(base, dc, ctx.r13.u32);
}

// G-buffer and base phases differ in their attachment brackets and finalizers.
// The phase's own body runs with the title's current-phase global installed.
template <bool gbuffer> void Build(PPCContext& ctx, uint8_t* base) {
  scene_materials::GuestFrame frame(ctx, base, gbuffer ? 112 : 144, gbuffer ? 0x8267D348 : 0x8244E690,
      gbuffer ? __savegprlr_29 : __savegprlr_26, gbuffer ? __restgprlr_29 : __restgprlr_26);
  const uint32_t phase = ctx.r3.u32;
  REX_STORE_U32(0x82FEFDE4u, phase);
  if constexpr (gbuffer) {
    ctx.r31.u64 = ctx.r3.u64; ctx.r29.s64 = int32_t(0x82FF0000u);
  } else {
    ctx.r27.u64 = ctx.r3.u64; ctx.r26.s64 = int32_t(0x82FF0000u);
  }
  Allocate(ctx, base, 16, 1, gbuffer ? 0x8267D364 : 0x8244E6AC);
  const auto list = ctx.r3.u32;
  if constexpr (gbuffer) ctx.r30.u64 = ctx.r3.u64;
  else ctx.r31.u64 = ctx.r3.u64;
  if (list) {
    Invoke(ctx, base, phase, 36, gbuffer ? 0x8267D384 : 0x8244E6CC);
    ctx.r4.u64 = ctx.r3.u64; ctx.r3.u64 = list;
    ctx.lr = gbuffer ? 0x8267D390 : 0x8244E6D8; sub_821BB4C8(ctx, base);
  } else ctx.r3.u64 = 0;
  Close(ctx, base, gbuffer ? 0x8267D39C : 0x8244E6E4);
  if constexpr (!gbuffer) {
    for (uint32_t slot = 0; slot < 4; ++slot) {
      const uint32_t binding = phase + 2192 + slot * 16;
      ctx.r30.u64 = slot; ctx.r31.u64 = binding;
      if (!LoadU32(base, binding)) continue;
      const bool has_depth = LoadU32(base, binding + 8) != 0;
      Allocate(ctx, base, 20, 0, has_depth ? 0x8244E710 : 0x8244E730);
      if (ctx.r3.u32) {
        ctx.r4.u64 = slot; ctx.r5.u64 = LoadU32(base, binding);
        ctx.r6.u64 = has_depth ? LoadU32(base, binding + 8) : 0;
        ctx.lr = has_depth ? 0x8244E728 : 0x8244E748; sub_821BC7C8(ctx, base);
      } else ctx.r3.u64 = 0;
      Close(ctx, base, 0x8244E754);
    }
  }
  if (LoadU8(base, phase + 28)) {
    Allocate(ctx, base, 1040, 0, gbuffer ? 0x8267D3B4 : 0x8244E77C);
    if (ctx.r3.u32) {
      ctx.r4.u64 = phase + 176;
      ctx.lr = gbuffer ? 0x8267D3C4 : 0x8244E78C; sub_821BC948(ctx, base);
    } else ctx.r3.u64 = 0;
    Close(ctx, base, gbuffer ? 0x8267D3D0 : 0x8244E798);
  }
  Invoke(ctx, base, phase, 32, gbuffer ? 0x8267D3E4 : 0x8244E7AC);
  if constexpr (!gbuffer) {
    for (int slot = 3; slot >= 0; --slot) {
      ctx.r29.u64 = uint32_t(slot);
      ctx.r28.u64 = phase + 2192 + uint32_t(slot) * 16;
      if (!LoadU32(base, ctx.r28.u32)) continue;
      Allocate(ctx, base, 44, 0, 0x8244E7CC);
      if (ctx.r3.u32) {
        ctx.r4.u64 = uint32_t(slot); ctx.r5.u64 = 0;
        ctx.lr = 0x8244E7E0; sub_821BC848(ctx, base);
      }
      ctx.r31.u64 = ctx.r3.u32;
      FinalizeInline(ctx, base, ctx.r31.u32, 0x8244E800, 0x8244E83C);
    }
  }
  if (LoadU8(base, phase + 28)) {
    Allocate(ctx, base, 8, 0, gbuffer ? 0x8267D3FC : 0x8244E87C);
    const auto dc = ctx.r3.u32;
    if (dc) {
      const auto header = LoadU32(base, dc + 4);
      REX_STORE_U32(dc, 0x82000974u);
      REX_STORE_U32(dc + 4, (header & 0x3FFFFu) | (LoadU32(base, kCommandSerial) << 18));
      REX_STORE_U32(kCommandSerial, LoadU32(base, kCommandSerial) + 1u);
      REX_STORE_U32(dc, 0x82012FE8u);
    } else ctx.r3.u64 = 0;
    if constexpr (gbuffer) Close(ctx, base, 0x8267D448);
    else { ctx.r31.u64 = dc; FinalizeInline(ctx, base, dc, 0x8244E8DC, 0x8244E918); }
  }
  Allocate(ctx, base, 8, 0, gbuffer ? 0x8267D454 : 0x8244E93C);
  const bool allocated = ctx.r3.u32 != 0;
  if (allocated) { ctx.lr = gbuffer ? 0x8267D460 : 0x8244E948; sub_821BB568(ctx, base); }
  else ctx.r3.u64 = 0;
  if constexpr (gbuffer) Close(ctx, base, allocated ? 0x8267D464 : 0x8267D47C);
  else { ctx.r31.u64 = ctx.r3.u32; FinalizeInline(ctx, base, ctx.r31.u32, 0x8244E968, 0x8244E9A4); }
  REX_STORE_U32(0x82FEFDE4u, 0);
}
// A RAGE CCallDC stores an executable title callback. Finalize it on the
// producer thread so list selectors and the render thread keep retail order.
void QueueCallback(PPCContext& ctx, uint8_t* base, uint32_t target, uint32_t allocate, uint32_t close) {
  Allocate(ctx, base, 12, 0, allocate);
  const uint32_t dc = ctx.r3.u32;
  if (dc) {
    REX_STORE_U32(dc, 0x82000974);
    const auto serial = LoadU32(base, kCommandSerial);
    REX_STORE_U32(dc + 4, (LoadU32(base, dc + 4) & 0x3ffff) | (serial << 18));
    REX_STORE_U32(kCommandSerial, LoadU32(base, kCommandSerial) + 1u);
    REX_STORE_U32(dc, 0x820009B0);
    REX_STORE_U32(dc + 8, target);
  }
  Close(ctx, base, close);
}

void SceneToGBuffer(PPCContext& ctx, uint8_t* base) {
  const uint32_t caller = ctx.r1.u32;
  REX_STORE_U64(caller - 48, ctx.f31.u64);
  scene_materials::GuestFrame frame(ctx, base, 128, 0x8267D530, __savegprlr_28, __restgprlr_28);
  const auto phase = ctx.r3.u32;
  ctx.r28.u64 = ctx.r3.u64;
  if (LoadU32(base, phase + 2344) == UINT32_MAX) return;
  ctx.r3.s64 = int32_t(0x8235CC08u); ctx.lr = 0x8267D554; sub_8218E978(ctx, base);
  Allocate(ctx, base, 16, 0, 0x8267D560);
  if (ctx.r3.u32) {
    ctx.r4.u64 = LoadU32(base, 0x82AAE9FCu); ctx.r5.s64 = 128 - ctx.r4.s64;
    ctx.lr = 0x8267D578; sub_821BCB48(ctx, base);
  }
  Close(ctx, base, 0x8267D584);
  QueueCallback(ctx, base, 0x8233C708, 0x8267D590, 0x8267D5E8);
  ctx.r3.s64 = int32_t(0x824F50F0u); ctx.lr = 0x8267D5F4; sub_8218E978(ctx, base);
  ctx.r3.u64 = phase + 176; ctx.lr = 0x8267D5FC; sub_828BD248(ctx, base);
  ctx.f31.f64 = std::bit_cast<float>(LoadU32(base, ctx.r3.u8 ? 0x82000A34u : 0x82000D48u));
  Allocate(ctx, base, 24, 0, 0x8267D628);
  if (ctx.r3.u32) {
    ctx.r4.u64 = ctx.r5.u64 = ctx.r8.u64 = ctx.r9.u64 = 0;
    ctx.r6.u64 = 1; ctx.f1.f64 = ctx.f31.f64;
    ctx.lr = 0x8267D64C; sub_821BED98(ctx, base);
  }
  Close(ctx, base, 0x8267D658);
  ctx.r3.u64 = LoadU32(base, phase + 2344);
  ctx.r4.u64 = LoadU32(base, phase + 2356) | 9u; ctx.r5.u64 = 4;
  ctx.lr = 0x8267D66C; sub_821FC870(ctx, base);
  QueueCallback(ctx, base, 0x8267D1C0, 0x8267D678, 0x8267D6BC);
  QueueCallback(ctx, base, 0x824F6AF0, 0x8267D6C8, 0x8267D70C);
  Allocate(ctx, base, 16, 0, 0x8267D718);
  const bool allocated = ctx.r3.u32 != 0;
  if (allocated) {
    ctx.r4.u64 = ctx.r5.u64 = 0; ctx.lr = 0x8267D72C; sub_821BCB48(ctx, base);
  }
  Close(ctx, base, allocated ? 0x8267D730 : 0x8267D744);
  ctx.f31.u64 = REX_LOAD_U64(caller - 48);
}

// A DrawScene may inherit the prepared visibility list of another phase.
void PrepareDrawScene(PPCContext& ctx, uint8_t* base) {
  const uint32_t caller = ctx.r1.u32, phase = ctx.r3.u32;
  REX_STORE_U32(caller - 8, ctx.lr); REX_STORE_U64(caller - 16, ctx.r31.u64);
  ctx.r1.u32 = caller - 96; REX_STORE_U32(ctx.r1.u32, caller);
  ctx.r31.u64 = phase;
  if (LoadU8(base, phase + 2352)) {
    const auto parent = LoadU32(base, phase + 2356);
    REX_STORE_U32(phase + 2344, LoadU32(base, parent + 2344));
  } else {
    ctx.r3.s64 = int32_t(0x82FFDFB0u); ctx.lr = 0x8235E05C; sub_824F0C20(ctx, base);
    REX_STORE_U32(phase + 2344, ctx.r3.u32);
    ctx.r3.u64 = phase + 2292; ctx.r4.u64 = phase + 2284; ctx.r5.u64 = phase + 2288;
    ctx.r6.u64 = phase; ctx.r7.u64 = 1; ctx.r8.u64 = 0;
    ctx.lr = 0x8235E07C; sub_822A2908(ctx, base);
    ctx.r3.u64 = LoadU32(base, phase + 2344);
    ctx.lr = 0x8235E084; sub_821FC468(ctx, base);
    ctx.lr = 0x8235E088; sub_822A1B38(ctx, base);
  }
  ctx.r3.s64 = int32_t(0x82B31960u); ctx.r4.u64 = phase;
  ctx.lr = 0x8235E0A8; sub_821B9790(ctx, base);
  ctx.r1.u32 = caller; ctx.lr = REX_LOAD_U32(caller - 8); ctx.r31.u64 = REX_LOAD_U64(caller - 16);
}
}  // namespace scene_phases
