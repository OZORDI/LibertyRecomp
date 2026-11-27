#include "scene_pipeline.h"
#include "ui/metal/context.h"
#include <condition_variable>
#include <mutex>
#include <utility>

namespace rex::graphics::gta4_metal {
struct ScenePipeline::Result {
  std::atomic<bool> started{false};
  std::mutex mutex;
  std::condition_variable wake;
  id<MTLRenderPipelineState> program = nil;
  std::string error;
  bool complete = false, accounted = false;
  void Complete(id<MTLRenderPipelineState> value, const std::string& message) noexcept {
    {
      std::lock_guard lock(mutex);
      program = value;
      try { error = message; } catch (...) {}
      complete = true;
    }
    wake.notify_all();
  }
};
ScenePipeline::ScenePipeline(id<MTLDevice> device, ScenePipelineDescription description,
    bool asynchronous, std::shared_ptr<ScenePipelineMetrics> metrics)
    : device_(device), description_(std::move(description)), asynchronous_(asynchronous),
      result_(std::make_shared<Result>()), metrics_(std::move(metrics)) {}
ScenePipeline::~ScenePipeline() = default;
bool ScenePipeline::started() const noexcept {
  return result_->started.load(std::memory_order_acquire);
}
bool ScenePipeline::Start(std::string& error) noexcept {
  try {
    if (result_->started.exchange(true,std::memory_order_acq_rel)) {
      std::lock_guard lock(result_->mutex);
      if (!result_->complete || result_->program) return true;
      error = result_->error.empty() ? "Scene pipeline compilation failed" : result_->error;
      return false;
    }
    const auto fail = [&](const std::string& message) {
      result_->Complete(nil,message); error=message; return false;
    };
    if (!device_ || !description_.vertex_cache || !description_.vertex_hash ||
        (description_.pixel_hash && !description_.pixel_cache))
      return fail("Scene pipeline description has no owned shader source");
    auto descriptor=[MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction=description_.vertex_cache->Function(description_.vertex_hash,
        gta4_native::ShaderStage::kVertex,0,false,error);
    if (!descriptor.vertexFunction) return fail(error);
    if (description_.pixel_hash) {
      descriptor.fragmentFunction=description_.pixel_cache->Function(description_.pixel_hash,
          gta4_native::ShaderStage::kPixel,description_.specialization,description_.late,error,
          description_.isolated_ui);
      if (!descriptor.fragmentFunction) return fail(error);
    } else descriptor.fragmentFunction=description_.depth_motion;
    descriptor.rasterSampleCount=description_.rasterSampleCount;
    descriptor.alphaToCoverageEnabled=description_.alphaToCoverageEnabled;
    descriptor.depthAttachmentPixelFormat=description_.depthAttachmentPixelFormat;
    descriptor.stencilAttachmentPixelFormat=description_.stencilAttachmentPixelFormat;
    descriptor.label=[NSString stringWithUTF8String:description_.label.c_str()];
    for (size_t i=0;i<description_.colorAttachments.size();++i) {
      const auto& source=description_.colorAttachments[i];
      auto color=descriptor.colorAttachments[i];
      color.pixelFormat=source.pixelFormat; color.writeMask=source.writeMask;
      color.blendingEnabled=source.blendingEnabled;
      color.sourceRGBBlendFactor=source.sourceRGBBlendFactor;
      color.destinationRGBBlendFactor=source.destinationRGBBlendFactor;
      color.sourceAlphaBlendFactor=source.sourceAlphaBlendFactor;
      color.destinationAlphaBlendFactor=source.destinationAlphaBlendFactor;
      color.rgbBlendOperation=source.rgbBlendOperation;
      color.alphaBlendOperation=source.alphaBlendOperation;
    }
    auto layout=[MTLVertexDescriptor vertexDescriptor];
    for (size_t i=0;i<description_.vertexDescriptor.attributes.size();++i) {
      const auto& source=description_.vertexDescriptor.attributes[i];
      if (source.format==MTLVertexFormatInvalid) continue;
      auto attribute=layout.attributes[i];
      attribute.format=source.format; attribute.bufferIndex=source.bufferIndex;
      attribute.offset=source.offset;
    }
    for (size_t i=0;i<description_.vertexDescriptor.layouts.size();++i) {
      const auto& source=description_.vertexDescriptor.layouts[i];
      if (!source.stride) continue;
      layout.layouts[i].stride=source.stride;
      layout.layouts[i].stepFunction=source.stepFunction;
    }
    descriptor.vertexDescriptor=layout;
    if (metrics_) metrics_->created.fetch_add(1,std::memory_order_relaxed);
    const auto result=result_;
    if (asynchronous_) {
      [device_ newRenderPipelineStateWithDescriptor:descriptor
          completionHandler:^(id<MTLRenderPipelineState> program,NSError* native_error) {
        (void)descriptor;
        result->Complete(program,program ? std::string{} :
            ui::metal::MetalError(native_error,"Metal scene pipeline creation failed"));
      }];
    } else {
      NSError* native_error=nil;
      const auto program=[device_ newRenderPipelineStateWithDescriptor:descriptor error:&native_error];
      result->Complete(program,program ? std::string{} :
          ui::metal::MetalError(native_error,"Metal scene pipeline creation failed"));
      if (!program) return fail(result->error);
    }
    return true;
  } catch (...) {
    result_->Complete(nil,"Scene pipeline preparation failed");
    try { error="Scene pipeline preparation failed"; } catch (...) {}
    return false;
  }
}
id<MTLRenderPipelineState> ScenePipeline::Resolve(std::string& error) noexcept {
  try {
    if (!Start(error)) return nil;
    std::unique_lock lock(result_->mutex);
    const bool waited=!result_->complete;
    result_->wake.wait(lock,[&]{return result_->complete;});
    if (!result_->accounted) {
      result_->accounted=true;
      if (metrics_) (waited ? metrics_->waited : metrics_->ready).fetch_add(1,std::memory_order_relaxed);
    }
    if (!result_->program)
      error=result_->error.empty() ? "Scene pipeline compilation failed" : result_->error;
    return result_->program;
  } catch (...) {
    try { error="Scene pipeline completion failed"; } catch (...) {}
    return nil;
  }
}

struct SceneDepthState::Result {
  std::mutex mutex;
  id<MTLDepthStencilState> state=nil;
  bool attempted=false;
};
SceneDepthState::SceneDepthState(id<MTLDevice> device,std::array<uint64_t,64> words,
    std::shared_ptr<ScenePipelineMetrics> metrics)
    : device_(device),words_(words),result_(std::make_shared<Result>()),metrics_(std::move(metrics)) {}
SceneDepthState::~SceneDepthState() = default;
id<MTLDepthStencilState> SceneDepthState::Resolve(std::string& error) noexcept {
  try {
    std::lock_guard lock(result_->mutex);
    if (result_->attempted) {
      if (!result_->state) error="Metal scene depth/stencil creation failed";
      return result_->state;
    }
    result_->attempted=true;
    auto descriptor=[MTLDepthStencilDescriptor new];
    descriptor.depthCompareFunction=MTLCompareFunction(words_[1]);
    descriptor.depthWriteEnabled=words_[2];
    if (words_[3]) {
      for (size_t face=0;face<2;++face) {
        const size_t begin=4+face*6;
        auto stencil=[MTLStencilDescriptor new];
        stencil.stencilCompareFunction=MTLCompareFunction(words_[begin]);
        stencil.stencilFailureOperation=MTLStencilOperation(words_[begin+1]);
        stencil.depthFailureOperation=MTLStencilOperation(words_[begin+2]);
        stencil.depthStencilPassOperation=MTLStencilOperation(words_[begin+3]);
        stencil.readMask=words_[begin+4]; stencil.writeMask=words_[begin+5];
        if (face==0) descriptor.frontFaceStencil=stencil;
        else descriptor.backFaceStencil=stencil;
      }
    }
    result_->state=[device_ newDepthStencilStateWithDescriptor:descriptor];
    if (metrics_) metrics_->depth_created.fetch_add(1,std::memory_order_relaxed);
    if (!result_->state) error="Metal scene depth/stencil creation failed";
    return result_->state;
  } catch (...) {
    try { error="Scene depth/stencil preparation failed"; } catch (...) {}
    return nil;
  }
}
}  // namespace rex::graphics::gta4_metal
