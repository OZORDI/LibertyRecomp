#pragma once
#include "gta4_scene_producer.h"

namespace gta4::scene_producer {
// The material keeps the words owned by each setter. Packed settings shared
// by multiple setters are copied as complete words *after* their update.
class RasterInputs {
 public:
  using State = rex::graphics::gta4_native::core::FixedFunctionState;
  void Changed(const uint8_t* device, RasterGroup group) {
    using namespace rex::graphics::gta4_native::core;
    const auto copy = [&](size_t offset, size_t size) {
      auto* target = words_.data() + (offset - kClipPlane0Offset);
      if (std::memcmp(target, device + offset, size)) {
        std::memcpy(target, device + offset, size);
        dirty_ = true;
      }
    };
    switch (group) {
      case RasterGroup::kSetup: copy(kCullModePackedOffset, 4); break;
      case RasterGroup::kAlpha: copy(kAlphaTestFunctionPackedOffset, 4); break;
      case RasterGroup::kBlend:
        copy(kBlendControlOffset, 4); copy(kHardwareBlendPackedOffsets.front(), 4);
        copy(kHardwareBlendPackedOffsets[1], 12); break;
      case RasterGroup::kAlphaReference: copy(kAlphaReferenceOffset, 4); break;
      case RasterGroup::kBlendConstants: copy(kBlendConstantsOffset, 16); break;
      case RasterGroup::kDepth:
        copy(kDepthStencilPackedOffset, 4); copy(kDepthEnableOffset, 8); break;
      case RasterGroup::kStencil: copy(kBackStencilWriteMaskOffset - 1, 8); break;
      case RasterGroup::kClip: copy(kClipControlPackedOffset, 4); break;
      case RasterGroup::kClipPlane: copy(kClipPlane0Offset, 16); break;
      case RasterGroup::kBias: copy(kDepthBiasOffset, 16); copy(kCullModePackedOffset, 4); break;
      case RasterGroup::kMask: copy(kSampleMaskOffset, 4); break;
      case RasterGroup::kColor: copy(kPackedColorWriteMaskOffset, 4); break;
      case RasterGroup::kScissor:
        copy(kPackedWindowOffset, 12); copy(kScissorEnableOffset, 4);
        copy(kScissorLeftOffset, 16); break;
      case RasterGroup::kViewport: copy(kViewportXOffset, 24); break;
      case RasterGroup::kAll:
        copy(kClipPlane0Offset, words_.size()); break;
    }
  }
  uint32_t Word(size_t offset) const {
    return rex::graphics::gta4_native::core::LoadGuestWord(words_, offset - kFirst);
  }
  const State& Evaluated() {
    if (dirty_) {
      state_ = rex::graphics::gta4_native::core::DecodeFixedState(words_, kFirst);
      dirty_ = false;
    }
    return state_;
  }
 private:
  static constexpr auto kFirst = rex::graphics::gta4_native::core::kClipPlane0Offset;
  static constexpr auto kLast = rex::graphics::gta4_native::core::kScissorBottomOffset;
  std::array<uint8_t, kLast + sizeof(uint32_t) - kFirst> words_{};
  State state_{};
  bool dirty_ = true;
};
} // namespace gta4::scene_producer
