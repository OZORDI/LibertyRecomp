namespace scene_test {
void IndependentFramePublication(const std::shared_ptr<ui::metal::MetalContext>& context) {
  using namespace rex::graphics::gta4_metal;
  std::string error;
  NSError* native_error=nil;
  NSString* source=@R"MSL(#include <metal_stdlib>
using namespace metal;
vertex float4 owned_frame_vs(uint index [[vertex_id]]) {
  const float2 positions[3]={float2(-1,-1),float2(3,-1),float2(-1,3)};
  return float4(positions[index],0,1);
}
fragment float4 owned_frame_ps(constant float4& color [[buffer(0)]]) {return color;}
)MSL";
  auto library=[context->device newLibraryWithSource:source options:nil error:&native_error];
  Check(library!=nil,native_error?native_error.localizedDescription.UTF8String:"frame shader");
  auto pd=[MTLRenderPipelineDescriptor new];
  pd.vertexFunction=[library newFunctionWithName:@"owned_frame_vs"];
  pd.fragmentFunction=[library newFunctionWithName:@"owned_frame_ps"];
  pd.colorAttachments[0].pixelFormat=MTLPixelFormatRGBA8Unorm;
  auto program=[context->device newRenderPipelineStateWithDescriptor:pd error:&native_error];
  Check(program!=nil,native_error?native_error.localizedDescription.UTF8String:"frame pipeline");
  auto td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
  td.storageMode=MTLStorageModePrivate;
  td.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead;
  auto image=[context->device newTextureWithDescriptor:td];
  auto snapshot=[context->device newTextureWithDescriptor:td];
  auto result=[context->device newBufferWithLength:8192 options:MTLResourceStorageModeShared];
  Check(image && snapshot && result,"independent frame resource allocation failed");
  auto commands=[context->queue commandBuffer];
  auto budget=std::make_shared<scene::Budget>(1048576);
  auto samples=std::make_shared<SceneGpuTiming::Result>();
  const auto timing=SceneGpuTiming::Create(commands,[samples](const auto& result){*samples=result;},error);
  Check(bool(timing),error);

  std::shared_ptr<const FrameScene> publication;
  {
    auto recorder=std::make_shared<SceneFrameRecording>(SceneFrameExecution{commands},budget);
    const ScopedSceneFrameRecording scope(recorder);
    const auto render=[&](const std::array<float,4>& color) {
      auto descriptor=[MTLRenderPassDescriptor renderPassDescriptor];
      descriptor.colorAttachments[0].texture=image;
      descriptor.colorAttachments[0].loadAction=MTLLoadActionClear;
      descriptor.colorAttachments[0].storeAction=MTLStoreActionStore;
      NativeRenderPass pass(descriptor);
      pass.pipeline=program;pass.fragment.BytesAt(color.data(),sizeof(color),0);
      pass.viewport=MTLViewport{0,0,16,16,0,1};pass.count=3;
      Check(pass.Submit(commands,error),error);
      descriptor.colorAttachments[0].texture=nil;
    };
    std::array<float,4> red{1,0,0,1};render(red);
    red={0,0,1,1}; // Published constants must not follow this producer mutation.
    NativeBlitPass first;
    first.CopyTexture(image,0,0,MTLOriginMake(0,0,0),MTLSizeMake(16,16,1),snapshot,0,0,MTLOriginMake(0,0,0));
    Check(first.Submit(commands,error),error);
    render({0,1,0,1});
    NativeBlitPass readback(SceneWorkKind::kReadback);
    readback.Readback(snapshot,0,0,MTLOriginMake(0,0,0),MTLSizeMake(16,16,1),result,0,256,4096);
    readback.Readback(image,0,0,MTLOriginMake(0,0,0),MTLSizeMake(16,16,1),result,4096,256,4096);
    Check(readback.Submit(commands,error),error);
    publication=recorder->Publish(ScenePublicationPoint::kPresent,17,error);
    Check(publication && publication->work.size()==4 &&
        publication->receipt->status==SceneFrameReceipt::Status::kPublished,
        "complete frame was not published independently of execution");
  }
  __weak id<MTLTexture> witness=image;
  image=nil;snapshot=nil;program=nil;library=nil;
  Check(witness!=nil && budget->live()!=0,"published frame lost its producer-independent ownership");
  auto wrong=[context->queue commandBuffer];
  Check(!RenderFrameScene(*publication,SceneFrameExecution{wrong},error),
      "owned frame was replayed on a foreign ordered submission");
  error.clear();
  Check(RenderFrameScene(*publication,SceneFrameExecution{commands,nullptr,nullptr,timing},error),error);
  Check(!RenderFrameScene(*publication,SceneFrameExecution{commands},error),
      "same frame publication executed twice");
  publication.reset();
  Check(budget->live()==0,"encoded native frame kept its consumed CPU records");
  [commands commit];[commands waitUntilCompleted];
  Check(commands.status==MTLCommandBufferStatusCompleted,
      commands.error?commands.error.localizedDescription.UTF8String:"independent frame GPU execution");
  Check(samples->completed && samples->samples.size()==6 && !samples->omitted &&
      samples->cpu_end>samples->cpu_begin && samples->gpu_end>samples->gpu_begin,
      "Native GPU stage timing omitted a pass or lost clock calibration");
  for (const auto& sample:samples->samples)
    Check(sample.begin && sample.end>=sample.begin && sample.end!=UINT64_MAX,
        "GPU stage timing returned an invalid timestamp");
  for (size_t frame=0;frame<2;++frame) for (size_t y=0;y<16;++y) for (size_t x=0;x<16;++x) {
    uint32_t pixel;
    std::memcpy(&pixel,static_cast<const uint8_t*>(result.contents)+frame*4096+y*256+x*4,sizeof(pixel));
    Check(pixel==(frame?0xFF00FF00u:0xFF0000FFu),
        "published render/copy/overwrite order or owned constants changed");
  }
  std::puts("scene_frame_publication=passed producer_destroyed=true owned_constants=true ordered_overwrite=true exact_once=true gpu_readback=true");
}
}
