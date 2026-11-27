#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <latch>
#include <thread>
#include <vector>

#include "../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_scene_resources.h"

using rex::graphics::gta4_native::scene::AllocationRegistry;
namespace resources = gta4::scene_resources;

static void MutationReleaseAndReuse() {
  AllocationRegistry registry;
  std::array<uint8_t, 128> guest;
  guest.fill(7);
  auto original = registry.Allocate(0x1000, guest.size(), 0x821B3510);
  assert(original && registry.Find(0x1020, 16) == original);
  assert(!registry.Find(0x1020, 128));
  std::vector<uint8_t> owned;
  {
    auto read = registry.Acquire();
    assert(registry.IsCurrent(original));
    owned.assign(guest.begin(), guest.end());
  }
  registry.Written(0x1020, 16);
  auto changed = registry.Find(0x1000, guest.size());
  assert(changed && changed->generation == original->generation);
  assert(changed->content != original->content && !registry.IsCurrent(original));
  registry.Retire(0x1000);
  assert(!registry.Find(0x1000, guest.size()));
  guest.fill(99);
  auto replacement = registry.Allocate(0x1000, guest.size(), 0x821B3538);
  assert(replacement && replacement->generation != original->generation);
  assert(replacement->generation != changed->generation);
  assert(!registry.IsCurrent(changed));
  for (auto value : owned) assert(value == 7);
}

static void BoundedRetainedGenerations() {
  AllocationRegistry registry(2);
  auto first = registry.Allocate(0x1000, 128);
  auto second = registry.Allocate(0x2000, 128);
  registry.Retire(0x1000);
  registry.Retire(0x2000);
  assert(registry.statistics().resident_records == 0);
  assert(registry.statistics().retained_records == 2);
  assert(!registry.Allocate(0x3000, 128));
  assert(first->address == 0x1000 && second->address == 0x2000);
  first.reset();
  auto third = registry.Allocate(0x3000, 128);
  assert(third && registry.statistics().peak_records == 2);
  assert(registry.statistics().admission_failures == 1);
}

static void OverlapAndMalformedRanges() {
  AllocationRegistry registry;
  auto first = registry.Allocate(0x1000, 128);
  auto overlap = registry.Allocate(0x1040, 128);
  assert(overlap && !registry.IsCurrent(first));
  assert(!registry.Find(0x1000, 1));
  assert(registry.Find(0x1070, 1) == overlap);
  registry.Retire(0x1070);
  assert(!registry.IsCurrent(overlap));
  assert(!registry.Allocate(0, 16));
  assert(!registry.Allocate(UINT32_MAX, 2));
  assert(!registry.Allocate(0x1000, 0));
  assert(!registry.Find(UINT32_MAX, SIZE_MAX));
  auto terminal = registry.Allocate(UINT32_MAX, 1);
  assert(terminal && registry.Find(UINT32_MAX, 1) == terminal);
  registry.RetireRange(UINT32_MAX, 1);
  assert(!registry.IsCurrent(terminal));
}

static void FreeCannotCrossOwnedCopy() {
  AllocationRegistry registry;
  std::array<uint8_t, 128> source;
  source.fill(31);
  auto version = registry.Allocate(0x1000, source.size());
  std::vector<uint8_t> owned;
  std::atomic<bool> freed{false};
  std::latch entered(1);
  auto read = registry.Acquire();
  std::thread release([&] {
    entered.count_down();
    auto mutation = registry.Acquire();
    registry.Retire(0x1000);
    source.fill(0);
    freed.store(true, std::memory_order_release);
  });
  entered.wait();
  assert(!freed.load(std::memory_order_acquire));
  assert(registry.IsCurrent(version));
  owned.assign(source.begin(), source.end());
  read.unlock();
  release.join();
  assert(freed.load(std::memory_order_acquire));
  assert(!registry.IsCurrent(version));
  for (auto value : owned) assert(value == 31);
}

static void FailedDirtyAdmissionRevokesLookup() {
  AllocationRegistry registry(1);
  auto original = registry.Allocate(0x1000, 128);
  registry.Written(0x1000, 16);
  assert(original && !registry.IsCurrent(original));
  assert(!registry.Find(0x1000, 128));
  assert(original->content == 1);
}

static void TransientRemappedPalette() {
  std::array<uint8_t, 48> stack;
  stack.fill(21);
  assert(!resources::current_palette);
  {
    resources::PaletteScope outer(0x1000, 0x2000, true);
    auto* palette = resources::current_palette;
    assert(resources::CapturePalette(64, 3, stack));
    auto saved = *palette;
    stack.fill(42);
    assert(saved.valid && saved.register_count == 3);
    for (auto value : palette->payload()) assert(value == 21);
    std::array<uint8_t, 4096> applied_bank{};
    std::memcpy(applied_bank.data() + 1024, palette->payload().data(), palette->payload().size());
    assert(resources::AppliedPalette(applied_bank) == palette);
    applied_bank[1024] = 0;
    assert(!resources::AppliedPalette(applied_bank));
    assert(!resources::AppliedPalette({}));
    {
      resources::PaletteScope inner(0x3000, 0x4000, true);
      assert(resources::current_palette != palette);
      assert(resources::current_palette->version != saved.version);
      assert(resources::CapturePalette(64, 3, stack));
      for (auto value : resources::current_palette->payload()) assert(value == 42);
      assert(!resources::CapturePalette(64, 2, stack));
      assert(!resources::current_palette->valid);
    }
    assert(resources::current_palette == palette && palette->valid);
    assert(palette->geometry == 0x1000 && palette->prepared_pose == 0x2000);
    assert(palette->version == saved.version);
  }
  assert(!resources::current_palette);
}

