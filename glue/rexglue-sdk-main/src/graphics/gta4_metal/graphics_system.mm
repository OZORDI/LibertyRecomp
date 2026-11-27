#include "graphics_system.h"
#include "renderer.h"
#include "scene_runtime.h"
#include "../gta4_native/scene/input.h"

#include <rex/graphics/gta4_native/fire_escape_trace.h>
#include <rex/graphics/gta4_native/gpu_pass_origin.h>
#include <rex/graphics/gta4_native/scene_context.h>
#include <rex/graphics/gta4_native/scene_publication.h>
#include <rex/graphics/gta4_native/phone_trace.h>
#include <rex/graphics/gta4_native/tv_trace.h>
#include <rex/graphics/gta4_native/title_commands.h>
#include <rex/graphics/gta4_native/temporal_commands.h>
#include <rex/logging.h>
#include <rex/cvar.h>
#include <rex/system/function_dispatcher.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/metal/provider.h>
#include <rex/ui/windowed_app_context.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <span>
#include <optional>

namespace rex::graphics::gta4_metal {
namespace {
// Diagnostic envelopes are transport metadata, not separate rendering routes.
// Limit nesting and validate every wrapper before admitting the title payload.
bool Unwrap(uint32_t& abi, const void*& data, size_t& size, gta4_native::FireTraceContext* fire = nullptr,
            gta4_native::GpuPassOrigin* execution = nullptr, std::optional<gta4_native::scene::Context>* scene = nullptr) {
  using namespace gta4_native;
  if (!data || size < sizeof(CommandHeader)) return false;
  bool have_origin = false, have_scene = false;
  for (unsigned depth = 0; depth < 7; ++depth) {
    if (abi == kTitleCommandAbi || (abi == gta4_native::scene::kPublicationAbi && have_origin)) return true;
    if (abi == kGpuPassEnvelopeAbi) {
      GpuPassOrigin origin{};
      if (have_origin || !UnpackGpuPassEnvelope(data, size, abi, origin)) return false;
      have_origin = true;
      if (execution) *execution = origin;
    } else if (abi == gta4_native::scene::kEnvelopeAbi) {
      if (have_scene) return false;
      if (scene) {
        if (!gta4_native::scene::Unpack(data,size,abi,scene->emplace())) return false;
      } else {
        gta4_native::scene::Context context;
        if (!gta4_native::scene::Unpack(data,size,abi,context)) return false;
      }
      have_scene = true;
    } else if (abi == kFireTraceEnvelopeAbi) {
      FireTraceContext context{};
      if (!UnpackFireTraceEnvelope(data, size, abi, context)) return false;
      if (fire) *fire = context;
    } else if (abi == kTvTraceEnvelopeAbi) {
      TvTraceContext context{};
      if (!UnpackTvTraceEnvelope(data, size, abi, context)) return false;
    } else if (abi == kPhoneTraceEnvelopeAbi) {
      PhoneTraceContext context{};
      if (!UnpackPhoneTraceEnvelope(data, size, abi, context)) return false;
    } else {
      return false;
    }
  }
  return false;
}
}

Gta4MetalGraphicsSystem::Gta4MetalGraphicsSystem() = default;
Gta4MetalGraphicsSystem::~Gta4MetalGraphicsSystem() { Shutdown(); }

X_STATUS Gta4MetalGraphicsSystem::SetupPresentation(ui::WindowedAppContext* app_context) {
  if (presenter_) return X_STATUS_SUCCESS;
  // The producer must keep the presenter selected when it was constructed.
  if (renderer_) return X_STATUS_INVALID_PARAMETER;
  std::string error;
  if (!provider_) provider_ = ui::metal::MetalProvider::Create(error);
  if (!provider_) {
    REXLOG_ERROR("gta4-metal: {}", error);
    return X_STATUS_UNSUCCESSFUL;
  }
  auto setup = [this] { presenter_ = provider_->CreatePresenter(); };
  if (app_context && !app_context->IsInUIThread()) {
    if (!app_context->CallInUIThreadSynchronous(setup)) return X_STATUS_UNSUCCESSFUL;
  } else {
    setup();
  }
  if (!presenter_) return X_STATUS_UNSUCCESSFUL;
  app_context_ = app_context;
  REXLOG_INFO("gta4-metal: native Metal presentation initialized");
  return X_STATUS_SUCCESS;
}

X_STATUS Gta4MetalGraphicsSystem::SetupGuestGpu(runtime::FunctionDispatcher* dispatcher,
                                               system::KernelState* kernel) {
  std::lock_guard lock(renderer_mutex_);
  if (renderer_) return X_STATUS_SUCCESS;
  if (!dispatcher || !kernel || !dispatcher->memory()) return X_STATUS_INVALID_PARAMETER;
  std::string error;
  if (!provider_) provider_ = ui::metal::MetalProvider::Create(error);
  if (!provider_) {
    REXLOG_ERROR("gta4-metal: {}", error);
    return X_STATUS_UNSUCCESSFUL;
  }
  auto renderer = std::make_unique<Renderer>(provider_->context(), dispatcher->memory(), presenter_.get());
  if (!renderer->Initialize(error)) {
    REXLOG_ERROR("gta4-metal: title initialization failed: {}", error);
    return X_STATUS_UNSUCCESSFUL;
  }
  auto scene=std::make_unique<SceneRuntime>(provider_->context(),dispatcher->memory(),*renderer);
  if(!scene->Initialize(error)) {
    REXLOG_ERROR("gta4-metal: native scene initialization failed: {}",error);return X_STATUS_UNSUCCESSFUL;
  }
  renderer_ = std::move(renderer);scene_runtime_=std::move(scene);
  failures_ = 0;
  profile_submission_mutex_.store(rex::cvar::Query<bool>("gta4_metal_profile_cadence"), std::memory_order_relaxed);
  REXLOG_INFO("gta4-metal: scene-only renderer connected; abi={} plugin=standalone-metal",
              gta4_native::kTitleCommandAbi);
  return X_STATUS_SUCCESS;
}

bool Gta4MetalGraphicsSystem::has_presentation() const { return presenter_ != nullptr; }
ui::GraphicsProvider* Gta4MetalGraphicsSystem::provider() const { return provider_.get(); }
ui::Presenter* Gta4MetalGraphicsSystem::presenter() const { return presenter_.get(); }
uint32_t Gta4MetalGraphicsSystem::GetTitleCommandAbi(uint32_t title_id) const {
  return title_id == gta4_native::kTitleId ? gta4_native::kTitleCommandAbi : 0;
}

uint32_t Gta4MetalGraphicsSystem::GetTitleSceneAbi(uint32_t title_id) const {
  return title_id == gta4_native::kTitleId ? gta4_native::scene::kPublicationAbi : 0;
}

std::unique_lock<std::mutex> Gta4MetalGraphicsSystem::LockSubmission() {
  if (!profile_submission_mutex_.load(std::memory_order_relaxed)) return std::unique_lock(renderer_mutex_);
  std::unique_lock lock(renderer_mutex_, std::try_to_lock);
  if (!lock) {
    const auto start = std::chrono::steady_clock::now();
    lock.lock();
    const uint64_t elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - start).count();
    ++contended_locks_;
    wait_ns_ += elapsed;
    peak_wait_ns_ = std::max(peak_wait_ns_, elapsed);
  }
  ++submission_locks_;
  return lock;
}

