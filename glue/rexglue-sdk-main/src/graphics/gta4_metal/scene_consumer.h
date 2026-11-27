#pragma once
#include "scene_encoder.h"
#include "scene_pass_store.h"

namespace rex::graphics::gta4_metal {
// Render-side consumer of a sealed publication. Records contain only owned
// inputs; upload slices and active Metal encoders exist exclusively here.
class SceneConsumer final : public scene::PassEncoder {
 public:
  SceneConsumer(std::shared_ptr<const scene::SceneSegment>, id<MTLCommandBuffer>,
      uint64_t& render_passes, std::string& error);
  ~SceneConsumer();
  bool Prepare(std::span<const std::shared_ptr<const SceneDrawRecord>>,
      ui::metal::UploadArena&, ConstantUploadCache<ui::metal::UploadSlice>&,
      SceneUploadStatistics&, const std::shared_ptr<scene::Budget>&) noexcept;
  scene::EncodeResult Encode(const scene::Pass&) noexcept override;
  // Store-action context: the publication's liveness and the last frame entry
  // this consumer encodes (PassStores).
  void SetExecution(const SceneFrameExecution* execution, size_t group_entry) noexcept {
    execution_ = execution; group_entry_ = group_entry;
  }
  // After Prepare: ask the last render pass that has `fold->source` attached to
  // also resolve it (NativeMsaaResolve). Refused when any draw in this consumer
  // samples or attaches the destination.
  bool FoldResolve(const NativeMsaaResolve* fold) noexcept;
  // Ends the open pass. True only if that pass carried the folded resolve.
  bool Finish() noexcept;
  std::shared_ptr<const void> RetirementPayload() const noexcept override { return retirement_; }
  SceneEncoderStatistics statistics() const {
    return {bindings_.calls, bindings_.skipped, bindings_.residency_calls, bindings_.residency_skipped};
  }
 private:
  struct Entry {
    std::shared_ptr<const SceneDrawRecord> record;
    PreparedSceneDraw draw;
  };
  void End();
  bool Begin(const SceneDrawRecord&);
  PassStores::Next NextUse(id<MTLTexture>) const noexcept;
  std::shared_ptr<const scene::SceneSegment> segment_;
  id<MTLCommandBuffer> commands_;
  uint64_t& passes_;
  std::string& error_;
  std::vector<Entry> prepared_;
  std::shared_ptr<SceneRetirement> retirement_;
  bool ready_ = false;
  id<MTLRenderCommandEncoder> encoder_ = nil;
  const scene::SceneItem* active_ = nullptr;
  EncoderBindings bindings_;
  id<MTLBuffer> visibility_ = nil;
  ScopeProfile profile_;
  bool profiling_ = false, cache_state_ = true;
  const NativeMsaaResolve* fold_ = nullptr;
  PassStores stores_;
  const SceneFrameExecution* execution_ = nullptr;
  size_t group_entry_ = 0;
  // Prepared entries already encoded; the drain order of the pass graph is not
  // assumed, so any unencoded user keeps an attachment stored.
  std::vector<bool> encoded_;
  bool finishing_ = false, folded_ = false;
};
}  // namespace rex::graphics::gta4_metal