static void AllocatorHookScope() {
  uint32_t result = 128;
  {
    resources::AllocationCall allocation(result, result, 0x821B3510, true);
    result = 0x1000;
  }
  auto original = resources::Allocations().Find(0x1000, 128);
  assert(original && original->allocator == 0x821B3510);
  resources::PublishResourceWrite(0x1000, false);
  assert(resources::Allocations().Find(0x1000, 128) == original);
  resources::PublishResourceWrite(0x1000, true);
  auto written = resources::Allocations().Find(0x1000, 128);
  assert(written && written->generation == original->generation && written->content != original->content);
  assert(original->content == 1);
  {
    resources::FreeCall freeing(0x1000, true);
    assert(!resources::Allocations().IsCurrent(original));
  }
}

static void ProvenPhysicalAliases() {
  AllocationRegistry registry;
  // The E-segment mapping in PhysicalHeap includes an extra page; guessing an
  // A-prefix from the virtual low bits would select the wrong allocation.
  auto first = registry.Allocate(0xE0200000, 128, 0x821B3538, 0x201000);
  assert(first && registry.FindPhysical(0x201000, 128) == first);
  assert(!registry.FindPhysical(0x200000, 1));
  auto next = registry.Allocate(0xA0201000, 128, 0x821B3538, 0x201000);
  assert(next && !registry.IsCurrent(first));
  assert(registry.FindPhysical(0x201000, 128) == next);
  registry.Written(0xA0201000, 16);
  auto written = registry.FindPhysical(0x201000, 128);
  assert(written && written->generation == next->generation && written->content != next->content);
  registry.Retire(0xA0201000);
  assert(!registry.FindPhysical(0x201000, 1));
  auto unproved = registry.Allocate(0xA0201000, 128);
  assert(unproved && !registry.FindPhysical(0x201000, 1));
  rex::graphics::gta4_native::scene::AllocationStamp stamp{
      first->address, first->size, first->physical_address, 0, first->generation, first->content};
  assert(stamp.ContainsPhysical(0x201000, 128));
  assert(stamp.ContainsVirtual(0xE0200000, 128));
  assert(!stamp.ContainsPhysical(0x201000, SIZE_MAX));
  assert(!stamp.ContainsVirtual(0xE0200000, SIZE_MAX));
}

static void AllocationEnvelopeValidation() {
  namespace scene = rex::graphics::gta4_native::scene;
  scene::Context original;
  original.allocations.vertices[0].payload = {0xE0200000, 128, 0x201000, 0, 4, 7};
  original.allocations.textures[1].mips = {0xA0201000, 128, 0x201000, 0, 9, 1};
  std::array<uint8_t, 8192> storage{};
  const uint32_t payload = 42;
  const size_t packed = scene::Pack(storage, &payload, sizeof(payload), 1, original);
  assert(packed);
  auto unpack = [&](scene::Context& copy) {
    const void* command = storage.data();
    size_t size = packed;
    uint32_t abi = scene::kEnvelopeAbi;
    const bool valid = scene::Unpack(command, size, abi, copy);
    if (valid) {
      assert(abi == 1 && size == sizeof(payload));
      uint32_t actual = 0;
      std::memcpy(&actual, command, sizeof(actual));
      assert(actual == payload);
    }
    return valid;
  };
  scene::Context copy;
  assert(unpack(copy) && copy == original);
  scene::Envelope envelope;
  std::memcpy(&envelope, storage.data(), sizeof(envelope));
  assert(envelope.version == 3);
  auto reject = [&](const scene::Envelope& invalid) {
    std::memcpy(storage.data(), &invalid, sizeof(invalid));
    assert(!unpack(copy) && copy == original);
  };
  auto invalid = envelope;
  invalid.context.allocations.vertices[0].payload.physical_base = 0xFFFFFFC0;
  reject(invalid);
  invalid = envelope;
  invalid.context.allocations.indices.payload.allocation_size = 1;
  reject(invalid);
  invalid = envelope;
  invalid.context.allocations.textures[1].mips.reserved = 1;
  reject(invalid);
  invalid = envelope;
  invalid.context.allocations.vertices[0].payload.content = 0;
  reject(invalid);
  invalid = envelope;
  invalid.version = 2;
  reject(invalid);
}

int main() {
  MutationReleaseAndReuse();
  BoundedRetainedGenerations();
  OverlapAndMalformedRanges();
  FreeCannotCrossOwnedCopy();
  FailedDirtyAdmissionRevokesLookup();
  TransientRemappedPalette();
  AllocatorHookScope();
  ProvenPhysicalAliases();
  AllocationEnvelopeValidation();
  std::puts("scene resource ownership: mutation, reuse, bounded retirement, copy/free exclusion, palette scope passed");
}
