// Exact source revalidation is separate from an observed write or lifetime
// change. Unused bindings must not invalidate the whole material cache.
static void ExerciseSceneContentValidation(
    const std::shared_ptr<rex::ui::metal::MetalContext>& context, rex::memory::Memory& memory) {
  using namespace rex;
  using namespace rex::graphics;
  using namespace rex::graphics::gta4_metal;
  uint32_t backing=0;
  Check(memory.GetPhysicalHeap()->Alloc(1048576,4096,
      memory::kMemoryAllocationReserve|memory::kMemoryAllocationCommit,
      memory::kMemoryProtectRead|memory::kMemoryProtectWrite,false,&backing),
      "Scene validation source allocation failed");
  GuestMemory guest(&memory);
  auto bytes=guest.Writable(backing,1048576,true);
  for(size_t i=0;i<bytes.size();++i)bytes[i]=uint8_t(i*29+17);
  xenos::xe_gpu_texture_fetch_t fetch{};
  fetch.type=xenos::FetchConstantType::kTexture;
  fetch.format=xenos::TextureFormat::k_8_8_8_8;
  fetch.dimension=xenos::DataDimension::k2DOrStacked;
  fetch.size_2d.width=fetch.size_2d.height=15;fetch.pitch=2;fetch.tiled=true;
  fetch.base_address=backing>>12;fetch.swizzle=xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
  ResourceStore store(context,guest);store.BeginFrame();std::string error;
  store.PrefetchTexture(1,fetch);store.PrefetchTexture(17,fetch);
  auto commands=[context->queue commandBuffer];
  auto original=store.Texture(1,fetch,commands,[]{},error);
  auto other=store.Texture(17,fetch,commands,[]{},error);
  Check(original&&other,error);
  const auto expected=ReadPreparedImage(context,commands,original->image);
  const auto remember=[&](uint32_t handle,const std::shared_ptr<TextureResource>& texture) {
    auto image=store.View(texture,fetch,error);
    auto sampler=store.Sampler(fetch,error,texture.get());
    Check(store.RememberMaterialBinding(handle,fetch,texture,image,sampler)!=nullptr,
        "Scene validation material preparation failed");
  };
  remember(1,original);remember(17,other);
  const auto queued_before=store.preparation_statistics().queued;
  size_t boundaries=0;
  commands=[context->queue commandBuffer];
  for(size_t i=0;i<64;++i) {
    store.RequireContentValidation(1);
    Check(!store.FindMaterialBinding(1,fetch),
        "Pending source validation used a borrowed descriptor without checking bytes");
    Check(store.FindMaterialBinding(17,fetch)!=nullptr,
        "An unrelated texture lost its valid material binding");
    store.PrefetchTexture(1,fetch);
    const auto checked=store.Texture(1,fetch,commands,[&]{++boundaries;},error);
    Check(checked==original&&boundaries==0,
        "Unchanged scene texture was allocated or interrupted its render batch");
    Check(store.FindMaterialBinding(1,fetch)!=nullptr,
        "Exact source validation unnecessarily destroyed immutable descriptor state");
  }
  Check(store.preparation_statistics().queued==queued_before,
      "Unchanged scene sources launched redundant decode jobs");
  [commands commit];[commands waitUntilCompleted];
  Check(commands.status==MTLCommandBufferStatusCompleted,"Empty validation submission failed");
  // A real source change remains visible immediately. The old owned image
  // survives both replacement and cache removal with its exact original bytes.
  bytes[0]^=255;
  store.RequireContentValidation(1);
  store.PrefetchTexture(1,fetch);
  commands=[context->queue commandBuffer];
  const auto changed=store.Texture(1,fetch,commands,[&]{++boundaries;},error);
  Check(changed&&changed->generation!=original->generation&&changed->image!=original->image,
      "Source mutation reused a stale immutable scene resource");
  Check(ReadPreparedImage(context,commands,changed->image)!=expected,
      "Exact source mutation did not reach the GPU image");
  Check(boundaries!=0,"Changed texture did not preserve its upload ordering boundary");
  // Speculation and consumption can come from different material occurrences
  // in the same frame. A pending decode must not hide a later source edit.
  store.PrefetchTexture(23,fetch);
  bytes[0]^=255;
  SourceMemory owned;
  SourceMemoryCache source_cache(2097152);
  Check(owned.Capture(guest,source_cache,backing,bytes.size(),true,error),error);
  commands=[context->queue commandBuffer];
  {
    ScopedSourceMemory scope(owned);
    const auto same_frame=store.Texture(23,fetch,commands,[]{},error);
    Check(same_frame && ReadPreparedImage(context,commands,same_frame->image)==expected,
        "Same-frame prefetch hid a material texture edit");
  }
  bytes[0]^=255;
  store.Release(23);
  store.Release(1);store.Release(17);
  Check(ReadPreparedImage(context,[context->queue commandBuffer],original->image)==expected,
      "Published texture changed after mutation and named-cache release");

  // Exercise the entry policy independently of GPU allocation: many tiny
  // snapshots fit the unchanged source-byte budget and must remain reusable.
  TexturePreparation snapshots;
  constexpr uint32_t count=80,source_bytes=64;
  for(uint32_t i=0;i<count;++i) {
    TexturePreparation::Mip mip;mip.address=backing+i*source_bytes;
    auto source=guest.Read(mip.address,source_bytes,true);
    mip.source.assign(source.begin(),source.end());
    std::vector<TexturePreparation::Mip> mips;mips.push_back(std::move(mip));
    snapshots.RememberPublished(i+1,fetch,std::move(mips));
  }
  for(uint32_t i=0;i<count;++i)
    Check(snapshots.MatchesPublished(i+1,fetch,guest),
        "Tiny owned source snapshots were evicted at the old 32-handle limit");
  Check(snapshots.statistics().published_source_bytes==size_t(count)*source_bytes &&
      snapshots.statistics().published_source_bytes<=TexturePreparation::kPublishedSourceBudget,
      "Published source cache exceeded or misreported its byte budget");
  bytes[0]^=255;
  Check(!snapshots.MatchesPublished(1,fetch,guest),
      "Larger source index disabled exact byte verification");
  snapshots.Clear();store.Clear();memory.GetPhysicalHeap()->Release(backing);
  std::printf("scene_resource_validation=passed repeated_checks=64 unchanged_uploads=0 unchanged_batch_breaks=0 unrelated_bindings_preserved=true source_mutation=true retained_images=true small_snapshots=80\n");
}
