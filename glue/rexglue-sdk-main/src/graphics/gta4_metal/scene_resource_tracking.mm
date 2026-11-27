#include "scene_resource_tracking.h"
#include "resources.h"

namespace rex::graphics::gta4_metal {
namespace scene = gta4_native::scene;

SceneResourceTracking::Result SceneResourceTracking::Apply(ResourceStore& resources,
    const scene::Input& input) {
  Result result;
  const auto& context=input.context;
  const auto observe = [&](const scene::AllocationTracking::Source& source) {
    if (!source.handle) return;
    const auto decision = tracker_.Observe(source);
    if (!decision.complete) ++result.incomplete;
    if (decision.gpu_ambiguous) ++result.ambiguous_gpu;
    if (decision.capacity_failure) ++result.capacity_failures;
    if (decision.action == scene::AllocationTracking::Action::kValidateContents) {
      resources.RequireContentValidation(source.handle);
      ++result.content_validations;
    } else if (decision.action == scene::AllocationTracking::Action::kRetireLifetime) {
      resources.InvalidateSceneLifetime(source.handle);
      ++result.lifetime_retirements;
    }
  };
  const auto buffer = [&](uint32_t handle, const scene::BufferAllocationStamps& stamps) {
    scene::AllocationTracking::Source source;
    source.handle = handle;
    source.allocations = {stamps.header, stamps.payload, {}};
    if (!stamps.header.ContainsVirtual(handle, 32)) source.allocations[0] = {};
    source.required = {true, true, false};
    source.cached_host_version = resources.CapturedBufferGeneration(handle);
    observe(source);
  };
  for (size_t stream = 0; stream < context.allocations.vertices.size(); ++stream)
    buffer(input.geometry.streams[stream].handle, context.allocations.vertices[stream]);
  buffer(input.geometry.indices, context.allocations.indices);
  for (size_t stage = 0; stage < context.allocations.textures.size(); ++stage) {
    const auto handle = input.material.Bindings()[stage].handle;
    if (!handle) continue;
    const auto& stamps = context.allocations.textures[stage];
    scene::AllocationTracking::Source source;
    source.kind = scene::AllocationTracking::Kind::kTexture;
    source.handle = handle;
    source.allocations = {stamps.header, stamps.base, stamps.mips};
    if (!stamps.header.ContainsVirtual(handle, 52)) source.allocations[0] = {};
    if (const auto texture = resources.FindTexture(handle)) {
      source.gpu_produced = texture->gpu_produced || texture->packed_alias;
      source.cached_host_version = texture->generation;
    }
    // GPU image contents belong to their host producer, while the header still
    // belongs to the title allocation. CPU texture sources require the observed
    // base/mip allocations that their effective fetch actually references.
    xenos::xe_gpu_texture_fetch_t fetch{};
    auto* fetch_words = reinterpret_cast<uint32_t*>(&fetch);
    for (size_t index = 0; index < sizeof(fetch) / sizeof(uint32_t); ++index)
      fetch_words[index] = input.material.Bindings()[stage].fetch[index];
    source.required = {true, !source.gpu_produced && fetch.base_address != 0,
                      !source.gpu_produced && fetch.mip_address != 0};
    observe(source);
  }
  return result;
}
// The standalone legacy fixture adapter constructs the same semantic binding
// table. Production capture calls the typed overload above directly.
SceneResourceTracking::Result SceneResourceTracking::Apply(ResourceStore& resources,
    const scene::Context& context, std::span<const uint8_t> snapshot) {
  if(snapshot.size()<gta4_native::kGuestDeviceSize)return {};
  scene::Input input;input.context=context;
  for(size_t i=0;i<input.geometry.streams.size();++i)
    input.geometry.streams[i].handle=gta4_native::core::LoadGuestWord(snapshot,12452+i*sizeof(uint32_t));
  input.geometry.indices=gta4_native::core::LoadGuestWord(snapshot,12428);
  auto bindings = std::make_shared<scene::TextureBindings>();
  input.material.textures = bindings;
  for(size_t i=0;i<bindings->size();++i) {
    auto& texture=(*bindings)[i];
    texture.handle=gta4_native::core::LoadGuestWord(snapshot,12536+i*sizeof(uint32_t));
    for(size_t j=0;j<texture.fetch.size();++j)
      texture.fetch[j]=gta4_native::core::LoadGuestWord(snapshot,1152+i*sizeof(texture.fetch)+j*sizeof(uint32_t));
  }
  return Apply(resources,input);
}
}  // namespace rex::graphics::gta4_metal
