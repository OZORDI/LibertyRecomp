#pragma once
#import <Metal/Metal.h>
#include "scene_capture.h"
#include "scene_frame.h"
#include "ui/metal/upload_arena.h"
#include <array>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace rex::graphics::gta4_metal {
// Lean scene path. Any draw that needs no owned CPU history (no temporal
// variant, probes, storage buffers or auxiliary outputs; converted UP/index
// geometry is copied to the frame arena) is recorded as one plain record in a
// per-batch linear vector instead of a ScenePacket/SceneItem/PassGraph chain.
// Records hold only Metal objects (retained by ARC and, once encoded, by the
// command buffer) and frame-arena upload slices; there is no per-draw
// shared_ptr. A batch occupies exactly the position of its draws in the frame
// recording, so it interleaves with owned-scene batches and image passes in
// title order on the same command buffer.
struct LeanDraw {
  // Render pass (continued while attachments are identical and all loads).
  std::array<id<MTLTexture>, gta4_native::kRenderTargetCount> colors{};
  id<MTLTexture> depth = nil;
  ScenePassActions actions;
  uint32_t width = 0, height = 0, samples = 0;
  // Indices into the batch's pipeline/depth owner vectors.
  uint32_t pipeline = 0, depth_state = 0;
  // Fixed-function state.
  MTLCullMode cull = MTLCullModeNone;
  MTLWinding winding = MTLWindingClockwise;
  MTLTriangleFillMode fill = MTLTriangleFillModeFill;
  MTLDepthClipMode clip = MTLDepthClipModeClip;
  uint32_t stencil_front = 0, stencil_back = 0;
  std::array<float, 4> blend{};
  MTLViewport viewport{};
  MTLScissorRect scissor{};
  std::array<float, 3> bias{};
  // Geometry.
  std::array<id<MTLBuffer>, gta4_native::kVertexStreamCount> vertices{};
  std::array<NSUInteger, gta4_native::kVertexStreamCount> offsets{};
  id<MTLBuffer> defaults = nil, indices = nil;
  NSUInteger index_offset = 0;
  MTLPrimitiveType primitive = MTLPrimitiveTypeTriangle;
  uint32_t first = 0, count = 0;
  int32_t base_vertex = 0;
  bool indexed = false, index32 = false;
  // Constant banks and argument table in the frame upload arena.
  ui::metal::UploadSlice vertex, pixel, shared, heaps;
  // Temporal variants (scene_encoder.mm EncodePreparedSceneItem): auxiliary
  // attachments at colorAttachments[4 + i] (load/store), the 48-byte draw
  // parameters at vertex/fragment buffer 6 and prior constant addresses at
  // vertex buffer 7.
  std::array<id<MTLTexture>, 4> auxiliary{};
  bool temporal_variant = false;
  std::array<uint8_t, 48> temporal_parameters{};
  ui::metal::UploadSlice previous_vertex, previous_shared;
  // Read residency for bindless textures and constant slabs.
  // Textures, fallbacks, tone LUT, constant/argument slabs, owned geometry.
  static constexpr size_t kMaximumReads = gta4_native::kTextureStageCount + 4 + 1 + 4 + 2 + 2;
  std::array<id<MTLResource>, kMaximumReads> reads{};
  uint32_t read_count = 0;
};

// Written by the scene worker, read by diagnostics on other threads.
struct LeanStatistics {
  std::atomic<uint64_t> recorded{0}, gbuffer{0}, untagged{0}, refused{0}, batches{0}, encoded{0}, passes{0};
  std::atomic<uint64_t> record_ns{0}, encode_ns{0}, upload_bytes{0}, upload_reuses{0};
  std::array<std::atomic<uint64_t>, 4> gated{};  // probe, composite, fire, sky
};
LeanStatistics& GlobalLeanStatistics();

class LeanBatch final : public SceneFrameWork {
 public:
  static constexpr size_t kMaximumDraws = 1024;
  LeanBatch(id<MTLCommandBuffer> commands, bool cache_state)
      : commands_(commands), cache_state_(cache_state) {
    draws_.reserve(128);
  }
  SceneWorkKind kind() const noexcept override { return SceneWorkKind::kGeometry; }
  size_t owned_bytes() const noexcept override {
    return sizeof(*this) + draws_.capacity() * sizeof(LeanDraw) +
        (pipelines_.capacity() + depth_states_.capacity()) * sizeof(std::shared_ptr<void>);
  }
  bool Prewarm(std::string& error) const override;
  bool Encode(const SceneFrameExecution& execution, std::string& error) const override;
  size_t EncodeFollowing(std::span<const SceneFrameEntry> following,
      const SceneFrameExecution& execution, std::string& error) const override;

  bool full() const { return draws_.size() >= kMaximumDraws; }
  bool empty() const { return draws_.empty(); }
  id<MTLCommandBuffer> commands() const { return commands_; }
  bool cache_state() const { return cache_state_; }
  // Returns false only on allocation failure.
  bool Append(LeanDraw&& draw, const std::shared_ptr<ScenePipeline>& pipeline,
              const std::shared_ptr<SceneDepthState>& depth);
  bool References(id<MTLTexture> image) const noexcept;
  bool Accesses(std::vector<FrameTextureAccess>&) const override;
  bool Continues() const override { return true; }

 private:
  // `fold`/`folded`: NativeMsaaResolve hook (scene_native_pass.h), same contract as the owned path.
  static bool EncodeGroup(std::span<const LeanBatch* const>, const SceneFrameExecution&, std::string&,
                          const class NativeMsaaResolve* fold = nullptr, bool* folded = nullptr);
  id<MTLCommandBuffer> commands_;
  bool cache_state_;
  std::vector<LeanDraw> draws_;
  std::vector<std::shared_ptr<ScenePipeline>> pipelines_;
  std::vector<std::shared_ptr<SceneDepthState>> depth_states_;
};
}  // namespace rex::graphics::gta4_metal
