#include "gta4_scene_resources.h"
#include "gta4_scene_identity.h"

namespace gta4::scene_resources {
scene::AllocationRegistry& Allocations() {
  static scene::AllocationRegistry registry;
  return registry;
}
thread_local Palette* current_palette = nullptr;
std::atomic<uint64_t> next_palette_version{1};
void RetireOwners(uint32_t address) {
  if (!address) return;
  auto allocation = Allocations().Find(address, 1);
  if (allocation) scene_identity::registry.DestroyRange(allocation->address, allocation->size);
  else scene_identity::registry.Destroy(address);
}
void PublishResourceWrite(uint32_t resource, bool enabled) {
  // A completed write lock publishes the containing header allocation. This
  // conservatively invalidates other resource headers sharing the allocation
  // without guessing the lock's virtual/physical payload alias.
  if (enabled && resource) Allocations().Written(resource, 32);
}
}  // namespace gta4::scene_resources
