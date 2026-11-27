#pragma once
#include "scene_encoder.h"
#include "scene_lean.h"
#include <rex/graphics/gta4_native/scene_publication.h>

namespace rex::graphics::gta4_metal {
enum class SceneAdmission { kAccepted, kCapacity, kRejected, kFailed };
// Owns publication, dependency scheduling, Metal pass creation and retirement.
// No render encoder or guest pointer crosses the admission interface.
class SceneRenderer {
 public:
  static constexpr size_t kMaximumSegmentItems = 64;
  struct Statistics {
    uint64_t attempted = 0, admitted = 0, encoded = 0, refused = 0;
    uint64_t prepare_ns = 0, encode_ns = 0, completed_tasks = 0;
    uint64_t sealed_segments = 0, completed_task_segments = 0, render_passes = 0;
    size_t peak_segment_items = 0;
    size_t retained_bytes = 0, peak_retained_bytes = 0;
    uint64_t completion_submissions = 0, completion_owners = 0, completion_reuses = 0;
    size_t completion_metadata_peak = 0;
    uint64_t folded_msaa_resolves = 0;
    SceneUploadStatistics uploads;
    SceneEncoderStatistics bindings;
    std::array<uint64_t, size_t(scene::PassKind::kCount)> families{};
    scene::GraphStatistics graph;
  };
  SceneRenderer() = default;
  ~SceneRenderer();
  bool pending() const { return !pending_.empty() || (lean_ && !lean_->empty()); }
  bool ReferencesTexture(id<MTLTexture>) const noexcept;
  // A successful return transfers exclusive ownership but performs no upload
  // or draw for this occurrence. Capacity can consume an earlier segment.
  SceneAdmission Queue(const ScenePacket&, id<MTLCommandBuffer>, ui::metal::UploadArena&, std::string&) noexcept;
  // Ordered consumers seal only the currently admitted work. Neither Present
  // nor a builder's return can manufacture verified task-completion evidence.
  bool Boundary(scene::Boundary, std::string&) noexcept;
  // Reclaim completed publication leases before capture needs their budget.
  // This does not encode pending work or wait for an unfinished submission.
  bool CollectCompleted(std::string&) noexcept;
  bool CompleteTask(const scene::TaskCompleted&, const gta4_native::GpuPassOrigin&, std::string&) noexcept;
  void DeviceLost() noexcept;
  // Level 1 lean records (scene_lean.h). Admission drains earlier owned
  // items first, and owned admission/boundaries flush lean records first, so
  // the frame recording receives both kinds in title order.
  SceneAdmission QueueLean(LeanDraw&&, const std::shared_ptr<ScenePipeline>&,
      const std::shared_ptr<SceneDepthState>&, id<MTLCommandBuffer>, bool cache_state, std::string&) noexcept;
  Statistics statistics() const;
  ConstantUploadCache<ui::metal::UploadSlice>& UploadCache(id<MTLCommandBuffer> commands) {
    if (upload_commands_!=commands) { uploads_.Clear();upload_commands_=commands; }
    return uploads_;
  }
 private:
  bool Drain(scene::Boundary, const scene::SealEvidence*, std::string&) noexcept;
  bool FlushLean(std::string&) noexcept;
  std::shared_ptr<LeanBatch> lean_;
  bool failed_ = false;
  // Published items now live until their submission completes.
  scene::ScenePublication publication_{33554432};
  scene::PassGraph graph_{{16384, 128, 256}};
  // Execution records stay charged until their submission completes.
  std::shared_ptr<scene::Budget> budget_ = std::make_shared<scene::Budget>(33554432);
  std::vector<std::shared_ptr<const scene::SceneItem>> pending_;
  std::vector<std::shared_ptr<const SceneDrawRecord>> records_;
  // Execution context belongs to the serialized frame-slot owner, not records.
  ui::metal::UploadArena* arena_ = nullptr;
  id<MTLCommandBuffer> commands_ = nil;
  __weak id<MTLCommandBuffer> upload_commands_ = nil;
  ConstantUploadCache<ui::metal::UploadSlice> uploads_{0};
  std::shared_ptr<Statistics> stats_ = std::make_shared<Statistics>();
  // Receipts survive arena reuse; they are distinct from draw coverage and
  // actual GPU completion. A duplicate receipt never replays any occurrence.
  std::array<scene::TaskCompleted,64> completed_{};
  size_t next_completed_ = 0;
};
}  // namespace rex::graphics::gta4_metal
