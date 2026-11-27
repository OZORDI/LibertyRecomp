#pragma once
#include <array>
#include <cstdint>
#include <cstring>

// The caller supplies a live guest device span. Both native cached-list replay
// and GPU ownership tests use this exact apply/restore implementation.
namespace gta4::native_replay {
constexpr uint32_t kReplayFetchStateOffset = 0x480;
// All 26 Xenos texture-fetch slots are six dwords each. Cached draw replay
// must restore the same stage span consumed by the native renderer.
constexpr uint32_t kReplayFetchStateSize = 0x270;
constexpr uint32_t kReplayShaderConstantsOffset = 0x780;
constexpr uint32_t kReplayShaderConstantsSize = 0x1E00;
// c8-c11, derived from kReplayShaderConstantsOffset + register * 16.
constexpr uint32_t kReplayVertexTransformConstantsOffset = 0x800;
constexpr uint32_t kReplayVertexTransformConstantsSize = 0x40;
// Offsets within CapturedDrawSnapshot::shader_constants. Calculated by
// /tmp/calc_cached_snapshot_offsets.py rather than by hand.
constexpr uint32_t kReplayVertexTransformSnapshotOffset = 0x80;
constexpr uint32_t kReplayVertexBooleansOffset = 0x2780;
constexpr uint32_t kReplayPixelBooleansOffset = 0x2790;
constexpr uint32_t kReplayFixedStateOffset = 0x28A0;
constexpr uint32_t kReplayFixedStateSize = 0x8FC;
struct CapturedDrawSnapshot {
  std::array<uint8_t, kReplayFetchStateSize> fetch_state{};
  std::array<uint8_t, kReplayShaderConstantsSize> shader_constants{};
  std::array<uint8_t, sizeof(uint32_t)> vertex_booleans{};
  std::array<uint8_t, sizeof(uint32_t)> pixel_booleans{};
  std::array<uint8_t, kReplayFixedStateSize> fixed_state{};
  bool valid = false;
};

inline void CaptureDrawSnapshot(uint8_t* device, CapturedDrawSnapshot& snapshot) {
  if (!device) {
    return;
  }

  std::memcpy(snapshot.fetch_state.data(), (device + kReplayFetchStateOffset),
              snapshot.fetch_state.size());
  std::memcpy(snapshot.shader_constants.data(),
              (device + kReplayShaderConstantsOffset),
              snapshot.shader_constants.size());
  std::memcpy(snapshot.vertex_booleans.data(),
              (device + kReplayVertexBooleansOffset),
              snapshot.vertex_booleans.size());
  std::memcpy(snapshot.pixel_booleans.data(),
              (device + kReplayPixelBooleansOffset),
              snapshot.pixel_booleans.size());
  std::memcpy(snapshot.fixed_state.data(), (device + kReplayFixedStateOffset),
              snapshot.fixed_state.size());
  snapshot.valid = true;
}

// Difference is symmetric. Legacy replay compares the installed snapshot with
// the saved live values. Native replay compares untouched live values with
// the owned snapshot and produces the same guest-visible dirty words.
inline void MarkReplayConstantChanges(uint8_t* device, const CapturedDrawSnapshot& other) {
  // Replay publishes the temporary constants to the renderer. Restoring the
  // CPU bytes alone leaves its delta state at the replay value. Mark exactly
  // the restored float groups and booleans for the next ordinary submission.
  // These are the same MSB-first, four-register groups as NativeConstantDirtyLayout.
  constexpr size_t kVertexBytes = 0x1000;
  constexpr size_t kPixelBytes = 0xE00;
  constexpr size_t kGroupBytes = 64;
  static_assert(kReplayShaderConstantsSize == kVertexBytes + kPixelBytes);
  std::array<uint64_t, 5> restored_dirty{};
  const uint8_t* applied = device + kReplayShaderConstantsOffset;
  const auto changed_groups = [&](size_t start, size_t size) {
    const uint8_t* before = applied + start;
    const uint8_t* after = other.shader_constants.data() + start;
    uint64_t mask = 0;
    if (std::memcmp(before, after, size) != 0) {
      for (size_t offset = 0; offset < size; offset += kGroupBytes) {
        if (std::memcmp(before + offset, after + offset, kGroupBytes) != 0) {
          mask |= (uint64_t{1} << 63) >> (offset / kGroupBytes);
        }
      }
    }
    return mask;
  };
  restored_dirty[0] = changed_groups(0, kVertexBytes);
  restored_dirty[1] = changed_groups(kVertexBytes, kPixelBytes);
  if (std::memcmp((device + kReplayVertexBooleansOffset),
                  other.vertex_booleans.data(), other.vertex_booleans.size()) != 0 ||
      std::memcmp((device + kReplayPixelBooleansOffset),
                  other.pixel_booleans.data(), other.pixel_booleans.size()) != 0) {
    restored_dirty[4] = uint64_t{1} << 56;
  }

  // Keep pre-existing dirty work. The packed guest words are big-endian;
  // memcpy avoids adding alignment assumptions to the restoration scope.
  for (size_t word = 0; word < restored_dirty.size(); ++word) {
    if (!restored_dirty[word]) continue;
    uint8_t* destination = (device + word * sizeof(uint64_t));
    uint64_t guest_word;
    std::memcpy(&guest_word, destination, sizeof(guest_word));
    guest_word |= __builtin_bswap64(restored_dirty[word]);
    std::memcpy(destination, &guest_word, sizeof(guest_word));
  }
}

class ScopedReplayDrawState {
 public:
  ScopedReplayDrawState(uint8_t* device, const CapturedDrawSnapshot& snapshot)
      : device_(device), active_(device && snapshot.valid) {
    if (!active_) {
      return;
    }

    std::memcpy(backup_.fetch_state.data(), (device_ + kReplayFetchStateOffset),
                backup_.fetch_state.size());
    std::memcpy(backup_.shader_constants.data(),
                (device_ + kReplayShaderConstantsOffset),
                backup_.shader_constants.size());
    std::memcpy(backup_.vertex_booleans.data(),
                (device_ + kReplayVertexBooleansOffset),
                backup_.vertex_booleans.size());
    std::memcpy(backup_.pixel_booleans.data(),
                (device_ + kReplayPixelBooleansOffset),
                backup_.pixel_booleans.size());
    std::memcpy(backup_.fixed_state.data(), (device_ + kReplayFixedStateOffset),
                backup_.fixed_state.size());

    std::memcpy((device_ + kReplayFetchStateOffset), snapshot.fetch_state.data(),
                snapshot.fetch_state.size());
    std::memcpy((device_ + kReplayShaderConstantsOffset),
                snapshot.shader_constants.data(), snapshot.shader_constants.size());
    std::memcpy((device_ + kReplayVertexBooleansOffset),
                snapshot.vertex_booleans.data(), snapshot.vertex_booleans.size());
    std::memcpy((device_ + kReplayPixelBooleansOffset),
                snapshot.pixel_booleans.data(), snapshot.pixel_booleans.size());
    std::memcpy((device_ + kReplayFixedStateOffset), snapshot.fixed_state.data(),
                snapshot.fixed_state.size());
  }

  ~ScopedReplayDrawState() {
    if (!active_) {
      return;
    }

    MarkReplayConstantChanges(device_, backup_);
    std::memcpy((device_ + kReplayFetchStateOffset), backup_.fetch_state.data(),
                backup_.fetch_state.size());
    std::memcpy((device_ + kReplayShaderConstantsOffset),
                backup_.shader_constants.data(), backup_.shader_constants.size());
    std::memcpy((device_ + kReplayVertexBooleansOffset),
                backup_.vertex_booleans.data(), backup_.vertex_booleans.size());
    std::memcpy((device_ + kReplayPixelBooleansOffset),
                backup_.pixel_booleans.data(), backup_.pixel_booleans.size());
    std::memcpy((device_ + kReplayFixedStateOffset), backup_.fixed_state.data(),
                backup_.fixed_state.size());


  }

  ScopedReplayDrawState(const ScopedReplayDrawState&) = delete;
  ScopedReplayDrawState& operator=(const ScopedReplayDrawState&) = delete;

 private:
  uint8_t* device_ = nullptr;
  bool active_ = false;
  CapturedDrawSnapshot backup_;
};

}  // namespace gta4::native_replay
