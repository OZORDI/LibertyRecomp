#pragma once

#import <Metal/Metal.h>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../gta4_native/scene/packet.h"

namespace rex::graphics::gta4_metal {
struct TextureResource;

// Describes the sampled view, not merely the render attachment it came from.
// The caller proves every subresource of this view initialized. A different
// alias interpretation or per-subresource write changes the supplied revision.
struct SceneTextureSource {
  id<MTLTexture> image = nil, storage = nil;
  uint32_t guest_handle = 0;
  uint64_t generation = 0, content = 0, subresource_revision = 0;
  uint64_t alias_generation = 0, alias_content = 0;
  bool complete_contents = false;
  std::shared_ptr<const gta4_native::scene::Submission> producer;
};

std::optional<SceneTextureSource> DescribeSceneTextureSource(uint32_t handle,
    const TextureResource& resource, id<MTLTexture> sampled_view,
    std::shared_ptr<const gta4_native::scene::Submission> producer = {},
    size_t maximum_subresources = 4096);

struct FrozenSceneTexture final : gta4_native::scene::ResourceVersion {
  id<MTLTexture> image = nil, storage = nil;
  // Weak source keys cannot keep discarded mutable outputs alive. Published
  // immutable versions survive their source and cache independently.
  __weak id<MTLTexture> source_image = nil, source_storage = nil;
  __weak id<MTLCommandBuffer> copy_commands = nil;
  uint64_t subresource_revision = 0, alias_generation = 0, alias_content = 0;
  std::shared_ptr<const gta4_native::scene::Submission> producer;
  std::shared_ptr<gta4_native::scene::Submission> completion;
};

enum class SceneTextureFreezeFailure {
  kNone, kSource, kUninitialized, kTextureType, kCommandBuffer, kOrdering,
  kWorkBudget, kMemoryBudget, kAllocation, kEncoder
};
struct SceneTextureFreezeResult {
  std::shared_ptr<const FrozenSceneTexture> version;
  SceneTextureFreezeFailure failure = SceneTextureFreezeFailure::kNone;
  explicit operator bool() const { return bool(version); }
};

// Called on the renderer's single serialized command owner. A copy is encoded
// before the consuming render pass, and owns all levels/layers of the sampled
// view. Retaining a mutable MTLTexture alone is deliberately insufficient.
class SceneTextureVersions {
 public:
  struct Statistics {
    uint64_t attempted = 0, created = 0, reused = 0, copied_subresources = 0;
    uint64_t allocated_bytes = 0;
  };
  explicit SceneTextureVersions(size_t maximum_versions = 1024,
                                size_t maximum_copy_operations = 4096)
      : maximum_versions_(maximum_versions), maximum_copy_operations_(maximum_copy_operations) {}
  SceneTextureFreezeResult Freeze(id<MTLCommandBuffer> commands, uint64_t submission_serial,
      const SceneTextureSource& source,
      const std::shared_ptr<gta4_native::scene::Budget>& budget,
      const std::function<void()>& end_render);
  void Clear() { versions_.clear(); queue_ = nil; }
  Statistics statistics() const { return stats_; }
 private:
  size_t maximum_versions_, maximum_copy_operations_;
  std::vector<std::weak_ptr<const FrozenSceneTexture>> versions_;
  __weak id<MTLCommandQueue> queue_ = nil;
  uint64_t next_version_ = 1;
  Statistics stats_;
};
}  // namespace rex::graphics::gta4_metal
