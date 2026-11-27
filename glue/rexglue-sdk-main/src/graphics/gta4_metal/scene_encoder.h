#pragma once
#include "scene_capture.h"
#include "scene_retirement.h"
#include "constant_upload_cache.h"
#include "encoder_bindings.h"
#include "ui/metal/upload_arena.h"
#include "../gta4_native/scene/pass_graph.h"
#include "../gta4_native/scene/scene.h"

namespace rex::graphics::gta4_metal {
struct SceneUploadStatistics {
  uint64_t bytes = 0, reuses = 0, geometry_bytes = 0, geometry_reuses = 0;
};
struct SceneEncoderStatistics {
  uint64_t calls = 0, skipped = 0, residency_calls = 0, residency_skipped = 0;
};
// Immutable host realizations checked before admission. No upload-arena address
// or command encoder is stored in the published scene's execution records.
struct SceneInputBindings {
  std::array<id<MTLBuffer>, gta4_native::kVertexStreamCount> vertices{};
  std::array<std::shared_ptr<const scene::Bytes>, gta4_native::kVertexStreamCount> vertex_bytes{};
  std::shared_ptr<const scene::Bytes> index_bytes;
  std::array<size_t, gta4_native::kVertexStreamCount> offsets{};
  size_t index_offset = 0;
  id<MTLBuffer> defaults = nil, indices = nil;
  std::array<id<MTLBuffer>, 4> storage_writes{};
  std::array<id<MTLResource>, 56> resources{};
  size_t resource_count = 0;
};
struct PreparedSceneDraw {
  // The admitted input record already owns textures, fixed vertex buffers and
  // source snapshots. Keep that record alive instead of duplicating its arrays.
  std::shared_ptr<const SceneInputBindings> inputs;
  std::array<id<MTLBuffer>, gta4_native::kVertexStreamCount> vertices{};
  std::array<size_t, gta4_native::kVertexStreamCount> offsets{};
  id<MTLBuffer> indices = nil;
  size_t index_offset = 0;
  // Only uploaded banks add indirect-read resources during consumption.
  std::array<id<MTLResource>, 6> resources{};
  size_t resource_count = 0;
  id<MTLRenderPipelineState> program = nil;
  id<MTLDepthStencilState> depth_state = nil;
  ui::metal::UploadSlice vertex, pixel, shared, heaps, previous_vertex, previous_shared;
};
struct SceneDrawRecord {
  std::shared_ptr<const scene::Budget::Lease> charge;
  // Admission installs shared submission ownership and fixed late-input cells.
  // Preparation consumes the admitted slot; only new physical owners retain it.
  std::shared_ptr<SceneRetirement> retirement;
  mutable std::unique_ptr<SceneRetirement::Slot> retirement_slot;
  mutable bool retirement_prepared = false;
  std::shared_ptr<const scene::SceneItem> item;
  SceneBindings realization;
  SceneInputBindings inputs;
};
// Validation has no GPU work or allocation from a frame upload arena. Unsupported
// records are refused before the scene accepts exclusive ownership.
bool ValidateSceneItem(const scene::SceneItem&, const SceneBindings&,
    SceneInputBindings&, std::string&) noexcept;
// Only the sealed-scene consumer calls this with its execution context. It
// uploads shared immutable versions once and prepares the entire segment before
// opening any of its attachment passes.
bool UploadSceneItem(const scene::SceneItem&, const SceneBindings&, const std::shared_ptr<const SceneInputBindings>&,
    id<MTLDevice>, ui::metal::UploadArena&, ConstantUploadCache<ui::metal::UploadSlice>&,
    SceneUploadStatistics&, PreparedSceneDraw&, std::string&) noexcept;
bool PrepareSceneItem(const scene::SceneItem&, const SceneBindings&, id<MTLDevice>,
    ui::metal::UploadArena&, ConstantUploadCache<ui::metal::UploadSlice>&,
    SceneUploadStatistics&, PreparedSceneDraw&, std::string&) noexcept;
scene::EncodeResult EncodePreparedSceneItem(const scene::SceneItem&, const SceneBindings&,
    const PreparedSceneDraw&, id<MTLRenderCommandEncoder>, EncoderBindings&, std::string&) noexcept;
// Isolated replay entry, also used by GPU ownership/parity tests.
scene::EncodeResult EncodeSceneItem(const scene::SceneItem&, const SceneBindings&, id<MTLDevice>,
    id<MTLRenderCommandEncoder>, ui::metal::UploadArena&, EncoderBindings&, std::string&) noexcept;
}  // namespace rex::graphics::gta4_metal
