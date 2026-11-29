#include "material_binding.h"
#pragma once
#include "resources.h"
#include "scene_source_memory.h"
#include "sampler_key.h"
#include "texture_preparation.h"
#include "../gta4_native/native_reflection_registry.h"
#include "../../ui/metal/context.h"
#include "../gta4_native/core/geometry.h"
#include "../gta4_native/native_buffer_metadata.h"
#include "../gta4_native/native_texture_image_identity.h"
#include <list>
#include <map>
#include <tuple>
#include <rex/graphics/gta4_native/surface_view.h>
#include <unordered_set>

namespace rex::graphics::gta4_metal {
struct ResourceStore::State {
  struct Buffer;
  using ConversionKey = std::tuple<uint64_t, uint64_t, uint32_t, uint32_t, uint32_t>;
  struct Conversion {
    uint64_t declaration = 0, shader = 0;
    uint32_t stream = 0, offset = 0, stride = 0;
    id<MTLBuffer> buffer = nil;
    size_t allocated_bytes = 0;
    Buffer* owner = nullptr;
    std::list<Conversion*>::iterator recency;
    std::vector<uint64_t> corrections;
    size_t charged_bytes=0;
  };
  struct Buffer {
    uint64_t generation = 0;
    uint32_t flags = 0, address = 0, size = 0;
    size_t validation_offset = 0;
    SourceBytes payload;
    // Stable nodes support keyed lookup and the global conversion LRU.
    std::map<ConversionKey, Conversion> vertices;
    id<MTLBuffer> indices = nil;
    std::list<uint32_t>::iterator recency;
  };
  std::shared_ptr<ui::metal::MetalContext> context;
  GuestMemory memory;
  std::shared_ptr<TexturePreparation> preparation=std::make_shared<TexturePreparation>();
  gta4_native::NativeVirtualResourceRegistry virtuals;
  gta4_native::NativeReflectionRegistry reflections;
  std::unordered_map<uint32_t, std::shared_ptr<SurfaceResource>> surfaces;
  // Title view relationships only: no GPU heap or emulated-memory allocation.
  // The index owns no images and entries retire with their guest name.
  std::unordered_map<gta4_native::GuestPlacementKey, std::vector<uint32_t>,
      gta4_native::GuestPlacementKeyHash> color_views;
  std::unordered_map<uint32_t, std::shared_ptr<TextureResource>> textures;
  std::list<uint32_t> texture_lru;
  uint64_t texture_evictions = 0, texture_rejections = 0;
  uint64_t frame_time_ns = 0, texture_soft_evictions = 0;
  uint64_t texture_maintenance_passes = 0;
  bool texture_soft_pressure = false;
  uint32_t texture_trim_cursor = 0;
  void TrimTextureCache();
  void TouchTexture(TextureResource& texture) {
    texture_lru.splice(texture_lru.end(), texture_lru, texture.recency);
    texture.last_use_ns = frame_time_ns;
  }
  std::unordered_map<uint32_t, Buffer> buffers;
  std::unordered_map<uint32_t, uint32_t> font_ids;
  bool vector_fonts = true;
  std::list<uint32_t> buffer_lru;
  size_t buffer_capture_budget = ResourceStore::kDefaultBufferCaptureBudget;
  uint64_t buffer_evictions = 0;
  void TouchBuffer(Buffer& buffer) {
    buffer_lru.splice(buffer_lru.end(), buffer_lru, buffer.recency);
  }
  std::unordered_set<uint32_t> dirty;
  std::unordered_map<SamplerKey, id<MTLSamplerState>, SamplerKeyHash> samplers;
  uint64_t next_generation = 1, serial = 0;
  uint64_t binding_epoch=1,material_hits=0,material_misses=0;
  // Direct-mapped with a 4-slot linear probe; a handle occupies at most one slot.
  static constexpr size_t kMaterialBindingBits = 12, kMaterialBindingProbe = 4;
  std::array<MaterialBinding,size_t{1}<<kMaterialBindingBits> material_bindings{};
  static size_t MaterialBindingHome(uint32_t handle) {
    return size_t(uint32_t(handle*0x9E3779B1u)>>(32-kMaterialBindingBits));
  }
  static size_t MaterialBindingSlot(size_t home,size_t probe) {
    return (home+probe)&(material_bindings_size-1);
  }
  static constexpr size_t material_bindings_size=size_t{1}<<kMaterialBindingBits;
  // Global retirement: settings, font identity, registry replacement and Clear.
  void InvalidateBindings(){
    if(++binding_epoch==0){for(auto& b:material_bindings)b.epoch=0;binding_epoch=1;}
  }
  // Retires only the binding naming this handle. Every path that replaces,
  // erases or reinterprets a cached image must call this (or the global form)
  // before the old TextureResource can be released.
  void InvalidateBinding(uint32_t handle){
    if(!handle)return;
    const size_t home=MaterialBindingHome(handle);
    for(size_t i=0;i<kMaterialBindingProbe;++i){
      auto& b=material_bindings[MaterialBindingSlot(home,i)];
      if(b.handle==handle){b.epoch=0;b.resource=nullptr;return;}
    }
  }
  size_t texture_budget = 0;
  // Render surfaces, resolves and reflections cannot be reloaded. When they
  // alone fill texture_budget (4K MSAA with a large sun shadow map), admission
  // may overcommit up to this limit instead of failing the frame. Explicit
  // test budgets keep it equal to texture_budget.
  size_t texture_hard_limit = 0;
  uint64_t texture_overcommits = 0;
  size_t resident_texture_bytes = 0;
  size_t captured_buffer_bytes = 0;
  size_t resident_buffer_bytes = 0;
  // The former two conversions per captured payload could already retain
  // roughly twice the 256 MiB capture budget. Preserve that working-set scale
  // while allowing useful variants to share it across guest buffers.
  static constexpr size_t kVertexConversionBudget = 512 * 1024 * 1024;
  // Charge retained map/list bookkeeping too, so tiny buffers cannot create
  // an unbounded number of metadata nodes within the Metal-byte budget.
  static constexpr size_t kVertexConversionEntryCharge = 256;
  size_t vertex_conversion_budget = kVertexConversionBudget;
  std::list<Conversion*> vertex_conversion_lru;
  size_t vertex_conversion_bytes = 0;
  size_t vertex_conversion_budget_bytes = 0;
  uint64_t vertex_conversion_hits = 0, vertex_conversion_misses = 0;
  uint64_t vertex_conversion_evictions = 0;
  void InstallTexture(uint32_t handle, std::shared_ptr<TextureResource> value);
  void InstallSurface(uint32_t handle, std::shared_ptr<SurfaceResource> value);
  void EraseTexture(uint32_t handle);
  void EraseSurface(uint32_t handle);
  void EraseBuffer(uint32_t handle);
  void EraseBufferConversions(Buffer& buffer);
  void EraseVertexConversion(Buffer& buffer, std::map<ConversionKey, Conversion>::iterator entry);
  void TrimVertexConversions(size_t incoming_bytes);
  uint32_t scene_samples = 1;
  std::string filtering, anisotropy;
  State(std::shared_ptr<ui::metal::MetalContext> c, GuestMemory m);
  Buffer* CaptureBuffer(uint32_t handle, std::string& error);
  std::shared_ptr<TextureResource> FontTexture(uint32_t handle, uint32_t font_id,
      const xenos::xe_gpu_texture_fetch_t&, id<MTLCommandBuffer>,
      const std::function<void()>& end_render, std::string& error);
  bool AdmitTexture(size_t bytes, uint32_t handle, bool surface, std::string& error);
  std::shared_ptr<TextureResource> AllocateTexture(uint32_t handle,
      const xenos::xe_gpu_texture_fetch_t& fetch, bool render_target, std::string& error);
};
}  // namespace rex::graphics::gta4_metal
