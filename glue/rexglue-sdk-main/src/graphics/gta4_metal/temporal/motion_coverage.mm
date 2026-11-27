#include "../scene_native_pass.h"
#include "motion_coverage.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace rex::graphics::gta4_metal::temporal {

bool MotionCoverage::Encode(id<MTLCommandBuffer> commands, const Inputs& in,
                            id<MTLLibrary> library, std::string& error) {
  Invalidate();
  error.clear();
  if (!commands || !library || library.device != commands.device ||
      commands.status != MTLCommandBufferStatusNotEnqueued || !commands.retainedReferences) {
    error = "motion coverage requires a recording command buffer and matching library";
    return false;
  }
  const auto matches = [&](id<MTLTexture> image, MTLPixelFormat format) {
    return image && image.device == commands.device &&
           image.textureType == MTLTextureType2D && image.sampleCount == 1 &&
           image.pixelFormat == format && image.width && image.height &&
           image.width == in.motion.width && image.height == in.motion.height &&
           (image.usage & MTLTextureUsageShaderRead) &&
           image.hazardTrackingMode != MTLHazardTrackingModeUntracked;
  };
  if (!matches(in.motion, MTLPixelFormatRG16Float) ||
      !matches(in.reactive, MTLPixelFormatR8Unorm) ||
      !matches(in.depth, MTLPixelFormatR32Float) ||
      !matches(in.previous_depth, MTLPixelFormatR32Float) ||
      (in.quality && !matches(in.quality, MTLPixelFormatR8Unorm))) {
    error = "motion coverage input format, extent, usage, or tracking is invalid";
    return false;
  }
  if (!pipeline_ || library_ != library) {
    auto function = [library newFunctionWithName:@"liberty_temporal_motion_coverage"];
    NSError* native_error = nil;
    auto pipeline = function ? [commands.device newComputePipelineStateWithFunction:function
                                                                            error:&native_error]
                             : nil;
    if (!pipeline) {
      error = native_error ? native_error.localizedDescription.UTF8String
                           : "motion coverage reduction shader is absent";
      return false;
    }
    library_ = library;
    pipeline_ = pipeline;
  }
  if (!pipeline_.maxTotalThreadsPerThreadgroup) {
    error = "motion coverage pipeline has no executable threadgroup size";
    return false;
  }
  // Reuse only storage whose GPU work has finished, never the newest
  // completed verdict (it may still gate presentation), and never storage a
  // still-running recording owns; its retained references protect it.
  size_t slot = records_.size();
  const auto newest = [&] {
    size_t found = records_.size();
    for (size_t i = 0; i < records_.size(); ++i)
      if (records_[i].valid && Finished(records_[i]) &&
          (found == records_.size() || records_[i].order > records_[found].order)) found = i;
    return found;
  }();
  for (size_t i = 0; i < records_.size(); ++i) {
    const auto& record = records_[i];
    const bool reusable = !record.owner || record.owner.status >= MTLCommandBufferStatusCompleted;
    if (!reusable || i == newest) continue;
    if (slot == records_.size() || records_[i].order < records_[slot].order) slot = i;
  }
  bool fresh = false;
  if (slot == records_.size()) {
    // Every slot is running or abandoned (never committed). Replace the
    // oldest one's storage: that recording keeps its own buffer alive through
    // its retained references, and its verdict is simply never consulted.
    for (size_t i = 0; i < records_.size(); ++i)
      if (i != newest && (slot == records_.size() || records_[i].order < records_[slot].order)) slot = i;
    fresh = true;
  }
  auto& record = records_[slot];
  if (fresh || !record.result || record.result.device != commands.device) {
    record.result = [commands.device newBufferWithLength:3 * sizeof(uint32_t)
                                                options:MTLResourceStorageModeShared];
    if (!record.result) {
      error = "motion coverage result allocation failed";
      return false;
    }
    record.result.label = @"Liberty current-frame motion coverage";
  }
  record.valid = false;
  std::memset(record.result.contents, 0, 3 * sizeof(uint32_t));
  NativeComputePass work;
  work.label = @"Liberty frame-generation pixel coverage validation";
  work.pipeline=pipeline_;
  work.inputs.TextureAt(in.reactive,0);
  work.inputs.TextureAt(in.motion,1);
  work.inputs.TextureAt(in.depth,2);
  work.inputs.TextureAt(in.previous_depth,3);
  // Without a quality image the previous-depth validity alone is the
  // contract; bind a same-extent float image so the slot is never empty.
  const uint32_t check_quality = in.quality ? 1u : 0u;
  work.inputs.TextureAt(in.quality ? in.quality : in.reactive,4);
  work.inputs.BufferAt(record.result,0,0);
  work.inputs.BytesAt(&check_quality,sizeof(check_quality),1);
  const NSUInteger x = std::min<NSUInteger>(16, pipeline_.maxTotalThreadsPerThreadgroup);
  const NSUInteger y = std::min<NSUInteger>(16, pipeline_.maxTotalThreadsPerThreadgroup / x);
  // Full groups ensure every lane reaches both threadgroup barriers, including
  // the padded lanes of odd-sized input images.
  work.grid=MTLSizeMake((in.motion.width + x - 1) / x,
                                           (in.motion.height + y - 1) / y, 1);work.group=MTLSizeMake(x, y, 1);work.grid_is_threadgroups=true;
  if (!work.Submit(commands,error)) {return false;}
  record.owner = commands;
  record.pixels = uint32_t(in.motion.width * in.motion.height);
  record.order = ++order_;
  record.valid = true;
  current_ = slot;
  encoded_ = true;
  return true;
}

bool MotionCoverage::Finished(const Record& record) {
  return record.owner && record.owner.status == MTLCommandBufferStatusCompleted;
}

MotionCoverage::Counts MotionCoverage::Read(const Record& record) {
  std::array<uint32_t, 3> values{};
  std::memcpy(values.data(), record.result.contents, sizeof(values));
  return {values[0], values[1], values[2], record.pixels};
}

MotionCoverage::Counts MotionCoverage::LastCounts() const {
  const auto& record = records_[current_];
  if (!encoded_ || !record.valid || !Finished(record)) return {};
  return Read(record);
}

bool MotionCoverage::Complete() const {
  const auto& record = records_[current_];
  return encoded_ && record.valid && Finished(record) && Read(record).Admitted();
}

std::optional<MotionCoverage::Counts> MotionCoverage::LatestCompleted() const {
  const Record* newest = nullptr;
  for (const auto& record : records_)
    if (record.valid && Finished(record) && (!newest || record.order > newest->order))
      newest = &record;
  if (!newest) return std::nullopt;
  return Read(*newest);
}

void MotionCoverage::Forget() {
  for (auto& record : records_) record.valid = false;
  encoded_ = false;
}

}  // namespace rex::graphics::gta4_metal::temporal
