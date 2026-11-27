// Included by the renderer GPU contract test. All draw/resolve/readback work
// below uses Renderer; cached-state installation is the native hook's helper.
namespace scene_test {
namespace capture = rex::graphics::gta4_native::scene;
using gta4::native_replay::CapturedDrawSnapshot;
using gta4::native_replay::CaptureDrawSnapshot;
using gta4::native_replay::ScopedReplayDrawState;

capture::Context ContextFor(const Fixture& f) {
  capture::Context c;
  c.device = f.arena; c.submitted_sequence = 1; c.instance_occurrence = 1;
  c.drawable = 11; c.model = 12; c.geometry = 13; c.material = 14;
  c.technique = 15; c.pass = 16; c.view = 17; c.matrix_source = 18;
  c.kind = capture::GeometryKind::kRigid; c.world_valid = c.camera_valid = 1;
  c.world = c.projection = c.inverse_view = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
  return c;
}
GpuPassOrigin Origin() {
  return {1, 31, GpuPassOriginSource::kVerifiedBoth, 20, 24, 28, 32};
}
void Constants(Fixture& f, const std::array<float, 4>& values) {
  for (size_t i = 0; i < values.size(); ++i)
    f.Word(f.arena + 0x1780 + uint32_t(i * sizeof(float)), std::bit_cast<uint32_t>(values[i]));
}
DrawPrimitiveUpCommand Geometry(Fixture& f) {
  const std::array<GeometryVertex, 4> quad{GeometryCorner(-1,1), GeometryCorner(1,1),
      GeometryCorner(1,-1), GeometryCorner(-1,-1)};
  DrawPrimitiveUpCommand d;
  d.device = f.arena; d.primitive_type = uint32_t(xenos::PrimitiveType::kQuadList);
  d.vertex_count = uint32_t(quad.size()); d.stride = sizeof(GeometryVertex);
  d.vertex_data = f.arena + 32768; d.vertex_data_size = sizeof(quad);
  const auto words = std::span(reinterpret_cast<const uint32_t*>(quad.data()), sizeof(quad)/sizeof(uint32_t));
  for (size_t i = 0; i < words.size(); ++i) f.Word(d.vertex_data + uint32_t(i*sizeof(uint32_t)), words[i]);
  return d;
}
template<class T> void Submit(Fixture& f, T d, const capture::Context& c, const GpuPassOrigin& origin) {
  const auto guest_dirty = f.guest.Writable(f.arena, sizeof(d.dirty_state));
  for (size_t i = 0; i < d.dirty_state.words.size(); ++i) {
    uint64_t word;
    std::memcpy(&word, guest_dirty.data()+i*sizeof(word), sizeof(word));
    d.dirty_state.words[i] |= __builtin_bswap64(word) | f.pending_constants.words[i];
  }
  std::memset(guest_dirty.data(), 0, guest_dirty.size()); f.pending_constants = {};
  const auto before = f.renderer.statistics().draws;
  Check(f.renderer.Submit(Bytes(d), f.error, nullptr, &origin, &c), f.error);
  Check(f.renderer.statistics().draws == before + 1, "Capture changed draw occurrence count");
}
std::shared_ptr<const capture::Packet> Last(Fixture& f) {
  const auto packets = f.renderer.scene_packets();
  Check(!packets.empty(), "A supported executed draw was not captured");
  return packets.back();
}
std::vector<uint8_t> BufferBytes(const std::shared_ptr<const capture::ResourceVersion>& v) {
  const auto buffer = std::dynamic_pointer_cast<const SceneBuffer>(v);
  Check(bool(buffer), "Captured buffer lost owned storage");
  if (buffer->bytes) return buffer->bytes->values;
  Check(buffer->buffer.contents != nullptr, "Captured GPU buffer lost its readable mapping");
  const auto* begin = static_cast<const uint8_t*>(buffer->buffer.contents);
  return {begin, begin+buffer->buffer.length};
}
std::array<float,4> PixelConstants(const capture::Packet& p) {
  std::array<float,4> result{};
  Check(p.pixel_constants && p.pixel_constants->values.size() == 0xE00, "Missing effective pixel bank");
  std::memcpy(result.data(), p.pixel_constants->values.data(), sizeof(result));
  return result;
}
void OwnershipAndEnvelope(Fixture& f) {
  std::array<uint8_t,4> source{1,2,3,4};
  auto budget = std::make_shared<capture::Budget>(sizeof(capture::Bytes)+source.size());
  auto first = capture::CopyBytes(budget, source);
  Check(first && capture::CopyBytes(budget, source, first) == first, "Unchanged byte version was copied");
  source.fill(9);
  Check(!capture::CopyBytes(budget, source, first), "Retained consumer escaped its byte budget");
  Check(first->values == std::vector<uint8_t>({1,2,3,4}), "Published source changed after mutation");
  std::thread reader([retained=std::move(first)]() mutable { retained.reset(); }); reader.join();
  Check(budget->live() == 0, "Consumer release did not retire the budget lease");
  Check(bool(capture::CopyBytes(budget, source)), "Admission failed after consumer completion");

  const auto expected = ContextFor(f);
  capture::current = {};
  {
    capture::Scope rigid(expected);
    { auto posed=expected; posed.kind=capture::GeometryKind::kPosed; capture::Scope nested(posed);
      Check(capture::current.kind == capture::GeometryKind::kPosed, "Nested pose lost classification"); }
    Check(capture::current == expected, "Nested model scope did not restore context");
  }
  Check(capture::current == capture::Context{}, "Execution context leaked between draws");
  const uint32_t payload = 123;
  std::array<uint8_t,8192> scene_bytes{}, origin_bytes{};
  const size_t scene_size = capture::Pack(scene_bytes, &payload, sizeof(payload), 456, expected);
  const auto expected_origin = Origin();
  const size_t total = PackGpuPassEnvelope(origin_bytes, scene_bytes.data(), scene_size,
      capture::kEnvelopeAbi, expected_origin);
  const void* command = origin_bytes.data(); size_t size = total; uint32_t abi = kGpuPassEnvelopeAbi;
  GpuPassOrigin origin; capture::Context context;
  Check(UnpackGpuPassEnvelope(command,size,abi,origin) && origin == expected_origin, "Execution provenance envelope changed");
  Check(capture::Unpack(command,size,abi,context) && context == expected && abi == 456 && size == sizeof(payload),
      "Owned model context envelope changed");
  Check(std::memcmp(command,&payload,sizeof(payload)) == 0, "Envelope changed the native command");
  command=scene_bytes.data(); size=scene_size-1;
  Check(!capture::Unpack(command,size,abi,context), "Truncated context envelope was accepted");
}

void TextureVersions(Fixture& f) {
  const auto source=f.MakeTexture(false,false,xenos::Endian::k8in32);
  auto guest=f.guest.Writable(source.fetch.base_address<<12,16384,true);
  std::memset(guest.data(),0x33,guest.size());
  ResourceStore resources(f.context,f.guest);
  SceneCapture capture_store(8388608,2);
  auto commands=[f.context->queue commandBuffer];
  auto first=resources.Texture(source.handle,source.fetch,commands,[]{},f.error);
  Check(bool(first),f.error);
  auto sampler=resources.Sampler(source.fetch,f.error,first.get());
  auto view=resources.View(first,source.fetch,f.error);
  Check(view && sampler,"Texture preparation did not produce a view and sampler");
  SceneDraw draw;
  draw.commands=commands;
  const VertexDeclaration declaration{};
  draw.context=ContextFor(f); draw.origin=Origin(); draw.device=f.arena; draw.declaration=&declaration;
  draw.default_vertex=[f.context->device newBufferWithLength:16 options:MTLResourceStorageModeShared];
  draw.fallbacks.fill(first->image); draw.fallback_sampler=sampler;
  draw.textures[0]={view,first->image,sampler,first->generation,first->content_serial,
      source.handle,std::bit_cast<std::array<uint32_t,6>>(source.fetch),true};
  const auto packet=capture_store.Capture(f.context->device,draw);
  Check(bool(packet),"Prepared immutable texture could not be retained");
  const auto retained=std::dynamic_pointer_cast<const SceneTexture>(packet->textures[0].resource);
  // Exact indexing must share one resource version even after many other live
  // content generations, without collapsing sampler or allocation identities.
  std::vector<std::shared_ptr<ScenePacket>> versions;
  for (uint64_t serial=1;serial<=96;++serial) {
    draw.textures[0].serial=serial;
    auto version=capture_store.Capture(f.context->device,draw);
    Check(bool(version),"Resource version indexing exhausted an unchanged allocation");
    Check(version->textures[0].resource!=packet->textures[0].resource,
        "Different texture content serials aliased one immutable version");
    versions.push_back(std::move(version));
  }
  draw.textures[0].serial=first->content_serial;
  auto same=capture_store.Capture(f.context->device,draw);
  Check(same && same->textures[0].resource==packet->textures[0].resource &&
      same->default_vertex==packet->default_vertex,"Exact resource key lost live version sharing");
  draw.context.allocations.textures[0].base.generation=7;
  auto next_allocation=capture_store.Capture(f.context->device,draw);
  Check(next_allocation && next_allocation->textures[0].resource!=packet->textures[0].resource,
      "Reused allocation generation inherited an earlier scene texture");
  draw.context.allocations.textures[0].base.generation=0;
  auto sd=[MTLSamplerDescriptor new];sd.minFilter=MTLSamplerMinMagFilterNearest;
  auto alternate=[f.context->device newSamplerStateWithDescriptor:sd];
  Check(alternate!=nil,"Sampler identity fixture unavailable");
  draw.textures[0].sampler=alternate;
  auto sampled=capture_store.Capture(f.context->device,draw);
  Check(sampled && sampled->textures[0].resource!=packet->textures[0].resource,
      "Sampler identity collapsed into an incompatible scene resource");
  draw.textures[0].sampler=sampler;
  versions.clear();same.reset();next_allocation.reset();sampled.reset();

  // The bounded index is an optimization, not the owner of live scene inputs.
  std::vector<std::shared_ptr<const capture::ResourceVersion>> leased_versions;
  constexpr size_t live_versions=5000;
  leased_versions.reserve(live_versions);
  for(size_t i=0;i<live_versions;++i) {
    draw.textures[0].serial=uint64_t(i)+1000;
    auto next=capture_store.Capture(f.context->device,draw);
    Check(bool(next),"Live version lookup capacity rejected owned source at "+std::to_string(i));
    leased_versions.push_back(next->textures[0].resource);
  }
  for(size_t i=0;i<leased_versions.size();++i) {
    const auto version=std::dynamic_pointer_cast<const SceneTexture>(leased_versions[i]);
    Check(version && version->storage==retained->storage && version->identity.content_version==uint64_t(i)+1000,
        "Index eviction revoked or changed a scene-owned texture version");
  }
  std::printf("scene_live_version_index=passed retained_versions=%zu live_bytes=%zu physical_storage_unchanged=true\n",
      live_versions,capture_store.budget()->live());
  draw.textures[0].serial=first->content_serial;

  draw.textures[0].immutable=false;
  Check(!capture_store.Capture(f.context->device,draw) &&
      capture_store.statistics().rejected[size_t(capture::Rejection::kMutableTexture)] == 1,
      "Writable sampled texture was admitted as immutable");
  draw.textures[0].immutable=true;
  std::memset(guest.data(),0x77,guest.size()); resources.Invalidate(source.handle);
  auto changed=resources.Texture(source.handle,source.fetch,commands,[]{},f.error);
  Check(changed && changed->generation != first->generation && changed->image != retained->storage,
      "Guest mutation overwrote a retained texture generation");
  resources.Release(source.handle);
  auto reused=resources.Texture(source.handle,source.fetch,commands,[]{},f.error);
  Check(reused && reused->generation != changed->generation,"Released texture name reused a host lifetime");
  resources.Clear(); capture_store.Clear();
  first.reset(); changed.reset(); reused.reset(); draw={}; view=nil; sampler=nil;
  // Complete all earlier uploads, then read the retained original, after both
  // resource caches have dropped their ownership and guest bytes have changed.
  const auto readback=[f.context->device newBufferWithLength:1024 options:MTLResourceStorageModeShared];
  const auto blit=[commands blitCommandEncoder];
  [blit copyFromTexture:retained->storage sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
      sourceSize:MTLSizeMake(16,16,1) toBuffer:readback destinationOffset:0 destinationBytesPerRow:64 destinationBytesPerImage:1024];
  [blit endEncoding]; [commands commit]; [commands waitUntilCompleted];
  Check(commands.status == MTLCommandBufferStatusCompleted,"Texture lifetime GPU readback failed");
  Check(packet->submission->completion.load(std::memory_order_acquire) == capture::Completion::kCompleted,
      "GPU input dependency was not completed");
  const auto* pixels=static_cast<const uint8_t*>(readback.contents);
  Check(std::all_of(pixels,pixels+1024,[](uint8_t value){return value==0x33;}),
      "Published texture changed after source mutation, release or address reuse");
}

std::vector<uint8_t> ReadColor(id<MTLTexture> image, const std::shared_ptr<rex::ui::metal::MetalContext>& context) {
  Check(image.width==16 && image.height==16 && image.pixelFormat==MTLPixelFormatRGBA8Unorm,
      "Unexpected isolated scene fixture extent/format");
  auto buffer=[context->device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
  auto commands=[context->queue commandBuffer]; auto blit=[commands blitCommandEncoder];
  [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
      sourceSize:MTLSizeMake(16,16,1) toBuffer:buffer destinationOffset:0
      destinationBytesPerRow:256 destinationBytesPerImage:4096];
  [blit endEncoding]; [commands commit]; [commands waitUntilCompleted];
  Check(commands.status==MTLCommandBufferStatusCompleted,"Isolated scene color readback failed");
  std::vector<uint8_t> result;
  for (size_t row=0;row<16;++row) {
    const auto first=static_cast<const uint8_t*>(buffer.contents)+row*256;
    result.insert(result.end(),first,first+64);
  }
  return result;
}
void ReplayOwned(const capture::Packet& packet, const std::shared_ptr<rex::ui::metal::MetalContext>& context,
    const std::vector<uint8_t>& expected) {
  const auto* metal=dynamic_cast<const ScenePacket*>(&packet);
  Check(metal,"Scene packet lost its pipeline realization");
  capture::ScenePublication publication;
  const auto owned=publication.Publish(packet); Check(bool(owned),"Owned scene records did not publish");
  auto descriptor=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
      width:16 height:16 mipmapped:NO];
  descriptor.storageMode=MTLStorageModePrivate;
  descriptor.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead;
  auto color=[context->device newTextureWithDescriptor:descriptor];
  descriptor.pixelFormat=MTLPixelFormatDepth32Float_Stencil8;
  auto depth=[context->device newTextureWithDescriptor:descriptor];
  auto pass=[MTLRenderPassDescriptor renderPassDescriptor];
  pass.colorAttachments[0].texture=color; pass.colorAttachments[0].loadAction=MTLLoadActionClear;
  pass.colorAttachments[0].storeAction=MTLStoreActionStore;
  pass.depthAttachment.texture=depth; pass.depthAttachment.loadAction=MTLLoadActionClear;
  pass.depthAttachment.storeAction=MTLStoreActionStore; pass.depthAttachment.clearDepth=1;
  pass.stencilAttachment.texture=depth; pass.stencilAttachment.loadAction=MTLLoadActionClear;
  pass.stencilAttachment.storeAction=MTLStoreActionStore;
  auto commands=[context->queue commandBuffer]; auto encoder=[commands renderCommandEncoderWithDescriptor:pass];
  rex::ui::metal::UploadArena arena; EncoderBindings bindings; bindings.Reset(true); std::string error;
  Check(EncodeSceneItem(*owned.item,*metal,context->device,encoder,arena,bindings,error)==capture::EncodeResult::kEncoded,error);
  [encoder endEncoding]; [commands commit]; [commands waitUntilCompleted];
  Check(commands.status==MTLCommandBufferStatusCompleted,"Owned scene encoder GPU execution failed");
  Check(ReadColor(color,context)==expected,"Isolated owned scene output differs from original execution");
  std::printf("scene_owned_replay=passed color_bytes=%zu source_renderer_destroyed=true\n",expected.size());
}
std::shared_ptr<const capture::Packet> Exercise(Fixture& f, std::vector<uint8_t>& expected) {
  OwnershipAndEnvelope(f);
  TextureVersions(f);
  Check(f.renderer.ConfigureSceneLimits(8388608,2), "Initial scene limits rejected");
  ConfigureGeometryFixture(f);
  const auto surface=f.Surface(false,0), depth=f.Surface(true,0);
  const auto output=f.MakeTexture(false,false,xenos::Endian::k8in32);
  f.Bind(surface,depth);
  using namespace rex::graphics::gta4_native::core;
  f.Word(f.arena+kDepthEnableOffset,1); f.Word(f.arena+kDepthStencilPackedOffset,0x74);
  f.Clear(0x31,{},0,0);
  auto draw=Geometry(f); auto context=ContextFor(f); auto origin=Origin();
  const std::array<float,4> full{1,1,1,1}, changed{0.25f,0.5f,0.75f,1};
  Constants(f,full); Submit(f,draw,context,origin);
  auto initial=Last(f);
  const auto original_up=BufferBytes(initial->streams[0].resource);
  const auto original_indices=BufferBytes(initial->indices);
  Check(initial->context == context && initial->origin == origin, "Effective execution provenance was lost");
  Check(initial->opaque && !initial->primary_gbuffer && initial->history_identity == 0,
      "Unproved main-view/history identity was promoted");
  Check(initial->topology == capture::Topology::kTriangle && initial->count == 6,
      "Captured geometry did not include quad conversion");
  Check(initial->vertex_constants->values.size() == 0x1000 && PixelConstants(*initial) == full,
      "Initial constant predecessor was omitted");
  Check(initial->colors[0].after_serial > initial->colors[0].before_serial &&
      initial->depth.after_serial > initial->depth.before_serial, "Draw segment was published before output bookkeeping");
  CheckGeometryPixels(f,surface,output,full,"captured original");
  Check(f.renderer.Finish(f.error),f.error);
  expected=ReadColor(std::dynamic_pointer_cast<const SceneTexture>(initial->colors[0].storage)->image,f.context);
  context.world.fill(9); context.projection.fill(9);
  Check(initial->context.world[0] == 1 && initial->context.projection[0] == 1,
      "Packet retained a mutable transform source");
  context=ContextFor(f);

  // Install exactly the same temporary guest banks as native cached replay.
  // The command forces a full refresh, just like PatchCachedDrawExecutionState.
  auto device=f.guest.Writable(f.arena,kGuestDeviceSize);
  Constants(f,changed); CapturedDrawSnapshot snapshot; CaptureDrawSnapshot(device.data(),snapshot);
  Constants(f,full); f.pending_constants={};
  std::shared_ptr<const capture::Packet> replay;
  {
    ScopedReplayDrawState applied(device.data(),snapshot);
    auto replay_draw=draw; replay_draw.dirty_state.words.fill(UINT64_MAX);
    context.cached_replay=1; context.command_list=36; context.replay_ordinal=1;
    ++origin.scope;
    Submit(f,replay_draw,context,origin); replay=Last(f);
    Check(PixelConstants(*replay) == changed, "Replay captured restored instead of applied constants");
  }
  Check(GuestWord(device,0x1780) == std::bit_cast<uint32_t>(full[0]), "Replay did not restore guest state");
  context.cached_replay=0; ++origin.scope; Submit(f,draw,context,origin);
  const auto restored=Last(f);
  Check(PixelConstants(*restored) == full && PixelConstants(*replay) == changed,
      "Replay restoration invalidated a published constant version");
  Check(restored->vertex_constants == initial->vertex_constants,
      "Unchanged full vertex version was not shared");
  CheckGeometryPixels(f,surface,output,full,"restored state after cached replay");
  Check(f.renderer.scene_packets().size() == 2 && f.renderer.scene_statistics().retired_observations != 0,
      "Observation queue did not enforce its packet bound");
  Check(!f.renderer.ConfigureSceneLimits(8388608,2), "Reconfiguration orphaned a retained budget");

  // Missing semantic hints do not require another renderer. Exact owned banks
  // still render; the scene preserves unproved pose/history and origin status.
  Constants(f,changed); context.kind=capture::GeometryKind::kPosed;
  Submit(f,draw,context,origin); CheckGeometryPixels(f,surface,output,changed,"unverified pose uses exact owned constants");
  context.kind=capture::GeometryKind::kRigid; origin.source=GpuPassOriginSource::kMismatch;
  f.Clear(0x31,{},0,0); Constants(f,full);
  Submit(f,draw,context,origin); CheckGeometryPixels(f,surface,output,full,"unattributed execution preserves ordered pixels");
  Check(f.renderer.scene_statistics().unverified_pose_items == 1 &&
      f.renderer.scene_statistics().unattributed_items == 1 && Last(f)->history_identity == 0,
      "Unproved semantic provenance was hidden or promoted to temporal history");

  // Repeated guest names get new immutable host conversions. Old packets keep
  // their original conversion across mutation, resource release and name reuse.
  origin=Origin(); ++context.instance_occurrence;
  const uint32_t handle=f.arena+f.next_header; f.next_header+=64;
  f.Word(handle,1); f.Word(handle+24,draw.vertex_data); f.Word(handle+28,draw.vertex_data_size|2u);
  SetVertexStreamCommand stream; stream.device=f.arena; stream.buffer=handle;
  stream.stride=sizeof(GeometryVertex); f.Submit(stream); f.Word(f.arena+12452,handle);
  DrawPrimitiveCommand buffered; buffered.device=f.arena;
  buffered.primitive_type=draw.primitive_type; buffered.vertex_count=draw.vertex_count;
  Submit(f,buffered,context,origin); const auto version=Last(f)->streams[0].resource;
  const auto original_buffer=BufferBytes(version);
  f.Word(draw.vertex_data+uint32_t(offsetof(GeometryVertex,color)),0);
  ResourceUnlockCommand unlock; unlock.resource=handle; f.Submit(unlock);
  Submit(f,buffered,context,origin); const auto changed_version=Last(f)->streams[0].resource;
  Check(version != changed_version && version->identity.host_version != changed_version->identity.host_version,
      "Changed source reused an immutable host version");
  ReleaseResourceCommand release; release.resource=handle; f.Submit(release);
  Geometry(f); Submit(f,buffered,context,origin);
  Check(Last(f)->streams[0].resource->identity.host_version != version->identity.host_version,
      "Released guest name was treated as the previous lifetime");
  Check(version->identity.allocation_generation == 0, "Host conversion impersonated an allocation generation");
  std::memset(f.guest.Writable(draw.vertex_data,draw.vertex_data_size).data(),0,draw.vertex_data_size);
  Check(f.renderer.Finish(f.error),f.error);
  Check(initial->submission->completion.load(std::memory_order_acquire) == capture::Completion::kCompleted,
      "Owned draw completion was confused with CPU publication");
  Check(BufferBytes(initial->streams[0].resource) == original_up && BufferBytes(initial->indices) == original_indices &&
      BufferBytes(version) == original_buffer, "Source mutation or frame completion revoked a published resource");
  const auto stats=f.renderer.scene_statistics();
  const auto encoded=f.renderer.statistics();
  Check(encoded.scene_draws == stats.captured && encoded.scene_draws == encoded.draws,
      "Admitted scene draws did not transfer exactly one execution");
  Check(stats.peak_retained_bytes <= 8388608 && stats.cached_replays == 1 && stats.resource_reuses != 0,
      "Capture budget, replay or version sharing counters are inconsistent");
  std::printf("scene_capture=passed captured=%llu replay=%llu copied=%llu snapshot_cpu_ns=%llu peak_retained=%zu\n",
      (unsigned long long)stats.captured,(unsigned long long)stats.cached_replays,
      (unsigned long long)stats.copied_bytes,(unsigned long long)stats.capture_ns,stats.peak_retained_bytes);
  DeviceCommand destroyed; destroyed.header={sizeof(destroyed),CommandType::kDeviceDestroyed}; destroyed.device=f.arena;
  f.Submit(destroyed);
  Check(f.renderer.scene_packets().empty() && initial->charge->owner->live() != 0,
      "Device retirement revoked an in-flight observation");
  return initial;
}
void ReferenceAdmissionAndResidency(Fixture& f) {
  constexpr size_t cpu_budget=262144;
  SceneCapture capture_store(cpu_budget,0);
  auto descriptor=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
      width:1024 height:1024 mipmapped:NO];
  descriptor.storageMode=MTLStorageModePrivate;
  descriptor.usage=MTLTextureUsageShaderRead|MTLTextureUsagePixelFormatView;
  auto image=[f.context->device newTextureWithDescriptor:descriptor];
  auto view=[image newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm];
  auto buffer=[f.context->device newBufferWithLength:16 options:MTLResourceStorageModeShared];
  auto sd=[MTLSamplerDescriptor new];sd.supportArgumentBuffers=YES;
  auto sampler=[f.context->device newSamplerStateWithDescriptor:sd];
  Check(image && view && buffer && sampler,"Residency fixture allocation failed");
  Check(image.allocatedSize>cpu_budget,"Residency fixture no longer exceeds CPU snapshot quota");
  SceneDraw draw;
  const VertexDeclaration declaration{};
  draw.commands=[f.context->queue commandBuffer];draw.declaration=&declaration;
  draw.device=f.arena;draw.context=ContextFor(f);draw.origin=Origin();
  draw.default_vertex=buffer;draw.fallbacks.fill(image);draw.fallback_sampler=sampler;
  draw.textures[0]={view,image,sampler,1,0,7,{},true};
  auto packet=capture_store.Capture(f.context->device,draw);
  Check(bool(packet),"Already admitted GPU allocation was charged as a new CPU snapshot");
  const auto statistics=capture_store.statistics();
  const size_t roots=image.allocatedSize+buffer.allocatedSize;
  Check(statistics.retained_bytes<=cpu_budget && statistics.referenced_gpu_bytes==roots &&
      statistics.peak_referenced_gpu_bytes==roots,"Aliased storage roots were charged more than once");
  capture_store.Clear();
  Check(capture_store.statistics().referenced_gpu_bytes==roots,
      "Clearing cache ownership erased externally retained GPU lifetime accounting");
  packet.reset();
  Check(capture_store.statistics().referenced_gpu_bytes==0,
      "Weak scene indexes kept an abandoned GPU allocation charged");
  [draw.commands commit];[draw.commands waitUntilCompleted];
  Check(draw.commands.status==MTLCommandBufferStatusCompleted,"Residency fixture submission failed");
  std::printf("scene_reference_admission=passed cpu_budget=%zu referenced_gpu=%zu alias_roots=2 retirement=true\n",
      cpu_budget,roots);
}

