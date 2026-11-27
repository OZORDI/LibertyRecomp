#pragma once
#import <Metal/Metal.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace rex::graphics::gta4_metal {
// Optional stage-boundary sampling, never a render dependency or GPU wait.
// CPU/GPU clock correlation is sampled before submission and after completion.
class SceneGpuTiming {
 public:
  struct Sample { std::string label,stage; uint64_t begin=0,end=0; };
  struct Result {
    uint64_t cpu_begin=0,cpu_end=0,gpu_begin=0,gpu_end=0;
    size_t omitted=0;bool completed=false;
    std::vector<Sample> samples;
  };
  using Sink=std::function<void(const Result&)>;
  static std::shared_ptr<SceneGpuTiming> Create(id<MTLCommandBuffer>,Sink,std::string&);
  void Render(MTLRenderPassDescriptor*,NSString*);
  void Compute(MTLComputePassDescriptor*,NSString*);
  void Blit(MTLBlitPassDescriptor*,NSString*);
 private:
  struct Range {std::string label,stage;NSUInteger first=0;};
  static constexpr NSUInteger kMaximumSamples=2048;
  NSUInteger Allocate(NSString*,const char*);
  id<MTLCounterSampleBuffer> buffer_=nil;
  NSUInteger next_=0;
  Result result_;
  std::vector<Range> ranges_;
  Sink sink_;
  void Complete(id<MTLCommandBuffer>);
};
class ScopedSceneGpuTiming {
 public:
  explicit ScopedSceneGpuTiming(SceneGpuTiming*);
  ~ScopedSceneGpuTiming();
 private: SceneGpuTiming* previous_;
};
SceneGpuTiming* CurrentSceneGpuTiming() noexcept;
}  // namespace rex::graphics::gta4_metal
