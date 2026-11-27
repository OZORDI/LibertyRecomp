#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <rex/graphics/gta4_native/title_commands.h>

namespace rex::graphics::gta4_native::scene {
// Value-only transport from the guest-hook module to renderer consumers.
// A zero generation is unknown. Physical addresses are supplied only from
// observed physical-heap mappings, never by inventing a virtual alias.
struct AllocationStamp {
  uint32_t allocation_base = 0, allocation_size = 0;
  uint32_t physical_base = UINT32_MAX, reserved = 0;
  uint64_t generation = 0, content = 0;
  bool Valid() const {
    if (reserved) return false;
    if (!generation)
      return !allocation_base && !allocation_size && physical_base == UINT32_MAX && !content;
    return allocation_base && allocation_size && content &&
        uint64_t(allocation_base) + allocation_size <= uint64_t(UINT32_MAX) + 1 &&
        (physical_base == UINT32_MAX ||
         uint64_t(physical_base) + allocation_size <= uint64_t(UINT32_MAX) + 1);
  }
  bool ContainsVirtual(uint32_t address, size_t bytes) const {
    return generation && bytes && address >= allocation_base &&
        uint64_t(address) - allocation_base < allocation_size &&
        bytes <= allocation_size - (uint64_t(address) - allocation_base);
  }
  bool ContainsPhysical(uint32_t address, size_t bytes) const {
    return generation && physical_base != UINT32_MAX && bytes && address >= physical_base &&
        uint64_t(address) - physical_base < allocation_size &&
        bytes <= allocation_size - (uint64_t(address) - physical_base);
  }
  bool operator==(const AllocationStamp&) const = default;
};
struct BufferAllocationStamps {
  AllocationStamp header, payload;
  bool operator==(const BufferAllocationStamps&) const = default;
};
struct TextureAllocationStamps {
  AllocationStamp header, base, mips;
  bool operator==(const TextureAllocationStamps&) const = default;
};
struct BoundAllocations {
  std::array<BufferAllocationStamps, kVertexStreamCount> vertices;
  BufferAllocationStamps indices;
  std::array<TextureAllocationStamps, kTextureStageCount> textures;
  bool Valid() const {
    for (const auto& vertex : vertices)
      if (!vertex.header.Valid() || !vertex.payload.Valid()) return false;
    if (!indices.header.Valid() || !indices.payload.Valid()) return false;
    for (const auto& texture : textures)
      if (!texture.header.Valid() || !texture.base.Valid() || !texture.mips.Valid()) return false;
    return true;
  }
  bool operator==(const BoundAllocations&) const = default;
};
static_assert(sizeof(AllocationStamp) == 32);
static_assert(sizeof(BoundAllocations) == 3648);
static_assert(std::is_trivially_copyable_v<BoundAllocations>);
}  // namespace rex::graphics::gta4_native::scene
