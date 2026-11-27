#pragma once
#import <Metal/Metal.h>
#include "shaders.h"
#include <array>
#include <atomic>
#include <memory>
#include <string>

namespace rex::graphics::gta4_metal {
// Owned pipeline inputs. Publishing this description does not ask Metal to
// load functions, construct descriptors or start a compiler job.
struct ScenePipelineDescription {
  struct Color {
    MTLPixelFormat pixelFormat = MTLPixelFormatInvalid;
    MTLColorWriteMask writeMask = MTLColorWriteMaskAll;
    bool blendingEnabled = false;
    MTLBlendFactor sourceRGBBlendFactor = MTLBlendFactorOne;
    MTLBlendFactor destinationRGBBlendFactor = MTLBlendFactorZero;
    MTLBlendFactor sourceAlphaBlendFactor = MTLBlendFactorOne;
    MTLBlendFactor destinationAlphaBlendFactor = MTLBlendFactorZero;
    MTLBlendOperation rgbBlendOperation = MTLBlendOperationAdd;
    MTLBlendOperation alphaBlendOperation = MTLBlendOperationAdd;
  };
  struct Attribute {
    MTLVertexFormat format = MTLVertexFormatInvalid;
    uint32_t bufferIndex = 0, offset = 0;
  };
  struct Layout {
    uint32_t stride = 0;
    MTLVertexStepFunction stepFunction = MTLVertexStepFunctionPerVertex;
  };
  struct VertexDescription {
    std::array<Attribute,kMetalArchiveMaximumAttributes> attributes{};
    std::array<Layout,kMetalArchiveMaximumAttributes> layouts{};
  };
  std::shared_ptr<ShaderCache> vertex_cache, pixel_cache;
  uint64_t vertex_hash = 0, pixel_hash = 0;
  uint32_t specialization = 0;
  bool late = false, isolated_ui = false;
  id<MTLFunction> depth_motion = nil;
  uint32_t rasterSampleCount = 1;
  bool alphaToCoverageEnabled = false;
  MTLPixelFormat depthAttachmentPixelFormat = MTLPixelFormatInvalid;
  MTLPixelFormat stencilAttachmentPixelFormat = MTLPixelFormatInvalid;
  std::array<Color,8> colorAttachments{};
  VertexDescription vertexDescriptor;
  std::string label;
};

struct ScenePipelineMetrics {
  std::atomic<uint64_t> created{0}, ready{0}, waited{0}, depth_created{0};
};

// One render-side owner starts requests for the complete sealed segment before
// waiting for any of them. Compiler callbacks retain only their shared result;
// neither a renderer cache entry nor guest memory participates in completion.
class ScenePipeline {
 public:
  ScenePipeline(id<MTLDevice>, ScenePipelineDescription, bool asynchronous,
                std::shared_ptr<ScenePipelineMetrics>);
  ~ScenePipeline();
  id<MTLDevice> device() const { return device_; }
  bool started() const noexcept;
  bool Start(std::string& error) noexcept;
  id<MTLRenderPipelineState> Resolve(std::string& error) noexcept;
 private:
  struct Result;
  id<MTLDevice> device_;
  const ScenePipelineDescription description_;
  const bool asynchronous_;
  std::shared_ptr<Result> result_;
  std::shared_ptr<ScenePipelineMetrics> metrics_;
};

// Depth/stencil descriptions share the same cache for scene draws and ordered
// utility passes. A draw only describes state; its consumer realizes it.
class SceneDepthState {
 public:
  SceneDepthState(id<MTLDevice>, std::array<uint64_t,64> words,
                  std::shared_ptr<ScenePipelineMetrics>);
  ~SceneDepthState();
  id<MTLDevice> device() const { return device_; }
  id<MTLDepthStencilState> Resolve(std::string& error) noexcept;
 private:
  struct Result;
  id<MTLDevice> device_;
  const std::array<uint64_t,64> words_;
  std::shared_ptr<Result> result_;
  std::shared_ptr<ScenePipelineMetrics> metrics_;
};
}  // namespace rex::graphics::gta4_metal
