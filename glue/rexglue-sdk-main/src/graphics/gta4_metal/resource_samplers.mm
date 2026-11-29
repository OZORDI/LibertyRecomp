#include "resource_state.h"
#include "../gta4_native/texture_filtering_policy.h"
#include "../gta4_native/anisotropic_filtering_policy.h"
#include <rex/cvar.h>
#include <rex/graphics/pipeline/texture/util.h>
#include <array>
#include <bit>
#include <cstring>
#include <chrono>

namespace rex::graphics::gta4_metal {
namespace {
MTLSamplerAddressMode Address(xenos::ClampMode mode) {
  switch(mode) {
    case xenos::ClampMode::kRepeat: return MTLSamplerAddressModeRepeat;
    case xenos::ClampMode::kMirroredRepeat: return MTLSamplerAddressModeMirrorRepeat;
    case xenos::ClampMode::kClampToBorder: return MTLSamplerAddressModeClampToBorderColor;
    case xenos::ClampMode::kMirrorClampToEdge:
    case xenos::ClampMode::kMirrorClampToHalfway:
    case xenos::ClampMode::kMirrorClampToBorder: return MTLSamplerAddressModeMirrorClampToEdge;
    default: return MTLSamplerAddressModeClampToEdge;
  }
}
}
void ResourceStore::BeginFrame(uint64_t now_ns) {
  if (!now_ns) now_ns=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
  state_->frame_time_ns=std::max(state_->frame_time_ns,now_ns);
  state_->TrimTextureCache();
  state_->preparation->BeginFrame(); // Revalidate retained immutable jobs at their next consumption.
  const auto fonts=rex::cvar::Query<bool>("gta4_native_vector_fonts");
  const auto filtering=rex::cvar::GetFlagByName("gta4_texture_filtering");
  const auto anisotropy=rex::cvar::GetFlagByName("gta4_anisotropic_filtering");
  if(fonts!=state_->vector_fonts||filtering!=state_->filtering||anisotropy!=state_->anisotropy)state_->InvalidateBindings();
  state_->vector_fonts = rex::cvar::Query<bool>("gta4_native_vector_fonts");
  state_->filtering=rex::cvar::GetFlagByName("gta4_texture_filtering");
  state_->anisotropy=rex::cvar::GetFlagByName("gta4_anisotropic_filtering");
}

id<MTLSamplerState> ResourceStore::Sampler(const xenos::xe_gpu_texture_fetch_t& fetch,
    std::string& error,const TextureResource* texture) {
  @autoreleasepool {
    error.clear();
    xenos::ClampMode u,v,w; texture_util::GetClampModesForDimension(fetch,u,v,w);
    auto normalize=[](xenos::TextureFilter filter) {return filter==xenos::TextureFilter::kUseFetchConst ? xenos::TextureFilter::kPoint : filter;};
    gta4_native::MaterialAnisotropicFilterState state{normalize(fetch.min_filter),normalize(fetch.mag_filter),
        normalize(fetch.mip_filter),fetch.aniso_filter==xenos::AnisoFilter::kUseFetchConst ? xenos::AnisoFilter::kDisabled : fetch.aniso_filter};
    uint32_t minimum=0,maximum=0;
    texture_util::GetSubresourcesFromFetchConstant(fetch,nullptr,nullptr,nullptr,nullptr,nullptr,&minimum,&maximum);
    if(state.mip_filter==xenos::TextureFilter::kBaseMap) maximum=minimum;
    if(texture) {
      minimum=std::min(minimum,uint32_t(texture->image.mipmapLevelCount-1));
      maximum=std::clamp(maximum,minimum,uint32_t(texture->image.mipmapLevelCount-1));
    }
    const bool material=texture && !texture->gpu_produced && texture->image.mipmapLevelCount>1 &&
        state.mip_filter!=xenos::TextureFilter::kBaseMap;
    const auto filtered=gta4_native::ApplyMaterialTextureFiltering({state.min_filter,state.mag_filter,state.mip_filter},state_->filtering,material);
    state.min_filter=filtered.min_filter; state.mag_filter=filtered.mag_filter; state.mip_filter=filtered.mip_filter;
    // Title-bound single-level textures (mip range 0..0; about a third of street
    // materials) still benefit from anisotropic sampling at grazing angles. Only
    // admit those the title already samples linearly, so deliberately
    // point-sampled lookups keep their exact taps.
    const bool single_level_linear=texture && !texture->gpu_produced && !texture->font_replacement &&
        texture->image.mipmapLevelCount==1 && state.min_filter==xenos::TextureFilter::kLinear &&
        state.mag_filter==xenos::TextureFilter::kLinear;
    state=gta4_native::ApplyMaterialAnisotropicFiltering(state,state_->anisotropy,material||single_level_linear);
    if (texture && texture->font_replacement) {
      state.min_filter = state.mag_filter = state.mip_filter = xenos::TextureFilter::kLinear;
      state.aniso_filter = xenos::AnisoFilter::kDisabled;
      minimum = 0; maximum = uint32_t(texture->image.mipmapLevelCount - 1);
    }
    const bool border=xenos::ClampModeUsesBorder(u)||xenos::ClampModeUsesBorder(v)||xenos::ClampModeUsesBorder(w);
    const uint32_t white=border && fetch.border_color==xenos::BorderColor::k_ABGR_White;
    const uint32_t anisotropy=state.aniso_filter==xenos::AnisoFilter::kDisabled ? 1 :
        1u<<std::min(4u,uint32_t(state.aniso_filter)-1u);
    const std::array<uint32_t,10> words{uint32_t(Address(u)),uint32_t(Address(v)),uint32_t(Address(w)),
        uint32_t(state.min_filter),uint32_t(state.mag_filter),uint32_t(state.mip_filter),minimum,maximum,white,anisotropy};
    const SamplerKey key{words};
    if(const auto found=state_->samplers.find(key);found!=state_->samplers.end()) return found->second;
    // Retain the finite working set for this session. Samplers referenced only
    // through argument buffers are not inferred from a buffer's raw bytes.
    if(state_->samplers.size()>=4096) {error="Metal sampler working set exceeds its bound"; return nil;}
    auto descriptor=[MTLSamplerDescriptor new];
    descriptor.supportArgumentBuffers=YES;
    descriptor.sAddressMode=Address(u); descriptor.tAddressMode=Address(v); descriptor.rAddressMode=Address(w);
    descriptor.minFilter=state.min_filter==xenos::TextureFilter::kLinear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    descriptor.magFilter=state.mag_filter==xenos::TextureFilter::kLinear ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    descriptor.mipFilter=state.mip_filter==xenos::TextureFilter::kLinear ? MTLSamplerMipFilterLinear : MTLSamplerMipFilterNearest;
    descriptor.lodMinClamp=minimum; descriptor.lodMaxClamp=maximum;
    descriptor.maxAnisotropy=anisotropy;
    descriptor.borderColor=white ? MTLSamplerBorderColorOpaqueWhite : MTLSamplerBorderColorTransparentBlack;
    auto sampler=[state_->context->device newSamplerStateWithDescriptor:descriptor];
    if(!sampler) {error="Metal sampler allocation failed"; return nil;}
    state_->samplers.emplace(key,sampler); return sampler;
  }
}

const MaterialBinding* ResourceStore::FindMaterialBinding(uint32_t handle,const xenos::xe_gpu_texture_fetch_t& fetch){
  // A scene source awaiting exact validation cannot use the descriptor fast
  // path, but other immutable resources keep their valid cache entries.
  if(state_->dirty.contains(handle)){++state_->material_misses;return nullptr;}
  const auto words=std::bit_cast<std::array<uint32_t,6>>(fetch);
  // Four adjacent candidates tolerate ordinary handle alignment without an
  // allocation or a full material/sampler decode on a recurring asset bind.
  using S=ResourceStore::State;
  const size_t home=S::MaterialBindingHome(handle);
  for(size_t i=0;i<S::kMaterialBindingProbe;++i){
    auto& b=state_->material_bindings[S::MaterialBindingSlot(home,i)];
    if(b.handle!=handle)continue;
    if(b.epoch==state_->binding_epoch&&b.fetch==words){
      state_->TouchTexture(*b.resource);b.resource->use_serial=++state_->serial;
      ++state_->material_hits;return &b;
    }
    break;
  }
  ++state_->material_misses;return nullptr;
}
const MaterialBinding* ResourceStore::RememberMaterialBinding(uint32_t handle,const xenos::xe_gpu_texture_fetch_t& fetch,
    const std::shared_ptr<TextureResource>& resource,id<MTLTexture> image,id<MTLSamplerState> sampler){
  if(!resource||resource->gpu_produced||state_->virtuals.Find(handle)||state_->reflections.contains(handle)||!image||!sampler)return nullptr;
  const auto found=state_->textures.find(handle);
  if(found==state_->textures.end()||found->second!=resource||state_->dirty.contains(handle))return nullptr;
  // Reuse this handle's slot first so a handle never occupies two slots, then
  // the first retired slot, else replace the home slot.
  using S=ResourceStore::State;
  const size_t home=S::MaterialBindingHome(handle);
  size_t index=SIZE_MAX,free_slot=SIZE_MAX;
  for(size_t i=0;i<S::kMaterialBindingProbe;++i){
    const size_t j=S::MaterialBindingSlot(home,i);const auto& slot=state_->material_bindings[j];
    if(slot.handle==handle){index=j;break;}
    if(free_slot==SIZE_MAX&&slot.epoch!=state_->binding_epoch)free_slot=j;
  }
  if(index==SIZE_MAX)index=free_slot!=SIZE_MAX?free_slot:home;
  auto& b=state_->material_bindings[index];b.epoch=state_->binding_epoch;b.handle=handle;
  b.fetch=std::bit_cast<std::array<uint32_t,6>>(fetch);b.resource=resource.get();b.image=image;b.sampler=sampler;
  b.image_id=image.gpuResourceID._impl;b.sampler_id=sampler.gpuResourceID._impl;
  b.heap=image.textureType==MTLTextureTypeCube?3:image.textureType==MTLTextureType3D?2:image.textureType==MTLTextureType2DArray?1:0;
  b.mip_levels=uint32_t(image.mipmapLevelCount);return &b;
}
ResourceStore::MaterialStatistics ResourceStore::material_statistics()const{return {state_->material_hits,state_->material_misses};}
}  // namespace rex::graphics::gta4_metal
