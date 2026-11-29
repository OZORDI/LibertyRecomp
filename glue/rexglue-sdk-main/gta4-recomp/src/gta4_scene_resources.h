#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>

#include <rex/graphics/gta4_native/scene_context.h>
#include <rex/graphics/gta4_native/scene_resource_stamps.h>

#include "../../src/graphics/gta4_native/scene/allocation_registry.h"

namespace gta4::scene_resources {
namespace scene = rex::graphics::gta4_native::scene;

// Storage is defined once in the guest-hook module. The Metal plugin receives
// value stamps; it must not instantiate or query its own copy of this registry.
scene::AllocationRegistry& Allocations();
void RetireOwners(uint32_t address);
void PublishResourceWrite(uint32_t resource, bool enabled = scene::UsesSceneBackend());
using PhysicalMapper = uint32_t (*)(uint32_t address, uint32_t size);
uint32_t PhysicalMapping(uint32_t address, uint32_t size);
void CaptureBoundAllocations(uint8_t* base, std::span<const uint8_t> device_snapshot,
                             scene::BoundAllocations& output);
// Refresh after acquiring the final submission transaction, before its owned
// guest copies. Stamps collected at an earlier hook may precede address reuse.
void RefreshBoundAllocations();

class ReadTransaction {
 public:
  explicit ReadTransaction(bool enabled = scene::UsesSceneBackend())
      : guard_(enabled ? Allocations().Acquire() : scene::AllocationRegistry::Guard{}) {}
  uint64_t revision() const { return Allocations().Revision(guard_); }
 private:
  scene::AllocationRegistry::Guard guard_;
};

// Install at the entry of an existing allocation hook. The return register is
// read on scope exit, including early returns from disabled audio diagnostics.
class AllocationCall {
 public:
  AllocationCall(uint32_t& result, uint32_t size, uint32_t allocator,
                 bool enabled = scene::UsesSceneBackend(), PhysicalMapper mapper = nullptr)
      : result_(result), size_(size), allocator_(allocator), enabled_(enabled),
        guard_(enabled ? Allocations().Acquire() : scene::AllocationRegistry::Guard{}), mapper_(mapper) {}
  ~AllocationCall() {
    if (enabled_ && result_) Allocations().Allocate(result_, size_, allocator_,
        mapper_ ? mapper_(result_, size_) : UINT32_MAX);
  }
 private:
  uint32_t& result_;
  uint32_t size_, allocator_;
  bool enabled_;
  scene::AllocationRegistry::Guard guard_;
  PhysicalMapper mapper_;
};

class FreeCall {
 public:
  explicit FreeCall(uint32_t address, bool enabled = scene::UsesSceneBackend(), PhysicalMapper mapper = nullptr)
      : guard_(enabled ? Allocations().Acquire() : scene::AllocationRegistry::Guard{}) {
    if (enabled) {
      if (!Allocations().Find(address, 1) && mapper) {
        if (auto alias = Allocations().FindPhysical(mapper(address, 1), 1)) address = alias->address;
      }
      RetireOwners(address);
      Allocations().Retire(address);
    }
  }
 private:
  scene::AllocationRegistry::Guard guard_;
};

// GTA IV's geometry leaf uploads remapped 3x4 rows starting at c64. A full
// effective vertex bank owns the consumed values; this snapshot additionally
// proves which subrange came from this geometry's temporary stack palette.
// Constants derived with Python from the existing 4096-byte vertex bank.
inline constexpr uint32_t kPaletteFirstRegister = 64;
inline constexpr uint32_t kPaletteMaximumRegisters = 192;
inline constexpr uint32_t kPaletteRegisterBytes = 16;
inline constexpr size_t kPaletteMaximumBytes = 3072;

struct Palette {
  uint64_t version = 0;
  uint32_t geometry = 0, prepared_pose = 0;
  uint32_t first_register = 0, register_count = 0;
  // The bytes preserve the guest representation. Compare with a copied guest
  // bank, or byte-swap each word before comparing with the Metal upload bank.
  std::array<uint8_t, kPaletteMaximumBytes> bytes{};
  bool valid = false;
  std::span<const uint8_t> payload() const {
    return valid ? std::span(bytes).first(size_t(register_count) * kPaletteRegisterBytes)
                 : std::span<const uint8_t>{};
  }
};

// A stack scope gives independent storage to nested geometry occurrences and
// cannot retain a guest pointer beyond the original leaf. The data is copied
// after remapping, while sub_828BFE48 still owns its valid stack source.
extern thread_local Palette* current_palette;
extern std::atomic<uint64_t> next_palette_version;
inline uint64_t NextPaletteVersion() {
  auto value = next_palette_version.load(std::memory_order_relaxed);
  do {
    if (value == UINT64_MAX) return 0;
  } while (!next_palette_version.compare_exchange_weak(
      value, value + 1, std::memory_order_relaxed));
  return value;
}
class PaletteScope {
 public:
  PaletteScope(uint32_t geometry, uint32_t prepared_pose,
               bool enabled = scene::UsesSceneBackend())
      : previous_(current_palette), enabled_(enabled) {
    if (!enabled_) return;
    value_.geometry = geometry;
    value_.prepared_pose = prepared_pose;
    value_.version = NextPaletteVersion();
    current_palette = &value_;
  }
  ~PaletteScope() { if (enabled_) current_palette = previous_; }
  PaletteScope(const PaletteScope&) = delete;
  PaletteScope& operator=(const PaletteScope&) = delete;
 private:
  Palette* previous_;
  bool enabled_;
  Palette value_;
};

inline bool CapturePalette(uint32_t first, uint32_t count,
                           std::span<const uint8_t> source) {
  if (!current_palette) return false;
  auto& palette = *current_palette;
  palette.valid = false;
  // Partial/out-of-range uploads cannot inherit a previous geometry's palette.
  if (!palette.version || first != kPaletteFirstRegister || !count || count > kPaletteMaximumRegisters ||
      count % 3 || source.size() != size_t(count) * kPaletteRegisterBytes) return false;
  std::memcpy(palette.bytes.data(), source.data(), source.size());
  palette.first_register = first;
  palette.register_count = count;
  palette.valid = true;
  return true;
}

inline const Palette* AppliedPalette(std::span<const uint8_t> guest_vertex_bank) {
  if (!current_palette || !current_palette->valid) return nullptr;
  const auto& palette = *current_palette;
  const size_t offset = size_t(palette.first_register) * kPaletteRegisterBytes;
  const auto payload = palette.payload();
  if (offset > guest_vertex_bank.size() || payload.size() > guest_vertex_bank.size() - offset ||
      std::memcmp(guest_vertex_bank.data() + offset, payload.data(), payload.size())) return nullptr;
  return current_palette;
}

}  // namespace gta4::scene_resources
