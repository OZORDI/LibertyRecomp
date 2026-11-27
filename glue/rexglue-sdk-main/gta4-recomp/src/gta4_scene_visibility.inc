// RAGE spatial visibility dispatch (sub_821E0500). The game owns the grid
// rows and the culling kernel. Each job carries an inclusive tile rectangle
// and the current view, which callbacks can replace between jobs.
namespace scene_visibility {
constexpr uint32_t kViewMask = 0x82B7431C, kShadowAndViewMask = 0x82B74320;
constexpr uint32_t kSpecialView = 0x82A9317C;
constexpr uint32_t kGridPage = 0x82B685BC, kGridStorage = 0x82B685C8;
struct Grid {
  uint32_t address, row_begin, row_end, first_column, last_column;
  bool exterior;
};
constexpr Grid kExterior{0x82B76950, 58576, 58580, 57608, 58088, true};
constexpr Grid kInterior{0x82B743B8, 9616, 9620, 9224, 9416, false};

void DispatchGrid(PPCContext& ctx, uint8_t* base, const Grid& grid) {
  ctx.r28.s64 = int32_t(grid.address);
  ctx.r29.u64 = LoadU32(base, grid.address + grid.row_begin);
  int32_t last_row = int32_t(LoadU32(base, grid.address + grid.row_end));
  while (ctx.r29.s32 <= last_row) {
    const auto offset = uint32_t((ctx.r29.u32 - LoadU32(base, grid.address + 4)) * sizeof(uint32_t));
    ctx.r31.u64 = LoadU32(base, grid.address + grid.first_column + offset);
    ctx.r30.u64 = LoadU32(base, grid.address + grid.last_column + offset);
    if (ctx.r31.s32 <= ctx.r30.s32) {
      ctx.r27.s64 = ctx.r17.s64 - 1;
      do {
        ctx.r3.u64 = LoadU32(base, ctx.r16.u32);
        ctx.r4.u64 = ctx.r31.u64; ctx.r5.u64 = ctx.r29.u64;
        ctx.r6.u64 = ctx.r27.u64 + ctx.r31.u64;
        if (ctx.r6.s32 > ctx.r30.s32) ctx.r6.u64 = ctx.r30.u64;
        ctx.r7.u64 = ctx.r29.u64; ctx.r8.u64 = grid.exterior;
        ctx.lr = grid.exterior ? 0x821E0774 : 0x821E0800;
        sub_821DC4D8(ctx, base);
        ctx.r31.u64 += ctx.r17.u64;
      } while (ctx.r31.s32 <= ctx.r30.s32);
      last_row = int32_t(LoadU32(base, grid.address + grid.row_end));
    }
    ++ctx.r29.u64;
  }
}

void Dispatch(PPCContext& ctx, uint8_t* base) {
  const uint32_t saved_float = ctx.r1.u32 - 152;
  scene_materials::GuestFrame frame(ctx, base, 240, 0x821E0508, __savegprlr_15, __restgprlr_15);
  ctx.fpscr.disableFlushMode();
  REX_STORE_U64(saved_float, ctx.f31.u64);
  ctx.r16.u64 = ctx.r3.u64;
  ctx.r17.u64 = 10;
  if (LoadU8(base, 0x82B7436A) || !ctx.r4.u32) return;

  ctx.r27.s64 = int32_t(kGridPage);
  ctx.r26.s64 = int32_t(0x82B6EDC8u); ctx.r25.s64 = int32_t(0x82B6CDC8u);
  ctx.r30.s64 = ctx.r29.s64 = ctx.r21.s64 = ctx.r22.s64 = int32_t(0x82B70000u);
  ctx.r28.s64 = int32_t(0x82A90000u);
  ctx.r15.u64 = 1;
  const uint32_t page = LoadU32(base, 0x82B307A0);
  ctx.r23.u64 = uint32_t(page << 2);
  ctx.r24.s64 = int64_t(int32_t(kGridStorage)) + uint32_t(page << 13);
  REX_STORE_U32(0x82B685B0u, 0x82B6C5C8u);
  const auto install_grid = [&] {
    REX_STORE_U32(0x82B685B4u, ctx.r25.u32);
    REX_STORE_U32(0x82B685B8u, ctx.r26.u32);
    REX_STORE_U32(kGridPage + ctx.r23.u32, ctx.r24.u32);
  };
  install_grid();
  REX_STORE_U32(kSpecialView, UINT32_MAX);
  REX_STORE_U32(kViewMask, 0); REX_STORE_U32(kShadowAndViewMask, 0);
  if (ctx.r4.s32 > 0) {
    ctx.r20.u64 = ctx.r16.u64; ctx.r18.u64 = ctx.r4.u64; ctx.r19.s64 = ctx.r30.s64;
    ctx.f31.f64 = std::bit_cast<float>(LoadU32(base, 0x82000D68));
    const auto scene_bit = [&] {
      const auto index = LoadU32(base, ctx.r31.u32 + 2344) & 63;
      return index < 32 ? 1u << index : 0u;
    };
    do {
      ctx.r31.u64 = LoadU32(base, ctx.r20.u32);
      const auto type = [&](uint32_t caller) {
        scene_phases::Invoke(ctx, base, ctx.r31.u32, 36, caller);
        return ctx.r3.u32;
      };
      if (LoadU8(base, 0x82B742FB) && type(0x821E05F0) == 37)
        REX_STORE_U32(kSpecialView, LoadU32(base, ctx.r31.u32 + 2344));
      if (type(0x821E0614) == 31) {
        REX_STORE_U32(kViewMask, scene_bit());
        ctx.f0.f64 = std::bit_cast<float>(LoadU32(base, ctx.r31.u32 + 2312));
        if (ctx.f0.f64 > ctx.f31.f64) ctx.r17.u64 = 16;
      }
      if (type(0x821E064C) == 31 || type(0x821E0668) == 17)
        REX_STORE_U32(kShadowAndViewMask, LoadU32(base, kShadowAndViewMask) | scene_bit());
      --ctx.r18.u64; ctx.r20.u64 += sizeof(uint32_t);
    } while (ctx.r18.u32);
  }
  install_grid();
  if (LoadU8(base, 0x82B742F0)) {
    ctx.r30.s64 = int32_t(0x82A90000u);
    for (ctx.r31.u64 = 0; ctx.r31.s32 < int32_t(LoadU32(base, 0x82A931A8)); ++ctx.r31.u64) {
      ctx.r3.u64 = LoadU32(base, ctx.r16.u32);
      ctx.r4.u64 = ctx.r5.u64 = ctx.r6.u64 = ctx.r7.u64 = ctx.r8.u64 = 0;
      ctx.lr = 0x821E06E0; sub_821DC4D8(ctx, base);
    }
  } else {
    DispatchGrid(ctx, base, kExterior);
    DispatchGrid(ctx, base, kInterior);
  }
  ctx.r31.s64 = int32_t(0x82BA0000u);
  constexpr uint32_t requested = 0x82B98460, active = requested + 1;
  const auto mode = LoadU8(base, requested);
  if (mode != LoadU8(base, active)) {
    REX_STORE_U8(active, mode); REX_STORE_U8(active + 1, !!mode); REX_STORE_U8(0x82B743B0u, !!mode);
  }
  ctx.lr = 0x821E0868; sub_821B3A70(ctx, base);
  if (LoadU8(base, active) && LoadU8(base, 0x82A93173)) {
    ctx.r3.s64 = int32_t(0x82B98468u); ctx.r4.s64 = int32_t(0x82B5A7D0u);
    ctx.r5.s64 = int32_t(0x82B74344u); ctx.r6.u64 = LoadU32(base, 0x82A931AC);
    ctx.lr = 0x821E08A8; sub_821EE700(ctx, base);
    // This callback may change active. Retail has already entered its active
    // branch and tests only the finish flag from here.
    if (!LoadU8(base, 0x82A93175)) { ctx.lr = 0x821E08BC; sub_821DFE40(ctx, base); }
  } else if (!LoadU8(base, active) || !LoadU8(base, 0x82A93175)) {
    ctx.lr = 0x821E08BC; sub_821DFE40(ctx, base);
  }
  ctx.fpscr.disableFlushMode();
  ctx.f31.u64 = REX_LOAD_U64(saved_float);
}
}  // namespace scene_visibility
