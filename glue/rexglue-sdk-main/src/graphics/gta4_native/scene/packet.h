#pragma once
#include <algorithm>
#include <atomic>
#include <deque>
#include <memory>
#include <span>
#include <vector>
#include <rex/graphics/gta4_native/gpu_pass_origin.h>
#include <rex/graphics/gta4_native/scene_context.h>
#include "../core/draw_state.h"
#include "pass_graph.h"
#include "bytes.h"

namespace rex::graphics::gta4_native::scene {


enum class ResourceKind { kVertex, kIndex, kTexture, kAttachment, kShaderBuffer };
enum class Topology { kPoint, kLine, kLineStrip, kTriangle, kTriangleStrip };
struct ResourceIdentity {
  ResourceKind kind{};
  uint64_t host_version = 0, content_version = 0;
  // Zero means unproved. Host conversion generations are not guest allocations.
  uint64_t allocation_generation = 0;
  // Unique owned host version, including UP copies and distinct conversions of
  // one source generation. This identity is local to its capture owner.
  uint64_t owned_version = 0;
  uint32_t guest_handle = 0;
};
// API-independent ownership. The backend's final subclass owns the immutable
// host allocation; eviction of a guest name cannot revoke a packet reference.
struct ResourceVersion {
  ResourceIdentity identity;
  std::shared_ptr<const Budget::Lease> charge;
  virtual ~ResourceVersion() = default;
};
struct Stream {
  std::shared_ptr<const ResourceVersion> resource;
  size_t offset = 0;
  uint32_t stride = 0;
};
struct Texture {
  std::shared_ptr<const ResourceVersion> resource;
  std::array<uint32_t, 6> fetch{};
};
struct Attachment {
  // Retains storage only. Contents are ordered output versions, not immutable
  // sampled inputs; observation never replays into this subsequently used image.
  std::shared_ptr<const ResourceVersion> storage;
  SurfaceDescriptor descriptor{};
  uint64_t generation = 0, before_serial = 0, after_serial = 0;
  uint32_t format = 0, width = 0, height = 0, samples = 0;
};
// Explicit storage-buffer accesses, including native sky-mask production.
// The bytes are GPU ordered, not a reusable immutable input snapshot.
struct BufferUse {
  std::shared_ptr<const ResourceVersion> storage;
  uint64_t before_serial = 0, after_serial = 0;
  bool write = false;
};
enum class Completion { kEncoded, kCompleted, kFailed };
struct Submission {
  std::shared_ptr<const Budget::Lease> charge;
  uint64_t serial = 0;
  std::atomic<Completion> completion{Completion::kEncoded};
};
enum class Rejection : size_t {
  kNone, kOrigin, kPhase, kContext, kPosed, kMutableTexture, kExternalAddress,
  kBudget, kAllocation, kCount
};
inline const char* RejectionName(Rejection reason) {
  switch (reason) {
    case Rejection::kNone: return "captured";
    case Rejection::kOrigin: return "unattributed-execution";
    case Rejection::kPhase: return "unsupported-executed-view";
    case Rejection::kContext: return "missing-executed-model";
    case Rejection::kPosed: return "unverified-applied-palette";
    case Rejection::kMutableTexture: return "gpu-produced-or-mutable-texture";
    case Rejection::kExternalAddress: return "unowned-host-shader-address";
    case Rejection::kBudget: return "capture-budget";
    case Rejection::kAllocation: return "capture-allocation";
    case Rejection::kCount: break;
  }
  return "invalid";
}

struct Packet {
  virtual ~Packet() = default;
  std::shared_ptr<const Budget::Lease> charge;
  Context context;
  GpuPassOrigin origin;
  // Observation identity is distinct from a multi-item execution segment.
  // Only the publication owner can seal a segment or record task completion.
  uint64_t segment = 0, occurrence = 0;
  PassKind pass_kind = PassKind::kGeometry;
  std::array<BufferUse, 4> storage_buffers{};
  // Single-queue predecessor/upload dependency. CPU publication does not mean
  // the GPU has finished; readers must observe completion before CPU readback.
  std::shared_ptr<const Submission> submission;
  uint64_t vertex_shader = 0, pixel_shader = 0, shader_variant = 0, declaration = 0;
  std::array<VertexElement, kMaximumVertexElementCount> elements{};
  uint32_t element_count = 0, guest_primitive = 0, first = 0, count = 0;
  Topology topology{};
  int32_t base_vertex = 0;
  bool indexed = false, index32 = false;
  size_t index_offset = 0;
  std::array<Stream, kVertexStreamCount> streams;
  std::shared_ptr<const ResourceVersion> indices;
  std::shared_ptr<const ResourceVersion> tone_lut;
  std::shared_ptr<const ResourceVersion> default_vertex;
  std::array<std::shared_ptr<const ResourceVersion>, 4> fallbacks;
  std::array<Texture, kTextureStageCount> textures;
  std::array<Attachment, kRenderTargetCount> colors;
  // Motion, reactive, previous-depth / isolated-UI outputs at slots 4..7.
  // Their storage is retained, never interpreted as a resolved guest texture.
  std::array<Attachment, 4> auxiliary_colors;
  Attachment depth;
  core::FixedFunctionState fixed;
  std::array<double, 6> viewport{};
  std::array<uint32_t, 4> scissor_bounds{};
  std::array<float, 3> depth_bias{};
  bool depth_clamp = false;
  std::shared_ptr<const Bytes> vertex_constants, pixel_constants, shared_constants;
  std::shared_ptr<const Bytes> previous_vertex, previous_shared, temporal_parameters;
  uint32_t color_mask = 0, width = 0, height = 0, logical_width = 0, logical_height = 0;
  uint32_t samples = 0;
  bool primary_gbuffer = false, opaque = false, temporal_variant = false;
  bool temporal_motion = false, temporal_reactive = false, temporal_ui = false, temporal_jitter = false;
  // Durable producer/pool generations have not been established. Occurrences
  // must never be fed back as temporal instance identities.
  uint64_t history_identity = 0;
};

struct Statistics {
  uint64_t attempted = 0, captured = 0, primary_opaque = 0, cached_replays = 0;
  uint64_t resource_reuses = 0, copied_bytes = 0, capture_ns = 0;
  uint64_t retired_observations = 0;
  uint64_t model_items = 0, procedural_items = 0, unattributed_items = 0, unverified_pose_items = 0;
  std::array<uint64_t, size_t(Rejection::kCount)> rejected{};
  size_t retained_bytes = 0, peak_retained_bytes = 0, queued_packets = 0;
  // Unique Metal roots referenced by captured records. These bytes overlap
  // resource-store/driver ownership and must not be added to those counters.
  size_t referenced_gpu_bytes = 0, peak_referenced_gpu_bytes = 0;
};
}  // namespace rex::graphics::gta4_native::scene
