#pragma once
#include "../gta4_native/scene/input.h"
#include <rex/graphics/gta4_native/scene_publication.h>
#include <memory>
#include <span>
#include <string>

namespace rex::memory { class Memory; }
namespace rex::ui::metal { struct MetalContext; }
namespace rex::graphics::gta4_metal {
class Renderer;

// The game-side source publishes an immutable native scene. A single render
// worker owns resource realization, pass scheduling and GPU submission. No
// device-state commands or borrowed asset pointers are queued for later reads.
class SceneRuntime {
 public:
  struct Statistics {
    uint64_t captured=0,published_frames=0,consumed_frames=0,cutoffs=0;
    uint64_t missing_source_reads=0,producer_ns=0,consumer_ns=0;
    size_t source_bytes=0,source_peak=0,metadata_peak=0;
    uint64_t drawable_runs=0,grouped_meshes=0,command_runs=0,command_meshes=0;
  };
  SceneRuntime(std::shared_ptr<ui::metal::MetalContext>,memory::Memory*,Renderer&);
  ~SceneRuntime();
  bool Initialize(std::string& error,const std::string& shader_directory={});
  bool Capture(const gta4_native::scene::Input&,std::string&);
  bool Attachment(const gta4_native::scene::AttachmentPass&, std::string&);
  bool Operation(std::span<const std::byte>,std::string&);
  bool CompleteTask(const gta4_native::scene::TaskCompleted&,const gta4_native::GpuPassOrigin&,std::string&);
  bool Execute(std::span<const std::byte>,std::span<std::byte> output,std::string&);
  bool Finish(std::string&);
  Statistics statistics()const;
 private:
  bool RecordOperation(std::span<const std::byte>, const gta4_native::scene::AttachmentPass*, std::string&);
  struct State;
  std::unique_ptr<State> state_;
};
}  // namespace rex::graphics::gta4_metal