void ProductionOwnership(Fixture& f) {
  ConfigureGeometryFixture(f);
  const auto surface=f.Surface(false,0);
  const auto output=f.MakeTexture(false,false,xenos::Endian::k8in32);
  f.Bind(surface,{});f.Clear(1,{},0,0);
  auto draw=Geometry(f);Constants(f,{1,1,1,1});
  Submit(f,draw,ContextFor(f),Origin());
  Check(f.renderer.scene_packets().empty(),"Production retained a duplicate observation window");
  CheckGeometryPixels(f,surface,output,{1,1,1,1},"scene-owned production without observations");
  Check(f.renderer.Finish(f.error),f.error);
  const auto statistics=f.renderer.statistics();
  Check(statistics.scene_admitted==1 && statistics.scene_draws==1,
      "Removing observations changed executable scene ownership");
  std::puts("scene_production_ownership=passed observation_ring=absent draws=1");
}

void CompletedRetirement(Fixture& f) {
  Check(f.renderer.ConfigureSceneLimits(16777216,1), "Retirement fixture limits failed");
  ConfigureGeometryFixture(f);
  const auto surface=f.Surface(false,0);
  f.Bind(surface,{}); f.Clear(1,{},0,0);
  auto draw=Geometry(f); Constants(f,{1,1,1,1});
  Submit(f,draw,ContextFor(f),Origin());
  std::weak_ptr<const capture::ResourceVersion> earlier=Last(f)->streams[0].resource;
  Submit(f,draw,ContextFor(f),Origin());
  Check(!earlier.expired(), "Pending scene retired its input before GPU execution");
  Check(f.renderer.Finish(f.error),f.error);
  Check(earlier.expired(), "GPU completion left earlier scene capture budget pinned until a later Queue");
  const auto current=Last(f);
  Check(current->submission->completion.load(std::memory_order_acquire)==capture::Completion::kCompleted &&
      !BufferBytes(current->streams[0].resource).empty(),
      "Retirement revoked the explicitly retained observation");
  const auto statistics=f.renderer.statistics();
  Check(statistics.scene_admitted==2 && statistics.scene_draws==2,
      "Retirement changed admitted draw ownership");
  std::puts("scene_completion_retirement=passed capture_before_next_queue=true external_observation_preserved=true");
}

