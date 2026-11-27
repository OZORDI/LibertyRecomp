#pragma once
#import <Metal/Metal.h>
#include "../gta4_native/split_postfx_parameters.h"
#include <array>
#include <functional>
#include <memory>
#include <string>
namespace rex::ui::metal {
struct MetalContext;
}
namespace rex::graphics::gta4_metal {
// Uses split_postfx_ps.glsl, compiled to MSL by compile_passes.py.
class DepthOfField {
 public:
  // Invoked synchronously after each pass ends encoding, before an intermediate
  // can be reused. Diagnostics must not modify the supplied texture.
  using Probe = std::function<void(id<MTLTexture>, uint32_t)>;
  id<MTLTexture> Record(const std::shared_ptr<ui::metal::MetalContext>& context,
                        id<MTLCommandBuffer> commands, id<MTLTexture> scene,
                        id<MTLTexture> half_scene, id<MTLTexture> depth, id<MTLTexture> mask,
                        const gta4_native::SplitPostFxParameters& parameters, std::string& error,
                        const Probe& probe = {});
  void ReleaseExtentResources() { images_ = {}; }

 private:
  id<MTLRenderPipelineState> pipeline_ = nil;
  id<MTLSamplerState> sampler_ = nil;
  MTLPixelFormat format_ = MTLPixelFormatInvalid;
  std::array<id<MTLTexture>, 4> images_{};
};
}  // namespace rex::graphics::gta4_metal
