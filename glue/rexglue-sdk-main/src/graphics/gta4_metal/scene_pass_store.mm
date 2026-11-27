#include "scene_pass_store.h"
#include "scene_native_pass.h"
#include <mutex>
#include <unordered_map>

namespace rex::graphics::gta4_metal {
void PassStores::Begin(MTLRenderPassDescriptor* descriptor, const NativeMsaaResolve* fold) {
  *this = PassStores{};
  fold_ = fold;
  for (NSUInteger i = 0; i < colors_.size(); ++i) {
    auto attachment = descriptor.colorAttachments[i];
    id<MTLTexture> texture = attachment.texture;
    if (!texture) continue;
    colors_[i] = texture; formats_[i] = texture.pixelFormat; samples_ = texture.sampleCount;
    attachment.storeAction = MTLStoreActionUnknown;
    if (fold && texture == fold->source && fold_index_ < 0 && !attachment.resolveTexture) {
      attachment.resolveTexture = fold->destination;
      attachment.resolveLevel = fold->level; attachment.resolveSlice = fold->slice;
      fold_index_ = NSInteger(i);
    }
  }
  if (id<MTLTexture> depth = descriptor.depthAttachment.texture) {
    depth_ = depth; samples_ = depth.sampleCount;
    descriptor.depthAttachment.storeAction = MTLStoreActionUnknown;
    if (descriptor.stencilAttachment.texture) {
      stencil_ = true; descriptor.stencilAttachment.storeAction = MTLStoreActionUnknown;
    }
  }
}

bool PassStores::Discardable(id<MTLTexture> texture, Next next, const SceneFrameExecution& execution,
                             size_t entry) const noexcept {
  const bool discard = next == Next::kReplaces ||
      (next == Next::kNone && execution.liveness && execution.liveness->DiscardableAfter(texture, entry));
  if (discard) DiscardedAttachmentStores().fetch_add(1, std::memory_order_relaxed);
  return discard;
}

bool PassStores::FinishFold(id<MTLRenderCommandEncoder> encoder, const SceneFrameExecution& execution,
                            size_t group_entry) {
  if (!fold_ || fold_index_ < 0) return false;
  if (fold_->sanitize) {
    std::string error;
    auto pipeline = SanitizeTilePipeline(fold_->library, formats_, samples_, NSUInteger(fold_index_), error);
    if (!pipeline) return false;  // the standalone shader resolve still runs
    [encoder setRenderPipelineState:pipeline];
    [encoder dispatchThreadsPerTile:MTLSizeMake(encoder.tileWidth, encoder.tileHeight, 1)];
  }
  // The resolve entry itself is the source's next reader; look past it.
  const bool discard = fold_->source_fully_cleared ||
      (execution.liveness && execution.liveness->DiscardableAfter(fold_->source, group_entry + 1));
  if (discard) DiscardedAttachmentStores().fetch_add(1, std::memory_order_relaxed);
  [encoder setColorStoreAction:discard ? MTLStoreActionMultisampleResolve : MTLStoreActionStoreAndMultisampleResolve
                       atIndex:NSUInteger(fold_index_)];
  FoldedMsaaResolves().fetch_add(1, std::memory_order_relaxed);
  return true;
}

id<MTLRenderPipelineState> SanitizeTilePipeline(id<MTLLibrary> library, const std::array<MTLPixelFormat, 8>& formats,
                                                NSUInteger samples, NSUInteger index, std::string& error) {
  if (!library || index >= formats.size()) { error = "Tile sanitize has no library"; return nil; }
  struct Key {
    std::array<MTLPixelFormat, 8> formats; NSUInteger samples, index;
    bool operator==(const Key&) const = default;
  };
  struct Hash {
    size_t operator()(const Key& key) const noexcept {
      size_t value = key.samples * 131 + key.index;
      for (auto format : key.formats) value = value * 1000003u ^ size_t(format);
      return value;
    }
  };
  static std::mutex mutex;
  static std::unordered_map<Key, id<MTLRenderPipelineState>, Hash> cache;
  const Key key{formats, samples, index};
  std::lock_guard lock(mutex);
  if (const auto found = cache.find(key); found != cache.end()) return found->second;
  id<MTLDevice> device = library.device;
  if (![device supportsFamily:MTLGPUFamilyApple4]) { error = "Tile shaders are unavailable"; cache[key] = nil; return nil; }
  NSString* name = [NSString stringWithFormat:@"liberty_sanitize_f16_tile%lu", (unsigned long)index];
  id<MTLFunction> function = [library newFunctionWithName:name];
  if (!function) { error = "Tile sanitize function is missing"; cache[key] = nil; return nil; }
  auto descriptor = [MTLTileRenderPipelineDescriptor new];
  descriptor.label = @"Liberty float16 sample clamp";
  descriptor.tileFunction = function;
  descriptor.rasterSampleCount = samples;
  descriptor.threadgroupSizeMatchesTileSize = YES;
  for (NSUInteger i = 0; i < formats.size(); ++i) descriptor.colorAttachments[i].pixelFormat = formats[i];
  NSError* native_error = nil;
  id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithTileDescriptor:descriptor
      options:MTLPipelineOptionNone reflection:nil error:&native_error];
  if (!pipeline) error = native_error ? native_error.localizedDescription.UTF8String : "Tile sanitize pipeline failed";
  cache[key] = pipeline;
  return pipeline;
}
}  // namespace rex::graphics::gta4_metal
