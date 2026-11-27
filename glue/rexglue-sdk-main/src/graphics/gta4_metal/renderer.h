#pragma once
#include <cstddef>
#include <array>
#include "../gta4_native/scene/pass_graph.h"
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace rex::memory { class Memory; }
namespace rex::graphics::gta4_native {
struct FireTraceContext; struct GpuPassOrigin;
namespace scene { struct Input; struct DrawableInstance; struct ViewInput; struct Context; struct Packet; struct Statistics; struct TaskCompleted; }
}
namespace rex::ui { class Presenter; namespace metal { struct MetalContext; } }
namespace rex::graphics::gta4_metal {

// The graphics-system boundary serializes calls. Guest inputs are captured
// before return; admitted immutable scene records are consumed at dependency
// boundaries. Deferred execution never reads mutable guest pointers.
class Renderer {
 public:
  struct Statistics {
    uint64_t pipeline_creations = 0;
    uint64_t declaration_definitions = 0;
    uint64_t declaration_reuses = 0;
    uint64_t draws = 0;
    size_t pipeline_entries = 0;
    uint64_t render_passes_created = 0;
    uint64_t clear_load_folds = 0, clear_materializations = 0;
    uint64_t resolve_skips = 0, resolve_initializations_merged = 0;
    uint64_t state_calls = 0, state_skips = 0, residency_calls = 0, residency_skips = 0;
    uint64_t pipeline_lookups = 0, pipeline_lookup_hits = 0;
    uint64_t skipped_pixel_constant_banks=0,material_binding_hits=0,material_binding_misses=0,resolve_image_exchanges=0;
    uint64_t scene_draws=0,scene_refused=0,scene_encode_ns=0;
    uint64_t scene_admitted=0,scene_segments=0,scene_task_segments=0,scene_passes=0;
    size_t scene_queued=0,scene_peak_segment=0;
    uint64_t scene_prepare_ns=0,scene_upload_bytes=0,scene_upload_reuses=0;
    uint64_t scene_geometry_upload_bytes=0,scene_geometry_upload_reuses=0,scene_pressure_waits=0;
    std::array<uint64_t, size_t(gta4_native::scene::PassKind::kCount)> scene_families{};
  };
  // Read on the same serialized owner as Submit; no GPU synchronization.
  Statistics statistics() const;
  Renderer(std::shared_ptr<ui::metal::MetalContext> context, memory::Memory* memory,
           ui::Presenter* presenter);
  ~Renderer();
  bool Initialize(std::string& error, const std::filesystem::path& shader_directory = {});
  bool CaptureScene(const gta4_native::scene::Input&, std::string& error,
                    const gta4_native::scene::DrawableInstance* instance = nullptr);
  bool SubmitSceneOperation(std::span<const std::byte>, const gta4_native::scene::ViewInput&,
                            const gta4_native::GpuPassOrigin&, std::string&);
  template <class Action>
  bool SubmitSceneAttachment(const Action&, const gta4_native::scene::ViewInput&,
                             const gta4_native::GpuPassOrigin&, std::string&);
  bool Submit(std::span<const std::byte> command, std::string& error,
              const gta4_native::FireTraceContext* trace = nullptr,
              const gta4_native::GpuPassOrigin* origin = nullptr,
              const gta4_native::scene::Context* scene = nullptr);
  // Same serialized owner as Submit. Returned records own all input lifetimes;
  // retained readers count against admission even after cache/queue eviction.
  std::vector<std::shared_ptr<const gta4_native::scene::Packet>> scene_packets() const;
  gta4_native::scene::Statistics scene_statistics() const;
  // Before the first observed draw only; cannot orphan an in-flight budget.
  bool ConfigureSceneLimits(size_t byte_limit, size_t retained_observations);
  bool CompleteSceneTask(const gta4_native::scene::TaskCompleted&, const gta4_native::GpuPassOrigin&, std::string&);
  bool Execute(std::span<const std::byte> command, std::span<std::byte> result, std::string& error);
  bool Finish(std::string& error);
 private:
  bool SubmitImpl(std::span<const std::byte> command, std::string& error);
  struct State;
  std::unique_ptr<State> state_;
};
}  // namespace rex::graphics::gta4_metal
