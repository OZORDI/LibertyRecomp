#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <rex/graphics/gta4_native/lighting_semantics.h>
#include "../../gta4_native/core/draw_state.h"
#include "history.h"

namespace rex::graphics::gta4_metal::temporal {
// Native-resolution temporal AA (TAA or MetalFX at 1:1) accumulates jittered
// subpixel texture detail too. A moderate bias recovers it without the
// shimmer of the full upscaling recommendation applied at ratio 1.
inline constexpr float kNativeTemporalMipBias = -0.5f;
inline float MaterialMipBias(const Configuration& config, bool scene_material) {
  if (!scene_material || !ValidConfiguration(config)) return 0.0f;
  if (config.input_width == config.output_width && config.input_height == config.output_height)
    return kNativeTemporalMipBias;
  // Apple's temporal-upscaling recommendation: log2(render / display) - 1.
  // Select the more detailed axis when rounded render extents differ slightly.
  const float ratio = std::min(float(config.input_width) / config.output_width,
                               float(config.input_height) / config.output_height);
  return std::log2(ratio) - 1.0f;
}
// These roles add independently moving/animated light effects to scene color.
// They cannot inherit a completeness assertion from the opaque GBuffer motion.
constexpr bool IsSceneEffect(gta4_native::LightPassRole role) {
  using enum gta4_native::LightPassRole;
  return role==kShaft||role==kCorona||role==kBrightLight||role==kSmokeBoard||role==kWaterFx;
}
constexpr bool IsScreenExecution(bool executed_screen,
                                 const gta4_native::LightingContext& lighting) {
  using enum gta4_native::RenderExecutionStage;
  return executed_screen||lighting.stage==kDeferredLighting||
         lighting.stage==kRadarMap||lighting.stage==kCompositePostFx;
}
struct SceneDrawPolicy {
  bool primary = false, world = false, effect = false, motion_relevant = false;
};
constexpr bool AdmitJitter(bool decided,bool eligible,bool planned,bool camera_match,bool primary) {
  return planned&&camera_match&&(decided?eligible:primary);
}
inline void CommitPrimaryJitter(bool encoded,bool primary,bool camera_match,bool planned,
                                bool& decided,bool& eligible) {
  if(!encoded||!primary||decided)return;
  decided=true;eligible=camera_match&&planned;
}
constexpr SceneDrawPolicy ClassifySceneDraw(bool scene_extent, bool ui, bool composite,
    bool primary_gbuffer, bool executed_geometry, bool executed_screen, bool camera_match,
    const gta4_native::LightingContext& lighting) {
  if(!scene_extent||ui||composite)return {};
  const bool screen=IsScreenExecution(executed_screen,lighting);
  const bool primary=primary_gbuffer&&!screen;
  const bool world=!screen&&(primary||(executed_geometry&&camera_match));
  const bool effect=IsSceneEffect(lighting.role)&&lighting.stage==gta4_native::RenderExecutionStage::kDeferredLighting;
  // An unclassified full-size scene write cannot certify complete motion.
  // Only executed, semantically known screen/lighting work is excluded.
  return {primary,world,effect,!screen||effect};
}
// How a translucent scene draw contributes to the reactive (color
// instability) mask. Opaque draws are kNone: their missing motion is carried
// by expected previous depth and completed by the finalize pass instead.
enum class ReactiveMode : uint32_t {
  kNone = 0,
  kCoverage = 1,       // over/premultiplied blend: source alpha is coverage
  kAdditive = 2,       // ONE/ONE: emitted color is the contribution
  kAdditiveAlpha = 3,  // SRCALPHA/ONE: color times alpha is the contribution
  kFull = 4,           // unknown blend: whole draw footprint, scaled
};
// Classifies the guest blend of a translucent world/effect draw. Factors use
// the native encoding (1 one, 4 src color, 6 src alpha, 7 inv src alpha).
inline ReactiveMode ClassifyReactiveBlend(bool enabled, uint32_t source, uint32_t destination,
                                          uint32_t operation) {
  // An unblended draw without depth write (sky dome, far scenery) replaces
  // color but is not translucent: its motion is that of the depth beneath it.
  if (!enabled) return ReactiveMode::kNone;
  if (operation != 0) return ReactiveMode::kFull;
  if (destination == 7 && (source == 6 || source == 1)) return ReactiveMode::kCoverage;
  if (destination == 1 && source == 1) return ReactiveMode::kAdditive;
  if (destination == 1 && source == 6) return ReactiveMode::kAdditiveAlpha;
  return ReactiveMode::kFull;
}
// Contribution of 1 never fully discards history: a fully opaque particle
// still leaves a small share for the opaque surface it occludes.
inline constexpr float kEstimatedReactiveMetalFx = 0.15f;
inline constexpr float kReactiveCoverageScale = 0.9f, kReactiveAdditiveScale = 0.75f,
                       kReactiveFullScale = 1.0f;
inline float ReactiveScale(ReactiveMode mode) {
  switch (mode) {
    case ReactiveMode::kCoverage: return kReactiveCoverageScale;
    case ReactiveMode::kAdditive: case ReactiveMode::kAdditiveAlpha: return kReactiveAdditiveScale;
    case ReactiveMode::kFull: return kReactiveFullScale;
    default: return 0;
  }
}
inline bool StandardDepthViewport(const gta4_native::core::SharedConstants& shared) {
  return shared.modern_effects.depth_range[0]==0.0f&&shared.modern_effects.depth_range[1]==1.0f;
}
inline bool FiniteViewport(const gta4_native::core::FixedFunctionState& fixed) {
  return std::all_of(fixed.viewport_bits.begin(),fixed.viewport_bits.end(),
      [](uint32_t bits){return std::isfinite(std::bit_cast<float>(bits));});
}
inline bool RasterHasArea(const gta4_native::core::FixedFunctionState& fixed,
                          uint32_t logical_width,uint32_t logical_height) {
  return logical_width&&logical_height&&std::bit_cast<float>(fixed.viewport_bits[2])>0&&
      std::bit_cast<float>(fixed.viewport_bits[3])>0&&
      std::clamp(fixed.scissor[2],0,int(logical_width))>std::clamp(fixed.scissor[0],0,int(logical_width))&&
      std::clamp(fixed.scissor[3],0,int(logical_height))>std::clamp(fixed.scissor[1],0,int(logical_height));
}
}  // namespace rex::graphics::gta4_metal::temporal
