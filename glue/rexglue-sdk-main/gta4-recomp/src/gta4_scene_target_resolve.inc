// grc render-target wrapper resolve (generated .66, sub_828DA540). A wrapper
// supplies the logical extent, active face, atlas offset and clear contract.
namespace scene_target {
struct Resolve {
  uint32_t texture = 0, device = 0, flags = 0, slice = 0, caller = 0, stencil = 0;
  ResolveRectangle extent{};
  std::optional<ResolvePoint> point;
  std::optional<std::array<uint32_t,4>> color;
  double depth = 0;
};
std::optional<Resolve> Evaluate(uint8_t* base,uint32_t wrapper,uint32_t clear,
                                uint32_t slot,uint32_t face) {
  Resolve pass;
  pass.texture=LoadU32(base,wrapper+72);
  if (!pass.texture) return {};
  pass.extent.right=LoadU16(base,wrapper+52); pass.extent.bottom=LoadU16(base,wrapper+54);
  const auto type=LoadU32(base,wrapper+20);
  const bool depth_target=type==2 || type==5;
  if (int32_t(LoadU32(base,wrapper+40))>1) {
    const auto table=LoadU32(base,wrapper+(depth_target?32:24));
    const auto point=LoadU32(base,table+face*sizeof(uint32_t))+12u;
    if (point) pass.point=ResolvePoint{int32_t(LoadU32(base,point)),int32_t(LoadU32(base,point+4))};
  }
  pass.device=LoadU32(base,kDeferredDeviceGlobal);
  if (depth_target) {
    pass.flags=20;
    pass.caller=type==2 ? (clear?0x828DA61C:0x828DA65C) : (clear?0x828DA708:0x828DA748);
  } else {
    pass.flags=LoadU32(base,0x82B0D788u+slot*sizeof(uint32_t));
    pass.slice=LoadU32(base,wrapper+68);
    pass.caller=clear?0x828DA898:0x828DA8E0;
  }
  if (!clear) {
    pass.depth=std::bit_cast<float>(LoadU32(base,kRetailNullClearColorGlobal));
    return pass;
  }
  if (LoadU8(base,clear+21)) pass.flags|=0x200;
  float depth=std::bit_cast<float>(LoadU32(base,clear));
  if (LoadU32(base,0x82B0B494)==0x1A220197)
    depth=std::bit_cast<float>(LoadU32(base,0x82000D48))-depth;
  pass.depth=depth;
  pass.stencil=LoadU32(base,clear+12);
  if (!depth_target) {
    if (LoadU8(base,clear+20)) pass.flags|=0x100;
    pass.flags|=LoadU32(base,clear+16)<<26;
    const uint32_t packed=LoadU32(base,clear+8);
    const float scale=std::bit_cast<float>(LoadU32(base,0x820BEF94));
    auto& color=pass.color.emplace();
    constexpr std::array<unsigned,4> shifts{16,8,0,24};
    for (size_t i=0;i<shifts.size();++i) color[i]=std::bit_cast<uint32_t>(float((packed>>shifts[i])&255)*scale);
  }
  return pass;
}
}  // namespace scene_target
