#pragma once
#import <Metal/Metal.h>
#include "../gta4_native/scene/packet.h"
#include "resources.h"
#include "scene_pipeline.h"
#include "scene_argument_table.h"
#include "../gta4_native/scene/weak_index.h"
#include <chrono>
#include <unordered_map>
#include "profile_records.h"

namespace rex::graphics::gta4_metal {
namespace scene = gta4_native::scene;

struct SceneStorage {
  std::shared_ptr<const scene::Budget::Lease> charge;
  // Meter an already-admitted physical root exactly once. This overlaps the
  // resource-store and Metal allocation counters; it is not a second cache.
  std::shared_ptr<const scene::Budget::Lease> referenced_gpu;
  id<MTLResource> resource = nil;
};
struct SceneBuffer final : scene::ResourceVersion {
  // SceneCapture's frame of last retention; touched only by its serial owner.
  mutable uint64_t retained_frame = 0;
  id<MTLBuffer> buffer = nil;
  std::shared_ptr<const scene::Bytes> bytes;
  std::shared_ptr<const SceneStorage> allocation;
  size_t size() const { return bytes ? bytes->values.size() : size_t(buffer.length); }
};
struct SceneTexture final : scene::ResourceVersion {
  mutable uint64_t retained_frame = 0;
  id<MTLTexture> image = nil, storage = nil;
  id<MTLSamplerState> sampler = nil;
  std::shared_ptr<const scene::ResourceVersion> owned_input;
  std::shared_ptr<const SceneStorage> allocation;
};
// Load/clear intent is captured with the owned output versions. The consumer,
// not the title draw path, creates and groups actual Metal render passes.
struct ScenePassActions {
  std::array<MTLLoadAction, gta4_native::kRenderTargetCount> colors;
  std::array<MTLClearColor, gta4_native::kRenderTargetCount> clear_colors{};
  MTLLoadAction depth = MTLLoadActionLoad, stencil = MTLLoadActionLoad;
  double clear_depth = 0;
  uint32_t clear_stencil = 0;
  ScenePassActions() { colors.fill(MTLLoadActionLoad); }
};
struct SceneBindings {
  ScenePassActions pass_actions;
  // Queue-only accesses cannot be replayed independently after this submission.
  __weak id<MTLCommandBuffer> ordered_commands = nil;
  bool ordered_inputs = false;
  id<MTLBuffer> visibility = nil;
  std::string debug_label;
  bool profile = false, cache_state = true;
  uint64_t recording = 0;
  ScopeMemberKey profile_key{};
  std::shared_ptr<ScenePipeline> pipeline_request;
  std::shared_ptr<SceneDepthState> depth_request;
  id<MTLRenderPipelineState> program = nil;
  id<MTLDepthStencilState> depth_state = nil;
  id<MTLDevice> PipelineDevice() const {
    return pipeline_request ? pipeline_request->device() : program.device;
  }
  id<MTLDevice> DepthDevice() const {
    return depth_request ? depth_request->device() : depth_state.device;
  }
  // Shared immutable Metal table; the packet owns its texture/sampler versions.
  std::shared_ptr<const scene::Bytes> argument_table;
};
// Ownership transfers at admission; GPU completion is tracked separately.
struct ScenePacket final : scene::Packet, SceneBindings { bool native_owned = false; };

// Transient views of exactly what Draw binds. Capture consumes these before
// returning; none is retained as a CPU pointer or upload-arena slice.
enum class SceneCaptureMode { kImmutableSnapshot, kOrderedSubmission };
struct SceneDraw {
  scene::PassKind pass_kind = scene::PassKind::kGeometry;
  struct StorageBuffer { id<MTLBuffer> buffer = nil; uint64_t before = 0; bool write = false; };
  std::array<StorageBuffer, 4> storage_buffers{};
  id<MTLBuffer> visibility = nil;
  std::string debug_label;
  bool profile = false, cache_state = true;
  ScopeMemberKey profile_key{};
  std::shared_ptr<ScenePipeline> pipeline_request;
  std::shared_ptr<SceneDepthState> depth_request;
  id<MTLRenderPipelineState> program = nil;
  id<MTLDepthStencilState> depth_state = nil;
  scene::Context context;
  gta4_native::GpuPassOrigin origin;
  uint64_t occurrence = 0;
  uint64_t submission_serial = 0;
  id<MTLCommandBuffer> commands = nil;
  uint32_t device = 0;
  const VertexDeclaration* declaration = nullptr;
  uint64_t vertex_shader = 0, pixel_shader = 0, shader_variant = 0;
  uint32_t guest_primitive = 0, first = 0, count = 0;
  scene::Topology topology{};
  int32_t base_vertex = 0;
  bool indexed = false, index32 = false, opaque = false, primary_gbuffer = false;
  bool temporal_variant = false;
  std::array<id<MTLBuffer>, gta4_native::kVertexStreamCount> vertices{};
  std::array<size_t, gta4_native::kVertexStreamCount> offsets{};
  std::array<uint32_t, gta4_native::kVertexStreamCount> strides{}, vertex_handles{};
  std::array<uint64_t, gta4_native::kVertexStreamCount> vertex_generations{};
  id<MTLBuffer> indices = nil;
  size_t index_offset = 0, transient_vertex_size = 0, transient_index_size = 0;
  std::span<const uint8_t> owned_vertex_bytes, owned_index_bytes;
  uint32_t index_handle = 0;
  uint64_t index_generation = 0;
  struct Texture {
    id<MTLTexture> image = nil, storage = nil;
    id<MTLSamplerState> sampler = nil;
    uint64_t generation = 0, serial = 0;
    uint32_t handle = 0;
    std::array<uint32_t, 6> fetch{};
    bool immutable = false;
    std::shared_ptr<const scene::ResourceVersion> owned_input;
    uint32_t heap = 0;
    id<MTLTexture> source_image = nil;
  };
  std::array<Texture, gta4_native::kTextureStageCount> textures{};
  std::array<id<MTLTexture>, 4> fallbacks{};
  id<MTLSamplerState> fallback_sampler = nil;
  std::array<std::shared_ptr<SurfaceResource>, gta4_native::kRenderTargetCount> colors{};
  std::array<id<MTLTexture>, 4> auxiliary_colors{};
  std::shared_ptr<SurfaceResource> depth;
  gta4_native::core::FixedFunctionState fixed;
  std::array<double, 6> viewport{};
  std::array<uint32_t, 4> scissor_bounds{};
  std::array<float, 3> depth_bias{};
  bool depth_clamp = false;
  std::array<std::array<uint64_t, gta4_native::kTextureStageCount>, 5> heaps{};
  std::span<const uint8_t> vertex_constants, pixel_constants, shared_constants;
  std::span<const uint8_t> previous_vertex, previous_shared, temporal_parameters;
  uint32_t color_mask = 0, width = 0, height = 0, logical_width = 0, logical_height = 0, samples = 0;
  bool external_shader_address = false;
  bool temporal_motion = false, temporal_reactive = false, temporal_ui = false, temporal_jitter = false;
  id<MTLBuffer> tone_lut = nil, default_vertex = nil;
};

// Serialized with Renderer::Submit. Publication owns inputs; SceneRenderer's
// separate admission decides which encoder executes this occurrence.
class SceneCapture {
 public:
  // Production retains inputs through scene/GPU owners, not a diagnostic ring.
  // Replay tests can explicitly request bounded observation retention.
  explicit SceneCapture(size_t bytes = 536870912, size_t packets = 0)
      : maximum_packets_(packets), budget_(std::make_shared<scene::Budget>(bytes)) {}
  ~SceneCapture();
  const std::shared_ptr<scene::Budget>& budget() const { return budget_; }
  bool Configure(size_t bytes, size_t packets);
  std::shared_ptr<ScenePacket> Capture(id<MTLDevice>, const SceneDraw&,
      SceneCaptureMode mode = SceneCaptureMode::kImmutableSnapshot);
  scene::Rejection last_failure() const { return last_failure_; }
  void RetireObservations();
  // Versions used in this or the previous title frame stay alive, so their
  // weak index entries survive frame retirement. Older unused ones expire.
  void BeginFrame();
  void Publish(std::shared_ptr<ScenePacket>);
  std::vector<std::shared_ptr<const scene::Packet>> Snapshot() const;
  scene::Statistics statistics() const;
  auto version_index_statistics() const { return versions_.statistics(); }
  void Clear();
 private:
  scene::Rejection last_failure_ = scene::Rejection::kNone;
  size_t maximum_packets_;
  std::shared_ptr<scene::Budget> budget_;
  // Nonallocating lifetime ledger, separate from owned CPU snapshot admission.
  std::shared_ptr<scene::Budget> gpu_references_ = std::make_shared<scene::Budget>(SIZE_MAX);
  scene::Statistics stats_;
  std::deque<std::shared_ptr<const scene::Packet>> packets_;
  struct VersionKey {
    std::array<uint64_t,8> words{};
    bool operator==(const VersionKey&) const = default;
  };
  struct VersionHash { size_t operator()(const VersionKey&) const noexcept; };
  // Exact identity includes storage, view, sampler and both content/lifetime
  // generations. Weak entries never keep abandoned GPU resources resident.
  scene::WeakIndex<VersionKey,scene::ResourceVersion,VersionHash> versions_{4096};
  void CollectVersions();
  std::unordered_map<uintptr_t, std::weak_ptr<const SceneStorage>> storage_;
  std::array<std::shared_ptr<const scene::Bytes>, 6> constants_;
  SceneArgumentTables arguments_;
  __weak id<MTLCommandBuffer> dependency_commands_ = nil;
  std::shared_ptr<scene::Submission> dependency_;
  uint64_t next_segment_ = 1;
  uint64_t next_version_ = 1;
  uint64_t frame_ = 1;
  std::vector<std::shared_ptr<const scene::ResourceVersion>> retained_, previous_;
  template <class T> std::shared_ptr<const T> Retain(std::shared_ptr<const T> version) {
    if (version && version->retained_frame != frame_) {
      version->retained_frame = frame_;
      retained_.push_back(version);
    }
    return version;
  }
  void Reject(scene::Rejection, const SceneDraw&);
  std::shared_ptr<const SceneStorage> Storage(id<MTLResource>);
  std::shared_ptr<const SceneBuffer> OwnedBuffer(std::span<const uint8_t>, scene::ResourceKind);
  std::shared_ptr<const SceneBuffer> Buffer(id<MTLDevice>, id<MTLBuffer>, scene::ResourceKind,
      uint32_t handle, uint64_t generation, size_t& offset, size_t transient_size,
      const scene::AllocationStamp& allocation = {});
  std::shared_ptr<const SceneTexture> Texture(id<MTLTexture>, id<MTLTexture>, id<MTLSamplerState>,
      scene::ResourceKind, uint32_t handle, uint64_t generation, uint64_t serial,
      const scene::AllocationStamp& allocation = {});
  std::shared_ptr<const scene::Bytes> Constants(size_t bank, std::span<const uint8_t>);
  std::shared_ptr<const scene::Submission> Dependency(const SceneDraw&);
};
}  // namespace rex::graphics::gta4_metal