bool Gta4MetalGraphicsSystem::SubmitTitleScene(uint32_t title_id,
    const gta4_native::scene::Input& input) {
  if(title_id!=gta4_native::kTitleId)return false;
  auto lock = LockSubmission();
  if(!renderer_)return false;
  std::string error;
  const bool success=scene_runtime_&&scene_runtime_->Capture(input,error);
  if(!success) {
    ++failures_;
    if(failures_<=64 || failures_%4096==0)
      REXLOG_ERROR("gta4-metal: scene source rejected count={} geometry={:08X} material={:08X} phase={} reason={}",
          failures_,input.context.geometry,input.context.material,input.origin.retail_phase,error);
  }
  return success;
}

bool Gta4MetalGraphicsSystem::SubmitTitleAttachmentPass(uint32_t title_id,
    const gta4_native::scene::AttachmentPass& pass) {
  if (title_id != gta4_native::kTitleId || !pass.view) return false;
  auto lock = LockSubmission();
  std::string error;
  const bool accepted = scene_runtime_ && scene_runtime_->Attachment(pass, error);
  if (!accepted) REXLOG_ERROR("gta4-metal: scene attachment pass rejected: {}", error);
  return accepted;
}

bool Gta4MetalGraphicsSystem::SubmitTitleCommand(uint32_t title_id, uint32_t abi,
                                                 const void* command, size_t size) {
  gta4_native::FireTraceContext trace{};
  gta4_native::GpuPassOrigin origin{};
  std::optional<gta4_native::scene::Context> scene;
  if (title_id != gta4_native::kTitleId || !Unwrap(abi, command, size, &trace, &origin, &scene)) return false;
  auto lock = LockSubmission();
  if (!renderer_) return false;
  if (abi == gta4_native::scene::kPublicationAbi) {
    gta4_native::scene::TaskCompleted completed;
    std::string error;
    return gta4_native::scene::UnpackTaskCompleted(command,size,abi,origin,completed) &&
        scene_runtime_&&scene_runtime_->CompleteTask(completed,origin,error);
  }
  std::string error;
  const bool success=scene_runtime_ && scene_runtime_->Operation({static_cast<const std::byte*>(command),size},error);
  if (success && profile_submission_mutex_.load(std::memory_order_relaxed) && size == sizeof(gta4_native::PresentCommand)) {
    gta4_native::PresentCommand present;
    std::memcpy(&present, command, sizeof(present));
    if (present.header.type == gta4_native::CommandType::kPresent && present.submitted_frame % 300 == 0)
      REXLOG_INFO("gta4-submission-mutex: frame={} calls={} contended={} wait-ns={} max-wait-ns={}",
          present.submitted_frame, submission_locks_, contended_locks_, wait_ns_, peak_wait_ns_);
  }
  if (!success) {
    gta4_native::CommandHeader header{};
    if (size >= sizeof(header)) std::memcpy(&header, command, sizeof(header));
    ++failures_;
    if (failures_ <= 64 || failures_ % 4096 == 0)
      REXLOG_ERROR("gta4-metal: command rejected type={} count={} reason={}",
                    uint32_t(header.type), failures_, error);
  }
  return success;
}

