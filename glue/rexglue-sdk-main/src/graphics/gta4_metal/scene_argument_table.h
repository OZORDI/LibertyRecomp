#pragma once
#include "../gta4_native/scene/packet.h"
#include <array>
#include <xxhash.h>

namespace rex::graphics::gta4_metal {
using SceneArgumentTable = std::array<std::array<uint64_t, gta4_native::kTextureStageCount>, 5>;

// A material binding tuple is one immutable value, not an inline copy in every
// draw and execution record. This is the native Metal counterpart of Skate's
// GetTableSet cache; physical resources still have their own completion owners.
class SceneArgumentTables {
 public:
  static constexpr size_t kSlots = 256;
  struct Statistics { uint64_t created = 0, reused = 0; };
  std::shared_ptr<const gta4_native::scene::Bytes> Capture(
      const SceneArgumentTable& table, const std::shared_ptr<gta4_native::scene::Budget>& budget) {
    if (!budget) return {};
    const auto bytes = std::span(reinterpret_cast<const uint8_t*>(table.data()), sizeof(table));
    auto& entry = entries_[XXH3_64bits(bytes.data(), bytes.size()) % entries_.size()];
    auto previous = entry.lock();
    if (previous && (!previous->charge || previous->charge->owner != budget)) previous.reset();
    // CopyBytes compares every byte. Hash/index collisions can miss the cache,
    // never substitute a different texture, sampler, or recycled resource ID.
    auto result = gta4_native::scene::CopyBytes(budget, bytes, previous);
    if (result) {
      if (result == previous) ++statistics_.reused;
      else ++statistics_.created;
      entry = result;
    }
    return result;
  }
  Statistics statistics() const { return statistics_; }
  void Clear() { entries_ = {}; }
 private:
  // Weak slots bound cache metadata and cannot pin obsolete frame resources.
  std::array<std::weak_ptr<const gta4_native::scene::Bytes>, kSlots> entries_{};
  Statistics statistics_{};
};
}  // namespace rex::graphics::gta4_metal
