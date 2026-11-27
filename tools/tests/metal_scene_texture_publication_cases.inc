static void ExercisePublishedTexturePreparation(
    const std::shared_ptr<rex::ui::metal::MetalContext>& context, rex::memory::Memory& memory) {
  using namespace rex;using namespace rex::graphics;using namespace rex::graphics::gta4_metal;
  namespace scene=rex::graphics::gta4_native::scene;
  const auto flags=memory::kMemoryAllocationReserve|memory::kMemoryAllocationCommit;
  const auto permissions=memory::kMemoryProtectRead|memory::kMemoryProtectWrite;
  uint32_t backing=0;
  Check(memory.GetPhysicalHeap()->Alloc(1048576,4096,flags,permissions,false,&backing),
      "Published texture source allocation failed");
  GuestMemory guest(&memory);
  auto source=guest.Writable(backing,1048576,true);
  std::fill(source.begin(),source.end(),uint8_t{37});
  xenos::xe_gpu_texture_fetch_t fetch{};
  fetch.type=xenos::FetchConstantType::kTexture;fetch.format=xenos::TextureFormat::k_8_8_8_8;
  fetch.dimension=xenos::DataDimension::k2DOrStacked;fetch.base_address=backing>>12;
  fetch.pitch=2;fetch.size_2d.width=fetch.size_2d.height=15;
  fetch.swizzle=xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
  std::string error;
  {
    TexturePreparation preparation;
    const auto before=preparation.statistics();
    auto job=preparation.CaptureRequired(1,fetch,guest,false,error);
    Check(job && !job->complete && job->slices.empty(),
        "Required source capture performed decode before its consumer");
    const auto reserved=job->reserved;
    preparation.Clear();
    Check(preparation.statistics().pending_bytes==reserved,
        "Detached texture job lost its source/decoded byte reservation");
    Check(preparation.Wait(job,error),error);
    Check(preparation.statistics().pending_bytes==reserved,
        "Completed but unconsumed texture output was uncharged");
    job.reset();
    Check(preparation.statistics().pending_bytes==before.pending_bytes,
        "Released detached texture job leaked its byte reservation");
  }
  auto commands=[context->queue commandBuffer];
  auto result=[context->device newBufferWithLength:8192 options:MTLResourceStorageModeShared];
  Check(result!=nil,"Published texture readback allocation failed");
  auto budget=std::make_shared<scene::Budget>(1048576);
  std::shared_ptr<const FrameScene> published;
  {
    ResourceStore store(context,guest);store.BeginFrame();
    auto recorder=std::make_shared<SceneFrameRecording>(SceneFrameExecution{commands},budget);
    ScopedSceneFrameRecording scope(recorder);
    auto first=store.Texture(1,fetch,commands,[]{},error);
    Check(bool(first),error);
    store.RequireContentValidation(1);
    Check(store.Texture(1,fetch,commands,[]{},error)==first,
        "Published immutable source validation waited for or rebuilt its upload");
    std::fill(source.begin(),source.end(),uint8_t{83});
    store.Invalidate(1);
    auto second=store.Texture(1,fetch,commands,[]{},error);
    Check(second && second!=first,"New source content reused an old immutable image");
    const auto stats=store.preparation_statistics();
    Check(stats.ready==0 && stats.waited==0 && stats.staging_allocations==0,
        "Title texture capture waited for decode or prepared GPU upload storage");
    NativeBlitPass readback(SceneWorkKind::kReadback);
    readback.Readback(first->image,0,0,MTLOriginMake(0,0,0),MTLSizeMake(16,16,1),result,0,256,4096);
    readback.Readback(second->image,0,0,MTLOriginMake(0,0,0),MTLSizeMake(16,16,1),result,4096,256,4096);
    Check(readback.Submit(commands,error),error);
    published=recorder->Publish(ScenePublicationPoint::kReadback,1,error);
    Check(published && published->work.size()==3,"Texture work was not part of the owned publication");
    store.Clear();
  }
  std::fill(source.begin(),source.end(),uint8_t{0});
  memory.GetPhysicalHeap()->Release(backing);
  Check(RenderFrameScene(*published,SceneFrameExecution{commands},error),error);
  published.reset();
  [commands commit];[commands waitUntilCompleted];
  Check(commands.status==MTLCommandBufferStatusCompleted,
      commands.error?commands.error.localizedDescription.UTF8String:"Published texture GPU execution failed");
  const auto* actual=static_cast<const uint8_t*>(result.contents);
  for (size_t image=0;image<2;++image) for (size_t row=0;row<16;++row) for (size_t byte=0;byte<64;++byte)
    Check(actual[image*4096+row*256+byte]==(image?83:37),
        "Deferred texture decode consulted mutated or released producer memory");
  Check(budget->live()==0,"Consumed texture publication leaked native work ownership");
  std::puts("scene_texture_publication=passed capture_waits=0 producer_staging=0 source_released=true store_destroyed=true distinct_versions=true charged_jobs=true");
}
