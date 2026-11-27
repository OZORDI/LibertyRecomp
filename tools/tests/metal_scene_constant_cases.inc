void ExerciseOwnedConstantVersions(Fixture& f) {
  Check(f.renderer.ConfigureSceneLimits(16777216,2), "Constant observation limits rejected");
  ConfigureGeometryFixture(f);
  const auto surface=f.Surface(false,0);
  const auto texture=f.MakeTexture(false,false,xenos::Endian::k8in32);
  f.Bind(surface,{});
  const std::array<GeometryVertex,4> quad{GeometryCorner(-1,1),GeometryCorner(1,1),
      GeometryCorner(1,-1),GeometryCorner(-1,-1)};
  const std::array<float,4> full{1,1,1,1},changed{0.25f,0.5f,0.75f,1};
  DrawPrimitiveUpCommand draw{};draw.device=f.arena;
  draw.primitive_type=uint32_t(xenos::PrimitiveType::kQuadList);
  draw.vertex_count=uint32_t(quad.size());draw.stride=sizeof(GeometryVertex);
  draw.vertex_data=f.arena+32768;draw.vertex_data_size=sizeof(quad);
  const auto set_constants=[&](const auto& value) {
    for(size_t i=0;i<value.size();++i)
      f.Word(f.arena+0x1780+uint32_t(i*sizeof(float)),std::bit_cast<uint32_t>(value[i]));
  };
  f.Clear(1,{},0,0);SubmitGeometry(f,quad,draw.primitive_type,full);
  const auto initial=scene_test::Last(f);const auto uploads=f.renderer.statistics().scene_upload_bytes;
  f.Submit(draw);const auto repeated=scene_test::Last(f);
  Check(repeated->vertex_constants==initial->vertex_constants && repeated->pixel_constants==initial->pixel_constants,
      "Unchanged evaluated banks did not share their owned versions");
  Check(f.renderer.statistics().scene_upload_bytes==uploads,"Capture uploaded unsealed banks");
  CheckGeometryPixels(f,surface,texture,full,"owned bank reuse");
  for(unsigned boundary=0;boundary<3;++boundary) {
    SubmitGeometry(f,quad,draw.primitive_type,full);set_constants(changed);
    if(boundary==0){auto empty=draw;empty.vertex_count=0;f.Submit(empty);}
    else if(boundary==1)f.Clear(1,{},0,0);
    else{auto replay=draw;replay.dirty_state.words.fill(UINT64_MAX);f.Submit(replay);}
    f.Submit(draw);CheckGeometryPixels(f,surface,texture,changed,"effective constants across publication boundaries");
  }
  SubmitGeometry(f,quad,draw.primitive_type,full);
  const auto old=scene_test::Last(f);set_constants(changed);f.pending_constants={};f.Submit(draw);
  const auto updated=scene_test::Last(f);
  Check(updated->pixel_constants!=old->pixel_constants && scene_test::PixelConstants(*updated)==changed &&
      scene_test::PixelConstants(*old)==full,"Unreported guest mutation changed or reused a published bank");
  CheckGeometryPixels(f,surface,texture,changed,"exact snapshot of unreported write");
  SubmitGeometry(f,quad,draw.primitive_type,full);f.Submit(draw);
  CheckGeometryPixels(f,surface,texture,full,"restored exact source bank");
  std::puts("metal_owned_constant_pixels=passed dirty_mask_independent=true");
}
