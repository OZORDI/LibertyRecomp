namespace scene_clear {
struct Request {
  uint32_t device, flags, stencil;
  std::array<uint32_t,4> color;
  double depth;
  std::optional<ResolveRectangle> rectangle;
};

// RAGE represents color, depth and stencil enables as three boolean bytes.
// The full-target and rectangular entry points pass them in different slots.
Request Read(PPCContext& ctx, uint8_t* base, bool rectangular) {
  const bool color = rectangular ? ctx.r7.u8 : ctx.r3.u8;
  const bool depth = rectangular ? ctx.r9.u8 : ctx.r5.u8;
  const bool stencil = rectangular ? LoadU8(base,ctx.r1.u32+87) : ctx.r7.u8;
  Request request{};
  request.device=LoadU32(base,kDeferredDeviceGlobal);
  request.flags=(color?0xfu:0u) | (depth?0x10u:0u) | (stencil?0x20u:0u);
  request.stencil=rectangular?LoadU32(base,ctx.r1.u32+92):ctx.r8.u32;
  request.depth=ctx.f1.f64;
  if (!LoadU8(base,0x82B0B469) && LoadU32(base,0x82B0B494)==0x1A220197)
    request.depth=float(double(std::bit_cast<float>(LoadU32(base,0x82000D48)))-request.depth);
  const uint32_t packed=rectangular ? ctx.r8.u32 : ctx.r4.u32;
  // Match vupkd3d128 followed by the title's scale and bias vector. SIMD
  // operations preserve the same rounding as generated gta4_recomp.81.
  constexpr std::array<unsigned,4> shift{16,8,0,24};
  std::array<float,4> components,scale,bias;
  for (size_t i=0;i<components.size();++i) {
    components[i]=std::bit_cast<float>(0x3f800000u | ((packed>>shift[i])&255u));
    scale[i]=std::bit_cast<float>(LoadU32(base,0x820B0760u+i*sizeof(float)));
    bias[i]=std::bit_cast<float>(LoadU32(base,0x820B0770u+i*sizeof(float)));
  }
  const auto converted=simde_mm_add_ps(simde_mm_mul_ps(simde_mm_loadu_ps(components.data()),
      simde_mm_loadu_ps(scale.data())),simde_mm_loadu_ps(bias.data()));
  simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(request.color.data()),simde_mm_castps_si128(converted));
  if (rectangular)
    request.rectangle=ResolveRectangle{ctx.r3.s32,ctx.r4.s32,int32_t(ctx.r3.u32+ctx.r5.u32),int32_t(ctx.r4.u32+ctx.r6.u32)};
  return request;
}

ResolveRectangle Extent(uint8_t* base, uint32_t device, const scene::ViewInput& view) {
  const auto control=LoadU8(base,device+10940);
  bool batch=control & 0x10;
  if (!batch && (control & 0x20)) {
    batch=true;
    for (size_t i=0;i<=view.colors.size();++i) {
      const auto handle=i==view.colors.size()?view.depth.handle:view.colors[i].handle;
      if (handle && handle!=LoadU32(base,device+12720+i*sizeof(uint32_t))) { batch=false;break; }
    }
  }
  if (batch) return {0,0,int32_t(LoadU32(base,device+13172)),int32_t(LoadU32(base,device+13176))};
  const auto& surface=view.colors[0].handle?view.colors[0]:view.depth;
  return {0,0,int32_t(surface.width),int32_t(surface.height)};
}
}  // namespace scene_clear
