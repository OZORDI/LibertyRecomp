#pragma once
#import <Metal/Metal.h>
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
namespace rex::ui::metal {
struct MetalContext;
}
namespace rex::graphics::gta4_metal {

// Mirrors LibertySunLightingConstants in shaders/sun_lighting.metal.
struct SunLightingConstants {
  std::array<float, 16> view_inverse{};
  std::array<float, 4> projection{};
  std::array<float, 16> shadow_matrix{};
  std::array<float, 4> shadow_params{};
  std::array<float, 4> light_direction{};
  float screen_size[2]{};
  float shadow_size[2]{};
  uint32_t shadow_anisotropy = 1;
  float contact_length = 0.0f;
  float ao_radius = 0.0f;
  float ao_strength = 1.0f;
  float fade_start = 0.0f;
  float fade_end = 0.0f;
  uint32_t frame = 0;
  uint32_t flags = 0;
  uint32_t reserved[4]{};
};
static_assert(sizeof(SunLightingConstants) == 240);

struct SunLightingSettings {
  bool enabled = true;
  uint32_t anisotropy = 1;
  bool contact_shadows = true;
  bool gtao = true;
  float ao_radius = 1.5f;
  float ao_strength = 1.0f;
  float draw_distance = 2000.0f;
};

// Pixel shader hash of GTA IV's deferred sun pass (deferred_lighting_ps0).
inline constexpr uint64_t kDeferredSunLightingShader = 0x7B14CAC2A31D4199ull;
// GTA IV draws tree shadows into SHADOW_MAP_DIR from 64x64 imposter images
// (imposterSampler, stage 0) that it point-samples with a noise jitter, which
// leaves blocky squares in every tree shadow.
inline constexpr uint64_t kTreeImposterShadowShader = 0xDE0E7AB5832EB143ull;
// sub_82270A08 creates SHADOW_MAP_DIR (depth and texture) at this call site.
inline constexpr uint32_t kSunShadowMapConstructor = 0x82270C7Cu;
// The following constructor in sub_82270A08 creates SHADOW_MAP_DIR_ALIAS,
// the color target sampled by the deferred sun pass.
inline constexpr uint32_t kSunShadowAliasConstructor = 0x82270CF4u;

// Replaces the retail sun-shadow lookup and adds GTAO for the deferred sun
// pass. Builds an RG16F mask (x = sun visibility, y = ambient occlusion) once
// per frame from the pass's own depth and shadow-map inputs: anisotropic tent PCF,
// contact shadows and full-resolution GTAO, all crisp (no blur passes).
class SunLighting {
 public:
  // pixel_constants: the sun draw's 0xE00-byte pixel constant bank.
  id<MTLTexture> Record(const std::shared_ptr<ui::metal::MetalContext>& context, id<MTLLibrary> native_library,
                        id<MTLCommandBuffer> commands, id<MTLTexture> depth, id<MTLTexture> shadow,
                        std::span<const uint8_t> pixel_constants, bool host_constants,
                        const SunLightingSettings& settings, uint64_t inputs_key, std::string& error);
  // True when Record would return the mask for these inputs without encoding.
  bool Current(uint64_t inputs_key, id<MTLTexture> depth, id<MTLTexture> shadow) const {
    return Find(inputs_key, depth, shadow) != nullptr;
  }
  void ReleaseExtentResources() { views_ = {}; }

 private:
  // One image set per view extent: the main scene and reflection views can
  // both run the deferred sun pass without reallocating each other's images.
  struct View {
    id<MTLTexture> mask = nil, ao = nil, visibility = nil;
    uint64_t inputs_key = 0, last_use = 0;
    uintptr_t depth = 0, shadow = 0;  // identity only, never dereferenced
    bool valid = false;
  };
  const View* Find(uint64_t inputs_key, id<MTLTexture> depth, id<MTLTexture> shadow) const {
    for (const auto& view : views_) {
      if (view.valid && view.mask && view.inputs_key == inputs_key &&
          view.depth == uintptr_t((__bridge void*)depth) && view.shadow == uintptr_t((__bridge void*)shadow) &&
          view.mask.width == depth.width && view.mask.height == depth.height)
        return &view;
    }
    return nullptr;
  }
  id<MTLRenderPipelineState> gtao_pipeline_ = nil;
  id<MTLRenderPipelineState> visibility_pipeline_ = nil;
  id<MTLRenderPipelineState> resolve_pipeline_ = nil;
  std::array<View, 3> views_{};
  uint64_t uses_ = 0;
  uint32_t sequence_ = 0;
};

}  // namespace rex::graphics::gta4_metal
