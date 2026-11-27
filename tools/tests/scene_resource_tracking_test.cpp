#include "../../glue/rexglue-sdk-main/src/graphics/gta4_native/scene/allocation_tracking.h"

#include <cassert>
#include <cstdio>

using rex::graphics::gta4_native::scene::AllocationTracking;
using Action = AllocationTracking::Action;

static AllocationTracking::Source Buffer(uint32_t handle, uint64_t generation) {
  AllocationTracking::Source source;
  source.handle = handle;
  source.allocations = {{{handle, 128, UINT32_MAX, 0, generation, 1},
                        {0x100000, 4096, 0x1000, 0, generation, 1}, {}}};
  source.required = {true, true, false};
  return source;
}

static void AddressReuseAndMutation() {
  AllocationTracking tracker;
  auto source = Buffer(0x1000, 1);
  assert(tracker.Observe(source).action == Action::kValidateContents);
  assert(tracker.Observe(source).action == Action::kKeep);
  source.allocations[1].content = 2;
  assert(tracker.Observe(source).action == Action::kValidateContents);
  assert(tracker.Observe(source).action == Action::kKeep);
  source.allocations[1].generation = 2;
  assert(tracker.Observe(source).action == Action::kRetireLifetime);
  assert(tracker.Observe(source).action == Action::kKeep);
  source.allocations[0].generation = 3;
  assert(tracker.Observe(source).action == Action::kRetireLifetime);
}

static void UnknownCannotAuthorizeCpuReuse() {
  AllocationTracking tracker;
  auto source = Buffer(0x1000, 1);
  tracker.Observe(source);
  const auto known = source.allocations[1];
  source.allocations[1] = {};
  auto result = tracker.Observe(source);
  assert(!result.complete && result.action == Action::kValidateContents);
  assert(tracker.Observe(source).action == Action::kValidateContents);
  source.allocations[1] = known;
  source.allocations[1].generation = 2;
  // The missing interval did not erase the last known allocation lifetime.
  assert(tracker.Observe(source).action == Action::kRetireLifetime);
}

static void GpuOutputsRequireProofBeforeRetirement() {
  AllocationTracking tracker;
  auto source = Buffer(0x1000, 1);
  source.kind = AllocationTracking::Kind::kTexture;
  source.gpu_produced = true;
  source.required = {true, false, false};
  source.cached_host_version = 10;
  auto result = tracker.Observe(source);
  assert(result.action == Action::kKeep && result.gpu_ambiguous);
  assert(tracker.Observe(source).gpu_ambiguous);
  source.cached_host_version = 11;
  assert(!tracker.Observe(source).gpu_ambiguous);
  source.allocations[0].generation = 2;
  result = tracker.Observe(source);
  assert(result.action == Action::kRetireLifetime && !result.gpu_ambiguous);
  source.cached_host_version = 12;
  assert(tracker.Observe(source).action == Action::kKeep);
  source.allocations[0].generation = 3;
  source.cached_host_version = 13;
  result = tracker.Observe(source);
  assert(result.action == Action::kKeep && result.gpu_ambiguous);
  assert(tracker.Observe(source).gpu_ambiguous);
  source.cached_host_version = 14;
  assert(!tracker.Observe(source).gpu_ambiguous);
  source.allocations[0] = {};
  result = tracker.Observe(source);
  assert(!result.complete && result.action == Action::kKeep && result.gpu_ambiguous);
}

static void BoundedCacheAndAdmission() {
  AllocationTracking tracker(1);
  auto first = Buffer(0x1000, 1), next = Buffer(0x2000, 2);
  tracker.Observe(first);
  tracker.Observe(next);
  assert(tracker.statistics().entries == 1 && tracker.statistics().peak_entries == 1);
  assert(tracker.Observe(first).action == Action::kValidateContents);
  assert(tracker.statistics().evictions == 2);
  tracker.Forget(first.handle);
  assert(tracker.statistics().entries == 0);
  AllocationTracking disabled(0);
  const auto result = disabled.Observe(first);
  assert(result.action == Action::kValidateContents && result.capacity_failure);
  assert(disabled.Observe(first).action == Action::kValidateContents);
  assert(disabled.statistics().entries == 0);
}

int main() {
  AddressReuseAndMutation();
  UnknownCannotAuthorizeCpuReuse();
  GpuOutputsRequireProofBeforeRetirement();
  BoundedCacheAndAdmission();
  std::puts("scene allocation tracking: mutation, address reuse, unknown evidence, GPU ordering and bounded fallback passed");
}
