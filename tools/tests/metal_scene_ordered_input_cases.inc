// Exercises queue-owned GPU inputs without physical snapshots or a second
// primitive encoder. The shader uses the production direct-address table ABI.
namespace scene_test {
void OrderedInputs(const std::shared_ptr<ui::metal::MetalContext>& context) {
  using Shared = rex::graphics::gta4_native::core::SharedConstants;
  NSError* native_error=nil;
  NSString* source=@R"MSL(
    #include <metal_stdlib>
    using namespace metal;
    struct Push {device const float4* vertex_bank;device const float4* pixel_bank;device const ulong* shared;};
    struct Images {texture2d<float,access::read> image [[id(0)]];};
    vertex float4 scene_vertex(uint id [[vertex_id]]) {
      const float2 p[3]={float2(-1,-1),float2(3,-1),float2(-1,3)};
      return float4(p[id],0,1);
    }
    fragment float4 scene_pixel(constant Images& images [[buffer(0)]],constant Push& push [[buffer(8)]]) {
      device atomic_uint* count=(device atomic_uint*)push.shared[0];
      atomic_fetch_add_explicit(count,1,memory_order_relaxed);
      return images.image.read(uint2(0));
    }
  )MSL";
  auto library=[context->device newLibraryWithSource:source options:nil error:&native_error];
  Check(library!=nil,ui::metal::MetalError(native_error,"Ordered scene fixture library failed"));
  auto pd=[MTLRenderPipelineDescriptor new];
  pd.vertexFunction=[library newFunctionWithName:@"scene_vertex"];
  pd.fragmentFunction=[library newFunctionWithName:@"scene_pixel"];
  pd.colorAttachments[0].pixelFormat=MTLPixelFormatRGBA8Unorm;
  auto program=[context->device newRenderPipelineStateWithDescriptor:pd error:&native_error];
  Check(program!=nil,ui::metal::MetalError(native_error,"Ordered scene fixture pipeline failed"));
  auto dd=[MTLDepthStencilDescriptor new];dd.depthCompareFunction=MTLCompareFunctionAlways;
  auto depth=[context->device newDepthStencilStateWithDescriptor:dd];
  const auto texture=[&](NSUInteger extent) {
    auto descriptor=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:extent height:extent mipmapped:NO];
    descriptor.storageMode=MTLStorageModePrivate;
    descriptor.usage=MTLTextureUsageShaderRead|MTLTextureUsageRenderTarget|MTLTextureUsagePixelFormatView;
    return [context->device newTextureWithDescriptor:descriptor];
  };
  auto image=texture(16),unbound=texture(1);
  auto sampler_descriptor=[MTLSamplerDescriptor new];sampler_descriptor.supportArgumentBuffers=YES;
  auto sampler=[context->device newSamplerStateWithDescriptor:sampler_descriptor];
  auto defaults=[context->device newBufferWithLength:16 options:MTLResourceStorageModeShared];
  auto counter=[context->device newBufferWithLength:4 options:MTLResourceStorageModeShared];
  std::array<id<MTLBuffer>,2> visibility{
      [context->device newBufferWithLength:8 options:MTLResourceStorageModeShared],
      [context->device newBufferWithLength:8 options:MTLResourceStorageModeShared]};
  Check(image && unbound && sampler && defaults && counter && visibility[0] && visibility[1],
      "Ordered scene fixture allocations failed");
  std::memset(counter.contents,0,4);
  for(auto query:visibility)std::memset(query.contents,0,8);
  auto commands=[context->queue commandBuffer];
  const auto clear=[&](id<MTLTexture> target,MTLClearColor color) {
    auto pass=[MTLRenderPassDescriptor renderPassDescriptor];pass.colorAttachments[0].texture=target;
    pass.colorAttachments[0].loadAction=MTLLoadActionClear;pass.colorAttachments[0].storeAction=MTLStoreActionStore;
    pass.colorAttachments[0].clearColor=color;
    auto encoder=[commands renderCommandEncoderWithDescriptor:pass];
    Check(encoder!=nil,"Ordered source producer failed");[encoder endEncoding];
  };
  clear(image,MTLClearColorMake(1,0,0,1));clear(unbound,MTLClearColorMake(0,0,0,0));
  std::array<std::shared_ptr<SurfaceResource>,2> outputs;
  for(size_t i=0;i<outputs.size();++i) {
    outputs[i]=std::make_shared<SurfaceResource>();outputs[i]->image=texture(16);
    outputs[i]->descriptor.handle=uint32_t(i+1);outputs[i]->descriptor.width=outputs[i]->descriptor.height=16;
    outputs[i]->generation=i+1;
    Check(outputs[i]->image!=nil,"Ordered output allocation failed");
  }
  std::array<uint8_t,4096> vertex{};std::array<uint8_t,3584> pixel{};
  Shared shared{};const uint64_t address=counter.gpuAddress;
  std::memcpy(&shared,&address,sizeof(address));shared.modern_effects.cloud_mask_address=address;
  const VertexDeclaration declaration{};
  SceneDraw draw;draw.program=program;draw.depth_state=depth;draw.commands=commands;
  draw.pass_kind=capture::PassKind::kProcedural;draw.declaration=&declaration;
  draw.vertex_shader=1;draw.pixel_shader=2;draw.submission_serial=1;
  draw.count=3;draw.topology=capture::Topology::kTriangle;draw.guest_primitive=4;
  draw.default_vertex=defaults;draw.fallbacks.fill(unbound);draw.fallback_sampler=sampler;
  draw.vertex_constants=vertex;draw.pixel_constants=pixel;
  draw.shared_constants={reinterpret_cast<const uint8_t*>(&shared),sizeof(shared)};
  draw.viewport={0,0,16,16,0,1};draw.scissor_bounds={0,0,16,16};draw.fixed.cull_mode=0;
  draw.width=draw.height=draw.logical_width=draw.logical_height=16;draw.samples=1;draw.color_mask=1;
  draw.textures[0].image=draw.textures[0].storage=image;draw.textures[0].sampler=sampler;
  draw.textures[0].generation=1;draw.textures[0].serial=1;draw.textures[0].immutable=false;
  for(size_t heap=0;heap<4;++heap)draw.heaps[heap].fill(unbound.gpuResourceID._impl);
  draw.heaps[4].fill(sampler.gpuResourceID._impl);
  draw.storage_buffers[0]={counter,1,true};
  SceneCapture capture_store(8388608,2);SceneRenderer renderer;
  ui::metal::UploadArena arena;std::string error;uint64_t serial=1;
  std::array<std::shared_ptr<ScenePacket>,2> packets;
  for(size_t i=0;i<packets.size();++i) {
    draw.occurrence=i+1;draw.colors[0]=outputs[i];draw.visibility=visibility[i];
    if(i) {
      Check(renderer.Boundary(capture::Boundary::kClear,error),error);
      clear(image,MTLClearColorMake(0,1,0,1));draw.textures[0].serial=++serial;
      draw.storage_buffers[0].before=packets[0]->storage_buffers[0].after_serial;
    }
    Check(!capture_store.Capture(context->device,draw),"Mutable inputs were advertised as independent immutable snapshots");
    auto packet=capture_store.Capture(context->device,draw,SceneCaptureMode::kOrderedSubmission);
    Check(packet && packet->ordered_inputs,"Queue-owned input publication failed");
    const auto version=capture::PlanOutputVersions(*packet,serial,1,false,0);
    Check(bool(version),"Ordered output versions failed");
    if(!i) {
      auto other=[context->queue commandBuffer];
      Check(renderer.Queue(*packet,other,arena,error)==SceneAdmission::kRejected,
          "Queue-owned input escaped into an unrelated command buffer");
      capture::ScenePublication publication;const auto item=publication.Publish(*packet);
      Check(bool(item),"Ordered test packet lost its owned records");
      PreparedSceneDraw prepared; SceneUploadStatistics uploads;
      ConstantUploadCache<ui::metal::UploadSlice> upload_cache(0);
      Check(!PrepareSceneItem(*item.item,*packet,context->device,arena,upload_cache,uploads,prepared,error),
          "Queue-owned input could be replayed after its source changes");
    }
    error.clear();Check(renderer.Queue(*packet,commands,arena,error)==SceneAdmission::kAccepted,error);
    serial=*version;packet->native_owned=true;packets[i]=packet;capture_store.Publish(std::move(packet));
    Check(renderer.ReferencesTexture(image),"Pending sampled-image dependency was not registered");
    Check(!renderer.ReferencesTexture(outputs[1-i]->image),"Unreferenced output became an alias dependency");
  }
  Check(renderer.Boundary(capture::Boundary::kReadback,error),error);
  const auto stats=renderer.statistics();
  Check(stats.admitted==2 && stats.encoded==2 && stats.render_passes==2,
      "Ordered producers lost or duplicated scene work");
  std::array<id<MTLBuffer>,2> readbacks;
  auto blit=[commands blitCommandEncoder];
  for(size_t i=0;i<outputs.size();++i) {
    readbacks[i]=[context->device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    [blit copyFromTexture:outputs[i]->image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
        sourceSize:MTLSizeMake(16,16,1) toBuffer:readbacks[i] destinationOffset:0
        destinationBytesPerRow:256 destinationBytesPerImage:4096];
  }
  [blit endEncoding];
  const auto budget=capture_store.budget();packets={};capture_store.Clear();draw={};outputs={};image=nil;unbound=nil;
  Check(budget->live()!=0,"Pending GPU submission lost its resource charges");
  [commands commit];[commands waitUntilCompleted];
  Check(commands.status==MTLCommandBufferStatusCompleted,ui::metal::MetalError(commands.error,"Ordered scene GPU execution failed"));
  for(size_t i=0;i<readbacks.size();++i)for(size_t row=0;row<16;++row)for(size_t column=0;column<16;++column) {
    uint32_t value=0;std::memcpy(&value,static_cast<const uint8_t*>(readbacks[i].contents)+row*256+column*4,4);
    if (value!=(i?0xFF00FF00u:0xFF0000FFu)) {
      uint32_t writes=0;std::memcpy(&writes,counter.contents,sizeof(writes));
      std::fprintf(stderr,"ordered mismatch output=%zu row=%zu col=%zu actual=%08X writes=%u\n",i,row,column,value,writes);
    }
    Check(value==(i?0xFF00FF00u:0xFF0000FFu),"A source overwrite changed an earlier scene's sampled result");
  }
  uint32_t writes=0;std::memcpy(&writes,counter.contents,sizeof(writes));
  Check(writes==512,"Scene shader-buffer writes lost ordering or executed twice");
  for(auto query:visibility) {
    uint64_t samples=0;std::memcpy(&samples,query.contents,sizeof(samples));
    Check(samples==256,"Scene-owned visibility query did not count actual primitive coverage");
  }
  Check(renderer.Boundary(capture::Boundary::kSubmission,error),error);
  commands=nil;
  Check(budget->live()==0,"Completed scene held input allocations after its final consumers retired");
  std::puts("scene_ordered_inputs=passed mutable_texture=true source_overwrite=true storage_writes=512 queries=2 foreign_submission_rejected=true retired=true");
}
}  // namespace scene_test
