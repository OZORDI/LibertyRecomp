#include "graphics/gta4_metal/material_binding.h"
#include "graphics/gta4_metal/resource_usage.h"
static void ExerciseReviewedResources(const std::shared_ptr<rex::ui::metal::MetalContext>& context,rex::memory::Memory& memory){
  using namespace rex;using namespace rex::graphics;using namespace gta4_metal;
  uint32_t backing=0;
  Check(memory.GetPhysicalHeap()->Alloc(1048576,4096,memory::kMemoryAllocationReserve|memory::kMemoryAllocationCommit,
      memory::kMemoryProtectRead|memory::kMemoryProtectWrite,false,&backing),"Reviewed texture allocation");
  GuestMemory guest(&memory);auto bytes=guest.Writable(backing,1048576,true);
  for(size_t i=0;i<bytes.size();++i)bytes[i]=uint8_t(i*29+17);
  xenos::xe_gpu_texture_fetch_t fetch{};fetch.type=xenos::FetchConstantType::kTexture;
  fetch.format=xenos::TextureFormat::k_8_8_8_8;fetch.dimension=xenos::DataDimension::k2DOrStacked;
  fetch.size_2d.width=fetch.size_2d.height=15;fetch.pitch=2;fetch.tiled=true;
  fetch.base_address=backing>>12;fetch.swizzle=xenos::XE_GPU_TEXTURE_SWIZZLE_RGBA;
  ResourceStore store(context,guest);store.BeginFrame();std::string error;
  auto commands=[context->queue commandBuffer];auto resource=store.Texture(1,fetch,commands,[]{},error);Check(bool(resource),error);
  Check(resource->image.usage==MTLTextureUsageShaderRead,"Asset texture requested unused writable/view capabilities");
  const auto expected=ReadPreparedImage(context,commands,resource->image);
  auto image=store.View(resource,fetch,error);auto sampler=store.Sampler(fetch,error,resource.get());
  Check(!store.FindMaterialBinding(1,fetch),"Unprepared material cache hit");
  Check(store.RememberMaterialBinding(1,fetch,resource,image,sampler)!=nullptr,"Failed to prepare immutable asset binding");
  for(size_t i=0;i<100;++i){const auto* hit=store.FindMaterialBinding(1,fetch);
    Check(hit&&hit->image==image&&hit->sampler==sampler&&hit->image_id==image.gpuResourceID._impl,"Cached material changed its GPU resource");}
  auto other_fetch=fetch;other_fetch.lod_bias=13;
  Check(!store.FindMaterialBinding(1,other_fetch),"Different fetch state reused prepared descriptors");
  store.Invalidate(1);Check(!store.FindMaterialBinding(1,fetch),"Dirty image kept a prepared material binding");
  commands=[context->queue commandBuffer];resource=store.Texture(1,fetch,commands,[]{},error);Check(bool(resource),error);
  ReadPreparedImage(context,commands,resource->image);
  image=store.View(resource,fetch,error);sampler=store.Sampler(fetch,error,resource.get());
  store.RememberMaterialBinding(1,fetch,resource,image,sampler);store.Release(1);
  Check(!store.FindMaterialBinding(1,fetch),"Released resource kept a borrowed material pointer");
  // A speculative decode survives a frame boundary only with the exact same
  // source bytes. A write without a notification across frames cannot use it.
  store.PrefetchTexture(2,fetch);const auto before=store.preparation_statistics().queued;
  store.BeginFrame();commands=[context->queue commandBuffer];auto retained=store.Texture(2,fetch,commands,[]{},error);Check(bool(retained),error);
  Check(ReadPreparedImage(context,commands,retained->image)==expected,"Cross-frame preparation changed pixels");
  Check(store.preparation_statistics().queued==before,"Frame boundary cancelled and requeued valid preparation");
  store.PrefetchTexture(3,fetch);store.BeginFrame();std::fill(bytes.begin(),bytes.end(),uint8_t{0});
  commands=[context->queue commandBuffer];auto current=store.Texture(3,fetch,commands,[]{},error);Check(bool(current),error);
  const auto changed=ReadPreparedImage(context,commands,current->image);
  Check(changed!=expected,"Stale cross-frame worker result overwrote new guest data");
  // Small mip/layer uploads in one command share a slab but not a byte range.
  TexturePreparation staging;auto one=[context->queue commandBuffer],two=[context->queue commandBuffer];
  auto a=staging.Staging(context->device,one,4096),b=staging.Staging(context->device,one,4096),c=staging.Staging(context->device,two,4096);
  Check(a&&b&&c&&a.buffer==b.buffer&&a.offset+4096<=b.offset&&a.buffer!=c.buffer,"Staging suballocation overlapped another live slice");
  std::memset(a.data,0x23,4096);std::memset(b.data,0x67,4096);std::memset(c.data,0xAB,4096);
  auto output=[context->device newBufferWithLength:12288 options:MTLResourceStorageModeShared];
  auto blit=[one blitCommandEncoder];[blit copyFromBuffer:a.buffer sourceOffset:a.offset toBuffer:output destinationOffset:0 size:4096];
  [blit copyFromBuffer:b.buffer sourceOffset:b.offset toBuffer:output destinationOffset:4096 size:4096];[blit endEncoding];
  blit=[two blitCommandEncoder];[blit copyFromBuffer:c.buffer sourceOffset:c.offset toBuffer:output destinationOffset:8192 size:4096];[blit endEncoding];
  [one commit];[two commit];[one waitUntilCompleted];[two waitUntilCompleted];
  Check(one.status==MTLCommandBufferStatusCompleted&&two.status==MTLCommandBufferStatusCompleted,"Staging GPU copy failed");
  for(size_t i=0;i<12288;++i)Check(static_cast<const uint8_t*>(output.contents)[i]==(i<4096?0x23:i<8192?0x67:0xAB),"GPU consumed recycled staging bytes");
  Check(staging.statistics().staging_allocations==2,"Mip slices allocated whole independent buffers");
  Check(NativeTextureUsage(true,true)&MTLTextureUsagePixelFormatView,"Depth stencil view permission removed");
  store.Clear();memory.GetPhysicalHeap()->Release(backing);
  std::printf("reviewed_resource_contracts=passed material_hits=100 frame_retention=true freshness=true staging_suballocation=true\n");
}
