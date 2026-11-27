#pragma once

#include <span>
#include "../gta4_native/scene/input.h"
#include <rex/graphics/gta4_native/scene_context.h>
#include "../gta4_native/scene/allocation_tracking.h"

namespace rex::graphics::gta4_metal {
class ResourceStore;

class SceneResourceTracking {
 public:
  struct Result {
    size_t content_validations = 0, lifetime_retirements = 0;
    size_t incomplete = 0, ambiguous_gpu = 0, capacity_failures = 0;
  };
  // Invoke before material binding lookup, asynchronous preparation, or buffer
  // conversion while the final guest-copy transaction remains held.
  Result Apply(ResourceStore&, const gta4_native::scene::Input&);
  Result Apply(ResourceStore& resources, const gta4_native::scene::Context& context,
               std::span<const uint8_t> device_snapshot);
  void Forget(uint32_t handle) { tracker_.Forget(handle); }
  void Clear() { tracker_.Clear(); }
  auto statistics() const { return tracker_.statistics(); }
 private:
  gta4_native::scene::AllocationTracking tracker_;
};
}  // namespace rex::graphics::gta4_metal
