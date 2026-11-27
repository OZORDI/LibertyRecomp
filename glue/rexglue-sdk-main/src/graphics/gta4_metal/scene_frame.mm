#include "scene_frame.h"
#include <algorithm>
#include <chrono>
#include <limits>
#include <stdexcept>

namespace rex::graphics::gta4_metal {
namespace {
thread_local std::shared_ptr<SceneFrameRecording>* recording_slot = nullptr;
using Status = SceneFrameReceipt::Status;
bool Recordable(id<MTLCommandBuffer> commands) {
  return commands && commands.status < MTLCommandBufferStatusCommitted;
}
}

void FrameLiveness::Build(std::span<const SceneFrameEntry> work) {
  Clear();
  for (size_t i=0;i<work.size();++i) {
    scratch_.clear();
    if (!work[i].operation || !work[i].operation->Accesses(scratch_)) {opaque_.push_back(uint32_t(i));continue;}
    for (const auto& access:scratch_) {
      if (!access.texture) continue;
      auto& uses=uses_[(__bridge const void*)access.texture];
      // Only the first use inside one entry decides what that entry observes.
      if (uses.empty() || uses.back().entry!=i) uses.push_back({uint32_t(i),access.replaces});
    }
  }
}
bool FrameLiveness::DiscardableAfter(id<MTLTexture> texture, size_t entry) const noexcept {
  if (!texture) return false;
  const auto found=uses_.find((__bridge const void*)texture);
  if (found==uses_.end()) return false;
  const auto& uses=found->second;
  const auto next=std::upper_bound(uses.begin(),uses.end(),entry,
      [](size_t value,const Use& use){return value<use.entry;});
  if (next==uses.end() || !next->replaces) return false;
  const auto barrier=std::upper_bound(opaque_.begin(),opaque_.end(),uint32_t(std::min<size_t>(entry,UINT32_MAX)));
  return barrier==opaque_.end() || *barrier>next->entry;
}
std::atomic<uint64_t>& DiscardedAttachmentStores() noexcept {static std::atomic<uint64_t> value{0};return value;}

bool RenderFrameScene(const FrameScene& scene, const SceneFrameExecution& execution, std::string& error) {
  if (!Recordable(execution.commands) || scene.submission != execution.commands || !scene.receipt ||
      (scene.predecessor && scene.predecessor->status.load(std::memory_order_acquire) != Status::kEncoded)) {
    error="Published scene has no matching ordered execution context";return false;
  }
  const ScopedSceneGpuTiming timing(execution.timing.get());
  auto expected=Status::kPublished;
  if (!scene.receipt->status.compare_exchange_strong(expected,Status::kEncoding)) {
    error="Published scene was already consumed or failed";return false;
  }
  try {
    // All independent shader requests start before the first blocking prepare.
    // No guest memory or producer binding state participates in this phase.
    for (const auto& entry:scene.work) {
      if (!entry.operation || !entry.charge || !entry.operation->Prewarm(error)) {
        scene.receipt->status.store(Status::kFailed,std::memory_order_release);
        if (error.empty()) error="Published scene has incomplete work";
        return false;
      }
    }
    const auto work=std::span(scene.work);
    thread_local FrameLiveness liveness;
    liveness.Build(work);
    SceneFrameExecution local=execution;
    local.liveness=&liveness;
    for (size_t first=0;first<work.size();) {
      const auto tail=work.subspan(first);
      local.entry=first;
      const size_t count=tail.front().operation->EncodeFollowing(tail,local,error);
      if (!count || count>tail.size()) {
        scene.receipt->status.store(Status::kFailed,std::memory_order_release);
        if (error.empty()) error="Published scene group failed";
        return false;
      }
      first+=count;
    }
    scene.receipt->status.store(Status::kEncoded,std::memory_order_release);return true;
  } catch (const std::exception& exception) { error=exception.what(); }
  catch (...) { error="Published scene execution failed"; }
  scene.receipt->status.store(Status::kFailed,std::memory_order_release);return false;
}

SceneFrameRecording::SceneFrameRecording(const SceneFrameExecution& execution,
    std::shared_ptr<gta4_native::scene::Budget> budget, size_t maximum_bytes, size_t maximum_operations)
    : execution_(execution), maximum_bytes_(maximum_bytes), maximum_operations_(maximum_operations),
      budget_(std::move(budget)) {}

bool SceneFrameRecording::Append(std::shared_ptr<const SceneFrameWork> operation, std::string& error) {
  if (failed_ || consuming_ || !Recordable(execution_.commands) || !budget_ || !operation ||
      (predecessor_ && predecessor_->status.load(std::memory_order_acquire)!=Status::kEncoded)) {
    error="Scene recording cannot accept another operation";return false;
  }
  const size_t payload=operation->owned_bytes();
  if (!maximum_operations_ || payload>maximum_bytes_ || sizeof(SceneFrameEntry)>maximum_bytes_-payload) {
    error="Owned scene operation exceeds the recording quota";return false;
  }
  const size_t bytes=payload+sizeof(SceneFrameEntry);
  if (work_.size()>=maximum_operations_ || bytes>maximum_bytes_-owned_bytes_) {
    if (!Consume(ScenePublicationPoint::kPressure,0,error)) return false;
  }
  try {
    auto charge=budget_->Acquire(bytes);
    if (!charge && !work_.empty()) {
      if (!Consume(ScenePublicationPoint::kPressure,0,error)) return false;
      charge=budget_->Acquire(bytes);
    }
    if (!charge) {error="Externally retained scene operations exhaust their quota";return false;}
    work_.push_back({std::move(charge),std::move(operation)});
    owned_bytes_+=bytes;
    statistics_.peak_owned_bytes=std::max(statistics_.peak_owned_bytes,owned_bytes_);
    ++statistics_.operations;return true;
  } catch (...) { error="Scene operation allocation failed";return false; }
}

std::shared_ptr<const FrameScene> SceneFrameRecording::Publish(
    ScenePublicationPoint point,uint64_t title_frame,std::string& error) {
  if (failed_ || consuming_ || !Recordable(execution_.commands) || generation_==UINT64_MAX ||
      (predecessor_ && predecessor_->status.load(std::memory_order_acquire)!=Status::kEncoded)) {
    error="Scene publication is not at an ordered cutoff";return {};
  }
  try {
    auto scene=std::make_shared<FrameScene>();
    scene->receipt=std::make_shared<SceneFrameReceipt>();
    scene->generation=++generation_;scene->title_frame=title_frame;scene->point=point;
    scene->predecessor=predecessor_;scene->submission=execution_.commands;
    scene->owned_bytes=owned_bytes_;scene->work.swap(work_);owned_bytes_=0;
    predecessor_=scene->receipt;
    ++statistics_.publications;
    statistics_.pressure_cutoffs+=point==ScenePublicationPoint::kPressure;
    return scene;
  } catch (...) { error="Scene publication allocation failed";return {}; }
}

bool SceneFrameRecording::Consume(ScenePublicationPoint point,uint64_t title_frame,std::string& error) {
  if (failed_) {error="Scene recording stopped after an execution failure";return false;}
  if (work_.empty()) return true;
  const auto scene=Publish(point,title_frame,error);
  if (!scene) return false;
  consuming_=true;
  const auto start=std::chrono::steady_clock::now();
  const bool result=RenderFrameScene(*scene,execution_,error);
  statistics_.prewarm_and_encode_ns+=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now()-start).count());
  consuming_=false;failed_=!result;
  return result;
}

