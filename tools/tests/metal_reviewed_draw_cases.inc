void ExerciseReviewedDraws(Fixture& f){
  using namespace rex::graphics::gta4_native::core;
  ConfigureGeometryFixture(f);
  const auto color=f.Surface(false,0),depth=f.Surface(true,0),other=f.Surface(false,0);
  const auto output=f.MakeTexture(false,false,xenos::Endian::k8in32);
  const std::array<GeometryVertex,4> quad{GeometryCorner(-1,1),GeometryCorner(1,1),GeometryCorner(1,-1),GeometryCorner(-1,-1)};
  f.Bind(color,depth);f.Word(f.arena+kDepthEnableOffset,1);f.Word(f.arena+kDepthStencilPackedOffset,(7u<<4)|4u);
  f.Clear(0x31,{0,0,0,0},0,0);SubmitGeometry(f,quad,uint32_t(xenos::PrimitiveType::kQuadList),{1,1,1,1});
  SetShaderCommand bind{};bind.device=f.arena;bind.header={sizeof(bind),CommandType::kSetPixelShader};bind.shader=0;f.Submit(bind);
  f.Word(f.arena+kPackedColorWriteMaskOffset,0);
  const auto before=f.renderer.statistics();
  SubmitGeometry(f,quad,uint32_t(xenos::PrimitiveType::kQuadList),{0.25f,0.5f,0.75f,1});
  Check(f.renderer.statistics().skipped_pixel_constant_banks==before.skipped_pixel_constant_banks+1,"Depth-only draw still processed fragment constants");
  bind.shader=2;f.Submit(bind);f.Word(f.arena+kPackedColorWriteMaskOffset,0xF);
  DrawPrimitiveUpCommand draw{};draw.device=f.arena;draw.primitive_type=uint32_t(xenos::PrimitiveType::kQuadList);
  draw.vertex_count=4;draw.stride=sizeof(GeometryVertex);draw.vertex_data=f.arena+32768;draw.vertex_data_size=sizeof(quad);
  f.Submit(draw);CheckGeometryPixels(f,color,output,{0.25f,0.5f,0.75f,1},"fragment bank after a depth-only dirty draw");
  for(bool enabled:{false,true})for(bool bound_source:{false,true}){
    Check(rex::cvar::SetFlagByName("gta4_metal_exchange_resolve_clear",enabled?"true":"false"),"Resolve exchange option");
    const auto source=f.Surface(false,0),elsewhere=f.Surface(false,0);const auto destination=f.MakeTexture(false,false,xenos::Endian::k8in32);
    f.Bind(source,{});f.Clear(1,{1,0,0,1},0,0);
    if(!bound_source){f.Bind(elsewhere,{});f.Clear(1,{0,1,0,1},0,0);}
    auto resolve=f.ResolveRequest(source,destination,false);resolve.flags|=0x100u;
    resolve.clear_color_bits[2]=resolve.clear_color_bits[3]=std::bit_cast<uint32_t>(1.0f);
    const auto old=f.renderer.statistics();f.Submit(resolve);const auto next=f.renderer.statistics();
    Check(next.resolve_image_exchanges-old.resolve_image_exchanges==(enabled&&bound_source?1u:0u),"Resolve exchanged an image not owned by the mandatory clear");
    for(const auto pixel:f.Read(destination))Check(pixel==0xFF0000FFu,"Resolve exchange lost the pre-clear image");
    const auto cleared=f.MakeTexture(false,false,xenos::Endian::k8in32);f.Submit(f.ResolveRequest(bound_source?source:elsewhere,cleared,false));
    for(const auto pixel:f.Read(cleared))Check(pixel==0xFFFF0000u,"Resolve exchange changed clear side effects");
  }
  Check(rex::cvar::SetFlagByName("gta4_metal_exchange_resolve_clear","true"),"Restore resolve exchange setting");
  std::puts("reviewed_draw_contracts=passed fragment_bank_skipped=true dirty_state_preserved=true resolve_exchange=true");
}
