// Generated sub_822CFC00 closes these views without issuing a draw.
// Test the explicit producer, sample order, odd-edge crop, and source lifetime.
static void ExercisePostFxReduction(Fixture& f, bool tiled, bool odd) {
  const uint32_t extent=odd?33:32;
  auto content=f.Surface(false,0,extent,extent);
  auto view=f.Surface(false,2);
  // Deliberately unrelated placeholder placement; only the explicit edge owns pixels.
  view.address=0x000E0001;view.base=0x00420028;
  f.Word(view.handle+28,view.address);f.Word(view.handle+24,view.base);
  Check(IsPostFxDownsampleView(content,view),"Postfx relationship was not recognized");
  f.Bind(content,{});
  f.Clear(1,{1,1,1,1},0,0,{0,0,int32_t(extent),int32_t(extent)});
  for(uint32_t y=0;y<32;++y) for(uint32_t x=0;x<32;++x) {
    const float value=float(((x&1u)*2+(y&1u))*64)/255.0f;
    f.Clear(1,{value,value,value,1},0,0,{int32_t(x),int32_t(y),int32_t(x+1),int32_t(y+1)});
  }
  auto unrelated=f.Surface(false,0,extent,extent);
  unrelated.address=view.address;f.Word(unrelated.handle+28,unrelated.address);
  f.Bind(unrelated,{});f.Clear(1,{0,1,0,1},0,0,{0,0,int32_t(extent),int32_t(extent)});
  f.Bind(view,{});
  auto destination=f.MakeTexture(false,tiled,xenos::Endian::k8in32);
  auto resolve=f.ResolveRequest(view,destination,false);
  resolve.content_source=content;
  resolve.content_mapping=ResolveContentMapping::kPostFxDownsample2x2;
  constexpr std::array<uint32_t,7> expected{
      0xFF000000u,0xFF404040u,0xFF808080u,0xFFC0C0C0u,
      0xFF202020u,0xFFA0A0A0u,0xFF606060u};
  for(uint32_t selection=0;selection<expected.size();++selection) {
    resolve.flags=(selection+1u)<<4;
    f.Submit(resolve);
    for(uint32_t pixel:f.Read(destination))
      Check(pixel==expected[selection],"Explicit postfx reduction changed sample order or stretched an odd edge");
  }
  // The signed resolve exponent scales all channels, including alpha.
  resolve.flags=0xFC000070u;f.Submit(resolve);
  for(uint32_t pixel:f.Read(destination)) {
    if(pixel!=0x80303030u) std::fprintf(stderr,"postfx exponent pixel=%08X expected=%08X\n",pixel,0x80303030u);
    Check(pixel==0x80303030u,"Postfx reduction omitted the signed exponent");
  }
  auto corrupt=resolve;corrupt.content_source.width=31;
  Check(!f.renderer.Submit(Bytes(corrupt),f.error),"Mismatched reduction dimensions were accepted");
  corrupt=resolve;corrupt.content_mapping=ResolveContentMapping(99);
  Check(!f.renderer.Submit(Bytes(corrupt),f.error),"Unknown reduction mapping was accepted");
  ReleaseResourceCommand release{};release.resource=content.handle;f.Submit(release);
  Check(!f.renderer.Submit(Bytes(resolve),f.error),"Unrelated placement replaced a released postfx producer");
  std::printf("postfx_explicit_reduction=passed tiled=%u odd=%u samples=true crop=true exponent=true lifetime=true\n",tiled,odd);
}


static void ExercisePostFxFloatingReduction(Fixture& f,bool rgba,bool scaled) {
  auto content=f.Surface(false,0,33,33),view=f.Surface(false,2);
  content.format=view.format=rgba?0x1A2201BFu:0x2DA2ABA4u;
  f.Word(content.handle+40,content.format);f.Word(view.handle+40,view.format);
  if(scaled) {
    RegisterVirtualResourceCommand registration{};
    registration.resource=content.handle;registration.kind=VirtualResourceKind::kSurface;
    registration.guest_backing_width=registration.logical_width=33;
    registration.guest_backing_height=registration.logical_height=33;
    registration.physical_width=registration.physical_height=66;
    f.Submit(registration);
  }
  f.Bind(content,{});f.Clear(1,{1000,1000,1000,1},0,0,{0,0,33,33});
  for(uint32_t y=0;y<32;++y) for(uint32_t x=0;x<32;++x) {
    const float v=float(1+(x&1u)*2+(y&1u));
    f.Clear(1,{v,-v,v*2,1},0,0,{int32_t(x),int32_t(y),int32_t(x+1),int32_t(y+1)});
  }
  auto destination=f.MakeTexture(false,false,xenos::Endian::k8in16);
  destination.fetch.format=rgba?xenos::TextureFormat::k_16_16_16_16_FLOAT:xenos::TextureFormat::k_32_FLOAT;
  Check(TextureInfo::Prepare(destination.fetch,&destination.info),"Floating postfx fetch preparation");
  const auto words=std::bit_cast<std::array<uint32_t,6>>(destination.fetch);
  for(size_t i=0;i<words.size();++i)f.Word(destination.handle+28+uint32_t(i*sizeof(uint32_t)),words[i]);
  f.Bind(view,{});auto resolve=f.ResolveRequest(view,destination,false);
  resolve.content_mapping=ResolveContentMapping::kPostFxDownsample2x2;resolve.content_source=content;
  for(bool exponent:{false,true}) {
    resolve.flags=exponent?0xFC000070u:0x70u;f.Submit(resolve);
    TextureLockCommand lock{};lock.texture=destination.handle;TextureLockResult result{};
    Check(f.renderer.Execute(Bytes(lock),std::as_writable_bytes(std::span(&result,1)),f.error),f.error);
    Check(result.copied_to_guest,"Floating postfx did not publish its readback");
    uint32_t px=0,py=0;const auto address=destination.info.GetMipLocation(0,&px,&py,true);
    const auto extent=destination.info.GetMipExtent(0,true);const size_t bpp=rgba?8:4;
    const auto storage=f.guest.Read(address,16384,true);Check(storage.size()==16384,"Floating postfx backing");
    const float scale=exponent?0.5f:1.0f;
    const std::array<float,4> expected{2.5f*scale,-2.5f*scale,5.0f*scale,scale};
    for(uint32_t y=0;y<16;++y)for(uint32_t x=0;x<16;++x) {
      const size_t offset=(size_t(py+y)*extent.block_pitch_h+px+x)*bpp;
      std::array<uint8_t,8> bytes{};
      Check(offset<=storage.size() && bpp<=storage.size()-offset,"Floating postfx range");
      texture_conversion::CopySwapBlock(destination.info.endianness,bytes.data(),storage.data()+offset,bpp);
      if(rgba) {
        std::array<_Float16,4> values;std::memcpy(values.data(),bytes.data(),bpp);
        for(size_t i=0;i<values.size();++i) {
          if(float(values[i])!=expected[i])
            std::fprintf(stderr,"postfx float x=%u y=%u channel=%zu got=%g expected=%g exponent=%u scaled=%u\n",x,y,i,double(values[i]),double(expected[i]),exponent,scaled);
          Check(float(values[i])==expected[i],"RGBA16 postfx changed HDR values, signed channels, exponent, or odd crop");
        }
      } else {
        float value;std::memcpy(&value,bytes.data(),sizeof(value));
        Check(std::abs(value-expected[0])<0.000001f,"R32 luminance reduction changed its average");
      }
    }
  }
  std::printf("postfx_float_reduction=passed rgba=%u scaled=%u hdr=true signed=true odd_crop=true\n",rgba,scaled);
}
