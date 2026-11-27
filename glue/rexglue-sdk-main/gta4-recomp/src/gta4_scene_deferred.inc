// The RAGE G-buffer pass has one full-frame backing on Metal. Its scene
// rectangle is also the rectangle observed by later title resolves.
namespace scene_deferred {
constexpr uint32_t kDefaultViewport = 0x820B0314;
constexpr uint32_t kDefaultScissor = 0x820B032C;

void BeginFullFrame(PPCContext& ctx, uint8_t* base, uint32_t device, uint32_t width,
                    uint32_t height, uint32_t color, uint32_t depth_bits) {
  const auto depth = std::bit_cast<float>(depth_bits);
  const auto caller_stack = ctx.r1.u64;
  const auto caller_lr = ctx.lr;
  const uint32_t stack = ctx.r1.u32 - 240;
  REX_STORE_U32(stack, ctx.r1.u32);
  ctx.r1.u32 = stack;
  const auto set = [&](uint32_t offset, uint32_t value) { REX_STORE_U32(device + offset, value); };
  set(12740, 1);
  set(12744, 0); set(12748, 0); set(12752, width); set(12756, height);
  set(12984, 0); set(12988, 0);
  set(13172, width); set(13176, height); set(13180, 0);

  // The title can already own the initial clear. Otherwise clear against
  // the default view, restoring the user's requested viewport and scissors.
  if (!(LoadU8(base, device + 10943) & 0x20)) {
    for (uint32_t offset = 0; offset < 28; offset += sizeof(uint32_t))
      REX_STORE_U32(stack + 112 + offset, LoadU32(base, device + 12640 + offset));
    for (uint32_t offset = 0; offset < 16; offset += sizeof(uint32_t))
      REX_STORE_U32(stack + 96 + offset, LoadU32(base, device + 12668 + offset));
    REX_STORE_U32(stack + 80, 0); REX_STORE_U32(stack + 84, 0);
    REX_STORE_U32(stack + 88, width); REX_STORE_U32(stack + 92, height);
    ctx.r3.u64 = device; ctx.r4.u64 = kDefaultViewport;
    ctx.lr = 0x82A3EBD0; sub_82A3BE18(ctx, base);
    ctx.r3.u64 = device; ctx.r4.u64 = kDefaultScissor;
    ctx.lr = 0x82A3EBE0; sub_82A3B540(ctx, base);
    ctx.r3.u64 = device; ctx.r4.u64 = 63; ctx.r5.u64 = stack + 80;
    ctx.r6.u64 = color; ctx.f1.f64 = depth; ctx.r8.u64 = 0;
    ctx.lr = 0x82A3EBFC; ClearGBuffer(ctx, base);
    ctx.r3.u64 = device; ctx.r4.u64 = stack + 112;
    ctx.lr = 0x82A3EC08; D3DDevice_SetViewportF(ctx, base);
    ctx.r3.u64 = device; ctx.r4.u64 = stack + 96;
    ctx.lr = 0x82A3EC14; sub_82A3B540(ctx, base);
  }
  for (uint32_t offset = 0; offset < 16; offset += sizeof(uint32_t))
    set(13184 + offset, LoadU32(base, color + offset));
  set(13200, depth_bits); set(13204, 0);
  const auto color0 = LoadU32(base, device + 12432);
  set(12716, color0 ? color0 : LoadU32(base, device + 12448));
  for (uint32_t i = 0; i < 5; ++i)
    set(12720 + i * sizeof(uint32_t), LoadU32(base, device + 12432 + i * sizeof(uint32_t)));
  set(12712, 2); set(12708, 0); set(12700, UINT32_MAX); set(12704, 0);
  set(10932, 0); set(10936, 0);
  const auto control = uint8_t(LoadU8(base, device + 10940) | 0x20);
  const bool compatible = !(control & 0x0c) && !LoadU8(base, device + 12179);
  REX_STORE_U8(device + 10940, (control & 0xfe) | uint8_t(compatible));

  // Preserve title-visible batch serials. Xenos ring allocations, tile
  // predicates and packet writes have no consumer on the scene backend.
  set(13216, LoadU32(base, device + 13224));
  set(13220, LoadU32(base, device + 13228) + 1);
  ctx.r3.u64 = device; ctx.r4.u64 = kDefaultViewport;
  ctx.lr = 0x82A3ED8C; sub_82A3BE18(ctx, base);
  ctx.r3.u64 = device; ctx.r4.u64 = 1;
  ctx.lr = 0x82A3ED98; sub_82A3BAA8(ctx, base);
  ctx.r1.u64 = caller_stack;
  ctx.lr = caller_lr;
}

void Begin(PPCContext& ctx, uint8_t* base) {
  const uint32_t caller = ctx.r1.u32;
  REX_STORE_U32(caller - 8, ctx.lr);
  REX_STORE_U64(caller - 16, ctx.r31.u64);
  REX_STORE_U64(caller - 24, ctx.f31.u64);
  const uint32_t stack = caller - 208;
  REX_STORE_U32(stack, caller);
  ctx.r1.u32 = stack;
  ctx.lr = 0x824F5108; sub_824F4D90(ctx, base);
  const auto width = LoadU32(base, kDeferredWidthGlobal);
  const auto height = LoadU32(base, kDeferredHeightGlobal);
  const auto zero = LoadU32(base, kRetailNullClearColorGlobal);
  ctx.f31.f64 = std::bit_cast<float>(zero);
  for (uint32_t lane = 0; lane < 4; ++lane) REX_STORE_U32(stack + 80 + lane * sizeof(uint32_t), zero);
  ctx.r31.s64 = int32_t(kDeferredDeviceGlobal & 0xFFFF0000u);
  ctx.r3.u64 = LoadU32(base, kDeferredDeviceGlobal); ctx.r4.u64 = 2;
  ctx.lr = 0x824F51A0; sub_82A3F268(ctx, base);
  BeginFullFrame(ctx, base, LoadU32(base, kDeferredDeviceGlobal), width, height, stack + 80, zero);

  ctx.r3.u64 = LoadU32(base, kDeferredDeviceGlobal); ctx.r4.u64 = stack + 96;
  ctx.lr = 0x824F51CC; sub_82A3B640(ctx, base);
  ctx.r3.u64 = LoadU32(base, 0x831C2200);
  ctx.lr = 0x824F51D8; sub_828BD248(ctx, base);
  if (!ctx.r3.u8) {
    const auto one = std::bit_cast<float>(LoadU32(base, 0x82000D48));
    for (auto offset : {112u, 116u}) {
      const auto value = std::bit_cast<float>(LoadU32(base, stack + offset));
      REX_STORE_U32(stack + offset, std::bit_cast<uint32_t>(one - value));
    }
  }
  ctx.r3.u64 = LoadU32(base, kDeferredDeviceGlobal); ctx.r4.u64 = stack + 96;
  ctx.lr = 0x824F5210; sub_82A3BE18(ctx, base);
  ctx.lr = 0x824F5214; sub_824F4FC8(ctx, base);
  ctx.r1.u32 = caller;
  ctx.lr = REX_LOAD_U32(caller - 8);
  ctx.f31.u64 = REX_LOAD_U64(caller - 24);
  ctx.r31.u64 = REX_LOAD_U64(caller - 16);
}
}  // namespace scene_deferred
