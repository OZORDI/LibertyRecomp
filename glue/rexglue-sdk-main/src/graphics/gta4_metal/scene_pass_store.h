#pragma once
#import <Metal/Metal.h>
#include "scene_frame.h"
#include <array>
#include <string>

namespace rex::graphics::gta4_metal {
class NativeMsaaResolve;

// Store actions of one open scene render pass. Begin() creates every attachment
// with MTLStoreActionUnknown; End() decides each one before endEncoding:
//  - DontCare when the attachment's next use replaces it without observing it,
//    either later in this encoder group (`next`) or, when the group never uses
//    it again, later in the publication (FrameLiveness);
//  - Store otherwise.
// The colour attachment that is a folded MSAA resolve's source resolves into
// its destination on the group's last pass (MultisampleResolve when the samples
// are discardable, StoreAndMultisampleResolve otherwise). Float16 resolves first
// clamp every sample in tile memory exactly as pack_resolve_color does.
class PassStores {
 public:
  enum class Next : uint8_t { kNone, kReplaces, kUses };
  void Begin(MTLRenderPassDescriptor* descriptor, const NativeMsaaResolve* fold);
  // `next(id<MTLTexture>) -> Next`: first use by the rest of this encoder group.
  // `group_entry`: last frame entry encoded by this group. `last`: no further
  // pass follows in this group, so a pending fold may resolve here.
  // Returns true when the fold resolved in this pass.
  template <class NextUse>
  bool End(id<MTLRenderCommandEncoder> encoder, NextUse&& next, const SceneFrameExecution& execution,
           size_t group_entry, bool last) {
    bool resolved = false;
    for (size_t i = 0; i < colors_.size(); ++i) if (colors_[i]) {
      if (NSInteger(i) == fold_index_ && last) {
        resolved = FinishFold(encoder, execution, group_entry);
        if (resolved) continue;
      }
      [encoder setColorStoreAction:Discardable(colors_[i], next(colors_[i]), execution, group_entry)
                                       ? MTLStoreActionDontCare : MTLStoreActionStore
                           atIndex:i];
    }
    if (depth_) {
      const bool discard = Discardable(depth_, next(depth_), execution, group_entry);
      [encoder setDepthStoreAction:discard ? MTLStoreActionDontCare : MTLStoreActionStore];
      if (stencil_) [encoder setStencilStoreAction:discard ? MTLStoreActionDontCare : MTLStoreActionStore];
    }
    *this = PassStores{};
    return resolved;
  }

 private:
  bool Discardable(id<MTLTexture>, Next, const SceneFrameExecution&, size_t entry) const noexcept;
  bool FinishFold(id<MTLRenderCommandEncoder>, const SceneFrameExecution&, size_t group_entry);
  std::array<id<MTLTexture>, 8> colors_{};
  std::array<MTLPixelFormat, 8> formats_{};
  id<MTLTexture> depth_ = nil;
  bool stencil_ = false;
  NSUInteger samples_ = 1;
  const NativeMsaaResolve* fold_ = nullptr;
  NSInteger fold_index_ = -1;
};

// Tile pipeline clamping colour attachment `index` of a pass with these
// attachment formats (Inf -> +/-65504, NaN -> 0) in every sample.
id<MTLRenderPipelineState> SanitizeTilePipeline(id<MTLLibrary>, const std::array<MTLPixelFormat, 8>&,
                                                NSUInteger samples, NSUInteger index, std::string& error);
}  // namespace rex::graphics::gta4_metal