bool Gta4MetalGraphicsSystem::ExecuteTitleCommand(uint32_t title_id, uint32_t abi,
    const void* command, size_t size, void* result, size_t result_size) {
  if (title_id != gta4_native::kTitleId || !result || !Unwrap(abi, command, size)) return false;
  auto lock = LockSubmission();
  if (!renderer_) return false;
  std::string error;
  const bool success = scene_runtime_ && scene_runtime_->Execute({static_cast<const std::byte*>(command), size},
      {static_cast<std::byte*>(result), result_size}, error);
  if (!success) REXLOG_ERROR("gta4-metal: synchronous command rejected: {}", error);
  return success;
}

void Gta4MetalGraphicsSystem::Shutdown() {
  // Wake publication waits before taking the producer lock during shutdown.
  if (presenter_) presenter_->CancelFramePacingWaits();
  {
    std::lock_guard lock(renderer_mutex_);
    scene_runtime_.reset();
    renderer_.reset();
  }
  if (presenter_) {
    auto destroy = [this] { presenter_.reset(); };
    if (app_context_ && !app_context_->IsInUIThread()) {
      if (!app_context_->CallInUIThreadSynchronous(destroy)) {
        REXLOG_ERROR("gta4-metal: UI context unavailable during presentation shutdown");
        return;
      }
    } else {
      destroy();
    }
  }
  provider_.reset();
  app_context_ = nullptr;
}
}  // namespace rex::graphics::gta4_metal
