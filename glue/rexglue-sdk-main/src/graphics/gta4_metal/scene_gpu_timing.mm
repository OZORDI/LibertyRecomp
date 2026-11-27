#include "scene_gpu_timing.h"
#include <cstring>
#include <utility>

namespace rex::graphics::gta4_metal {
namespace { thread_local SceneGpuTiming* current=nullptr; }
std::shared_ptr<SceneGpuTiming> SceneGpuTiming::Create(id<MTLCommandBuffer> commands,Sink sink,std::string& error) {
  if (!commands || ![commands.device supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary]) {
    error="Stage-boundary timestamp sampling is unavailable";return {};
  }
  id<MTLCounterSet> timestamps=nil;
  for (id<MTLCounterSet> set in commands.device.counterSets)
    if ([set.name isEqualToString:MTLCommonCounterSetTimestamp]) {timestamps=set;break;}
  if (!timestamps) {error="GPU timestamp counter set is unavailable";return {};}
  auto descriptor=[MTLCounterSampleBufferDescriptor new];
  descriptor.counterSet=timestamps;descriptor.storageMode=MTLStorageModeShared;
  descriptor.sampleCount=kMaximumSamples;descriptor.label=@"Liberty bounded scene stage timestamps";
  NSError* native_error=nil;
  auto buffer=[commands.device newCounterSampleBufferWithDescriptor:descriptor error:&native_error];
  if (!buffer) {error=native_error?native_error.localizedDescription.UTF8String:"GPU timestamp allocation failed";return {};}
  auto result=std::make_shared<SceneGpuTiming>();result->buffer_=buffer;result->sink_=std::move(sink);
  result->ranges_.reserve(kMaximumSamples/2);
  [commands.device sampleTimestamps:&result->result_.cpu_begin gpuTimestamp:&result->result_.gpu_begin];
  [commands addCompletedHandler:^(id<MTLCommandBuffer> done) {result->Complete(done);}];
  return result;
}
NSUInteger SceneGpuTiming::Allocate(NSString* name,const char* stage) {
  if (next_>kMaximumSamples-2) {++result_.omitted;return MTLCounterDontSample;}
  const auto first=next_;
  try {ranges_.push_back({name?name.UTF8String:"unnamed",stage,first});}
  catch (...) {++result_.omitted;return MTLCounterDontSample;}
  next_+=2;return first;
}
void SceneGpuTiming::Render(MTLRenderPassDescriptor* descriptor,NSString* name) {
  const auto vertex=Allocate(name,"vertex"),fragment=Allocate(name,"fragment");
  auto sample=descriptor.sampleBufferAttachments[0];sample.sampleBuffer=buffer_;
  sample.startOfVertexSampleIndex=vertex;
  sample.endOfVertexSampleIndex=vertex==MTLCounterDontSample?MTLCounterDontSample:vertex+1;
  sample.startOfFragmentSampleIndex=fragment;
  sample.endOfFragmentSampleIndex=fragment==MTLCounterDontSample?MTLCounterDontSample:fragment+1;
}
void SceneGpuTiming::Compute(MTLComputePassDescriptor* descriptor,NSString* name) {
  const auto first=Allocate(name,"compute");
  auto sample=descriptor.sampleBufferAttachments[0];sample.sampleBuffer=buffer_;
  sample.startOfEncoderSampleIndex=first;
  sample.endOfEncoderSampleIndex=first==MTLCounterDontSample?MTLCounterDontSample:first+1;
}
void SceneGpuTiming::Blit(MTLBlitPassDescriptor* descriptor,NSString* name) {
  const auto first=Allocate(name,"blit");
  auto sample=descriptor.sampleBufferAttachments[0];sample.sampleBuffer=buffer_;
  sample.startOfEncoderSampleIndex=first;
  sample.endOfEncoderSampleIndex=first==MTLCounterDontSample?MTLCounterDontSample:first+1;
}
void SceneGpuTiming::Complete(id<MTLCommandBuffer> commands) {
  @autoreleasepool {
    try {
    result_.completed=commands.status==MTLCommandBufferStatusCompleted;
    [commands.device sampleTimestamps:&result_.cpu_end gpuTimestamp:&result_.gpu_end];
    auto data=[buffer_ resolveCounterRange:NSMakeRange(0,next_)];
    if (!data || data.length<next_*sizeof(MTLCounterResultTimestamp)) result_.completed=false;
    if (result_.completed) {
      result_.samples.reserve(ranges_.size());
      for (const auto& range:ranges_) {
        MTLCounterResultTimestamp begin{},end{};
        const auto* source=static_cast<const uint8_t*>(data.bytes);
        std::memcpy(&begin,source+range.first*sizeof(begin),sizeof(begin));
        std::memcpy(&end,source+(range.first+1)*sizeof(end),sizeof(end));
        result_.samples.push_back({range.label,range.stage,begin.timestamp,end.timestamp});
      }
    }
    if (sink_) sink_(result_);
    } catch (...) { /* Diagnostic allocation failure cannot fail a completed game submission. */ }
  }
}
ScopedSceneGpuTiming::ScopedSceneGpuTiming(SceneGpuTiming* value):previous_(current) {current=value;}
ScopedSceneGpuTiming::~ScopedSceneGpuTiming(){current=previous_;}
SceneGpuTiming* CurrentSceneGpuTiming() noexcept{return current;}
}  // namespace rex::graphics::gta4_metal