ScopedSceneFrameRecording::ScopedSceneFrameRecording(std::shared_ptr<SceneFrameRecording>& slot)
    : previous_(recording_slot) { recording_slot=&slot; }
ScopedSceneFrameRecording::~ScopedSceneFrameRecording() { recording_slot=previous_; }
SceneFrameRecording* CurrentSceneFrameRecording(id<MTLCommandBuffer> commands) noexcept {
  if (!recording_slot || !*recording_slot || (*recording_slot)->consuming() ||
      !(*recording_slot)->Matches(commands)) return nullptr;
  return recording_slot->get();
}
bool SubmitSceneFrameWork(id<MTLCommandBuffer> commands,
    std::shared_ptr<const SceneFrameWork> operation,std::string& error) {
  if (!operation || !Recordable(commands)) {error="Native scene operation has no recordable submission";return false;}
  if (auto* recording=CurrentSceneFrameRecording(commands)) return recording->Append(std::move(operation),error);
  if (recording_slot && *recording_slot && !(*recording_slot)->Matches(commands)) {
    error="Native scene operation used a foreign frame submission";return false;
  }
  // Initialization and standalone utility tests have no title scene producer.
  // A consuming frame can also call a helper using the same execution context.
  SceneFrameExecution execution{commands};
  return operation->Prewarm(error) && operation->Encode(execution,error);
}
}  // namespace rex::graphics::gta4_metal
