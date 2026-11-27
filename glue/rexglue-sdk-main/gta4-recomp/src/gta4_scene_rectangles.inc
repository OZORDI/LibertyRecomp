// RAGE's colored screen rectangle helpers in generated gta4_recomp.65.cpp.
// Both use a three-corner rect list. One brackets the active material stack,
// the other changes device state directly.
namespace {
bool SubmitSceneRectangle(PPCContext& ctx, uint8_t* base, bool material_scope) {
  if (!scene::UsesSceneBackend() || g_active_native_capture.active ||
      PhoneCaptureActive() || TvDetailActive()) return false;

  const uint32_t caller_stack = ctx.r1.u32;
  const uint64_t caller_lr = ctx.lr;
  const double left = ctx.f1.f64, top = ctx.f2.f64, right = ctx.f3.f64, bottom = ctx.f4.f64;
  const double z = ctx.f5.f64;
  const double u0 = ctx.f6.f64, v0 = ctx.f7.f64, u1 = ctx.f8.f64, v1 = ctx.f9.f64;
  // Preserve the retail frame depth around the state/material callbacks.
  StoreU32(base, caller_stack - 8, uint32_t(caller_lr));
  ctx.r1.u32 = caller_stack - 176;
  StoreU32(base, ctx.r1.u32, caller_stack);

  const uint32_t declaration = LoadU32(base, 0x831C23CC);
  if (declaration && declaration != LoadU32(base, scene_geometry::kCachedDeclaration)) {
    ctx.r3.u32 = LoadU32(base, scene_geometry::kDevice);
    ctx.r4.u32 = LoadU32(base, declaration);
    StoreU32(base, scene_geometry::kCachedDeclaration, declaration);
    ctx.lr = material_scope ? 0x828C0700 : 0x828C08B8;
    sub_82A42930(ctx, base);
  }
  if (material_scope) {
    ctx.lr = 0x828C0704;
    sub_828C05A8(ctx, base);
  } else {
    ctx.r3.u32 = LoadU32(base, scene_geometry::kDevice);
    ctx.r4.u32 = 0;
    ctx.lr = 0x828C08C4;
    sub_82A3A470(ctx, base);
  }

  const uint32_t device = LoadU32(base, scene_geometry::kDevice);
  ctx.lr = material_scope ? 0x828C0718 : 0x828C08D8;
  constexpr uint32_t stride = 28;
  ctx.r3.u32 = BeginInlineVertices(ctx, base, device, 8, 3, stride);
  if (const uint32_t vertices = ctx.r3.u32) {
    const uint32_t color = LoadU32(base, caller_stack + 92);
    const float w = std::bit_cast<float>(LoadU32(base, 0x82000D48));
    auto corner = [&](uint32_t address, double x, double y, double u, double v) {
      const bool reverse = !LoadU8(base, 0x82B0B469) && LoadU32(base, 0x82B0B494) == 0x1A220197;
      const uint32_t rgba = LoadU32(base, color);
      StoreF32(base, address, float(x));
      StoreF32(base, address + 4, float(y));
      StoreF32(base, address + 8, float(reverse ? double(w) - z : z));
      StoreF32(base, address + 12, w);
      StoreU32(base, address + 16, rgba);
      StoreF32(base, address + 20, float(u));
      StoreF32(base, address + 24, float(v));
    };
    corner(vertices, left, top, u0, v0);
    corner(vertices + stride, right, top, u1, v0);
    corner(vertices + 2 * stride, left, bottom, u0, v1);
    ctx.r3.u32 = LoadU32(base, scene_geometry::kDevice);
    StoreU32(base, ctx.r3.u32 + 48, LoadU32(base, ctx.r3.u32 + kUpCommandWriteOffset));
    if (ctx.r3.u32 == device) {
      ctx.lr = material_scope ? 0x828C0808 : 0x828C09C8;
      PublishSceneInlineVertices(ctx, base, device, gta4::scene_producer::DrawOwner::kRectangle);
    }
  }

  bool restore = true;
  if (material_scope) {
    constexpr uint32_t kMaterialNesting = 0x831C228C;
    const uint32_t depth = LoadU32(base, kMaterialNesting) - 1;
    StoreU32(base, kMaterialNesting, depth);
    restore = depth == 0;
  }
  if (restore) {
    ctx.r3.u32 = LoadU32(base, scene_geometry::kDevice);
    ctx.r4.u32 = 1;
    ctx.lr = material_scope ? 0x828C0828 : 0x828C09D4;
    sub_82A3A470(ctx, base);
  }
  ctx.r1.u32 = caller_stack;
  ctx.lr = caller_lr;
  return true;
}
}

extern "C" void sub_828C0688(PPCContext& ctx, uint8_t* base) {
  if (!SubmitSceneRectangle(ctx, base, true)) __imp__sub_828C0688(ctx, base);
}
extern "C" void sub_828C0848(PPCContext& ctx, uint8_t* base) {
  if (!SubmitSceneRectangle(ctx, base, false)) __imp__sub_828C0848(ctx, base);
}
