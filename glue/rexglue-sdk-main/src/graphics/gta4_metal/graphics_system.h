#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <rex/system/interfaces/graphics.h>

namespace rex::ui::metal { class MetalProvider; }
namespace rex::graphics::gta4_metal {
class Renderer;
class SceneRuntime;

// The producer captures owned native scene inputs under one source lock.
// One render worker consumes complete publications and owns all Metal work.
class Gta4MetalGraphicsSystem final : public system::IGraphicsSystem {
 public:
  Gta4MetalGraphicsSystem();
  ~Gta4MetalGraphicsSystem() override;
  X_STATUS SetupPresentation(ui::WindowedAppContext* app_context) override;
  X_STATUS SetupGuestGpu(runtime::FunctionDispatcher* dispatcher, system::KernelState* kernel) override;
  bool has_presentation() const override;
  ui::GraphicsProvider* provider() const override;
  ui::Presenter* presenter() const override;
  uint32_t GetTitleCommandAbi(uint32_t title_id) const override;
  uint32_t GetTitleSceneAbi(uint32_t title_id) const override;
  bool SubmitTitleScene(uint32_t title_id,
      const gta4_native::scene::Input& input) override;
  bool SubmitTitleCommand(uint32_t title_id, uint32_t abi, const void* command, size_t size) override;
  bool ExecuteTitleCommand(uint32_t title_id, uint32_t abi, const void* command, size_t size,
                           void* result, size_t result_size) override;
  bool SubmitTitleAttachmentPass(uint32_t title_id,
      const gta4_native::scene::AttachmentPass& pass) override;
  void Shutdown() override;

 private:
  std::unique_lock<std::mutex> LockSubmission();
  std::mutex renderer_mutex_;
  std::atomic<bool> profile_submission_mutex_{false};
  uint64_t submission_locks_ = 0, contended_locks_ = 0, wait_ns_ = 0, peak_wait_ns_ = 0;

  std::unique_ptr<ui::metal::MetalProvider> provider_;
  std::unique_ptr<ui::Presenter> presenter_;
  std::unique_ptr<Renderer> renderer_;
  std::unique_ptr<SceneRuntime> scene_runtime_;
  ui::WindowedAppContext* app_context_ = nullptr;
  uint64_t failures_ = 0;
};
}  // namespace rex::graphics::gta4_metal