void Exhausted(Fixture& f) {
  Check(f.renderer.ConfigureSceneLimits(0,1),"Zero-budget configuration rejected");
  ConfigureGeometryFixture(f); const auto surface=f.Surface(false,0);
  const auto output=f.MakeTexture(false,false,xenos::Endian::k8in32);
  f.Bind(surface,{}); f.Clear(1,{},0,0);
  const auto draw=Geometry(f); Constants(f,{1,1,1,1});
  const auto context=ContextFor(f); const auto origin=Origin();
  Check(!f.renderer.Submit(Bytes(draw),f.error,nullptr,&origin,&context),
      "Unowned draw silently used a second renderer");
  Check(!f.error.empty() && f.renderer.statistics().scene_admitted==0 &&
      f.renderer.statistics().scene_draws==0 && f.renderer.statistics().draws==0 &&
      f.renderer.statistics().scene_pressure_waits==0 &&
      f.renderer.scene_statistics().attempted==2,
      "Exhausted admission lost its error, exceeded bounded retry or encoded a primitive");
  f.Submit(f.ResolveRequest(surface,output,false));
  const auto unchanged=f.Read(output);
  Check(std::all_of(unchanged.begin(),unchanged.end(),[](uint32_t value){return value==0;}),
      "Failed scene admission changed the cleared attachment");
  std::puts("scene_bounded_admission=passed explicit_failure=true alternate_renderer=false");
}
}  // namespace scene_test
