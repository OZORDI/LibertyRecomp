#include "scene_frame.h"
#include "constant_upload_cache.h"
#include "ui/metal/upload_arena.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <pthread.h>
#include <stdexcept>
#include <thread>

namespace rex::graphics::gta4_metal {
namespace {
thread_local std::shared_ptr<SceneFrameRecording>* recording_slot = nullptr;
using Status = SceneFrameReceipt::Status;
bool Recordable(id<MTLCommandBuffer> commands) {
  return commands && commands.status < MTLCommandBufferStatusCommitted;
}

// A streamed publication: one finished prefix of a title frame, encoded into
// its own command buffer. Jobs run strictly in push order on one thread, so
// their commits (and therefore GPU order) follow the recording order, and all
// of them precede the title submission, which waits on the last signal.
struct StreamJob {
  std::shared_ptr<const FrameScene> scene;
  SceneFrameExecution execution;
  std::unique_ptr<ConstantUploadCache<ui::metal::UploadSlice>> uploads;
  id<MTLEvent> event = nil;
  uint64_t value = 0;
};
class FrameEncoder {
 public:
  static FrameEncoder& Get() {
    static FrameEncoder* encoder = new FrameEncoder();  // process lifetime; never joined at exit
    return *encoder;
  }
  void Push(StreamJob job) {
    {
      std::lock_guard lock(mutex_);
      if (!started_) { std::thread([this] { Run(); }).detach(); started_ = true; }
      jobs_.push_back(std::move(job)); ++pending_;
    }
    wake_.notify_one();
  }
  bool Drain(std::string& error) {
    std::unique_lock lock(mutex_);
    idle_.wait(lock, [&] { return pending_ == 0; });
    if (failure_.empty()) return true;
    error = std::move(failure_); failure_.clear();
    return false;
  }
 private:
  void Run() {
    pthread_setname_np("Liberty frame encoder");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    for (;;) {
      StreamJob job;
      {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return !jobs_.empty(); });
        job = std::move(jobs_.front()); jobs_.pop_front();
      }
      std::string error;
      bool good = false;
      @autoreleasepool {
        try { good = RenderFrameScene(*job.scene, job.execution, error); }
        catch (...) { error = "Streamed scene encoding raised an exception"; }
        // Always signal: the title submission waits on this value.
        id<MTLCommandBuffer> commands = job.execution.commands;
        [commands encodeSignalEvent:job.event value:job.value];
        [commands commit];
        job = StreamJob{};
      }
      {
        std::lock_guard lock(mutex_);
        if (!good && failure_.empty()) failure_ = error.empty() ? "Streamed scene encoding failed" : error;
        --pending_;
      }
      idle_.notify_all();
    }
  }
  std::mutex mutex_;
  std::condition_variable wake_, idle_;
  std::deque<StreamJob> jobs_;
  size_t pending_ = 0;
  bool started_ = false;
  std::string failure_;
};
// A publication is streamed once it holds this many finished entries.
constexpr size_t kStreamEntries = 8;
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
  if (!Recordable(execution.commands) || scene.submission != execution.Identity() || !scene.receipt ||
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
      (predecessor_ && predecessor_->status.load(std::memory_order_acquire)==Status::kFailed)) {
    error="Scene recording cannot accept another operation";return false;
  }
  const bool asynchronous=operation->Asynchronous();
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
    synchronous_entries_+=!asynchronous;
    statistics_.peak_owned_bytes=std::max(statistics_.peak_owned_bytes,owned_bytes_);
    ++statistics_.operations;
  } catch (...) { error="Scene operation allocation failed";return false; }
  if (work_.size()<kStreamEntries || work_.back().operation->Continues()) return true;
  return Stream(error);
}

bool SceneFrameRecording::Stream(std::string& error) {
  if (main_encoded_ || synchronous_entries_ || execution_.timing || work_.empty()) return true;
  try {
    id<MTLCommandBuffer> main=execution_.commands;
    id<MTLCommandBuffer> commands=[main.commandQueue commandBuffer];
    if (!commands) return true;  // the title submission encodes it later instead
    if (!event_) event_=[main.device newEvent];
    if (!event_) return true;
    auto scene=Publish(ScenePublicationPoint::kStream,0,error);
    if (!scene) {failed_=true;return false;}
    commands.label=@"Liberty streamed scene";
    StreamJob job;
    job.scene=std::move(scene);
    job.execution=execution_;
    job.execution.commands=commands; job.execution.submission=main; job.execution.timing=nullptr;
    job.uploads=std::make_unique<ConstantUploadCache<ui::metal::UploadSlice>>();
    job.execution.uploads=job.uploads.get();
    job.event=event_; job.value=++event_value_;
    ++statistics_.streamed;
    StreamedScenePublications().fetch_add(1,std::memory_order_relaxed);
    FrameEncoder::Get().Push(std::move(job));
    return true;
  } catch (...) { error="Scene streaming allocation failed";failed_=true;return false; }
}

bool SceneFrameRecording::Synchronize(std::string& error) {
  if (!event_value_) return true;
  if (!FrameEncoder::Get().Drain(error)) {failed_=true;return false;}
  if (event_value_>waited_value_) {
    [execution_.commands encodeWaitForEvent:event_ value:event_value_];
    waited_value_=event_value_;
  }
  return true;
}
std::shared_ptr<const FrameScene> SceneFrameRecording::Publish(
    ScenePublicationPoint point,uint64_t title_frame,std::string& error) {
  // A streamed predecessor may still be encoding on the frame encoder thread;
  // that thread executes publications in order, so only a failure blocks.
  if (failed_ || consuming_ || !Recordable(execution_.commands) || generation_==UINT64_MAX ||
      (predecessor_ && predecessor_->status.load(std::memory_order_acquire)==Status::kFailed)) {
    error="Scene publication is not at an ordered cutoff";return {};
  }
  try {
    auto scene=std::make_shared<FrameScene>();
    scene->receipt=std::make_shared<SceneFrameReceipt>();
    scene->generation=++generation_;scene->title_frame=title_frame;scene->point=point;
    scene->predecessor=predecessor_;scene->submission=execution_.commands;
    scene->owned_bytes=owned_bytes_;scene->work.swap(work_);owned_bytes_=0;synchronous_entries_=0;
    predecessor_=scene->receipt;
    ++statistics_.publications;
    statistics_.pressure_cutoffs+=point==ScenePublicationPoint::kPressure;
    return scene;
  } catch (...) { error="Scene publication allocation failed";return {}; }
}

bool SceneFrameRecording::Consume(ScenePublicationPoint point,uint64_t title_frame,std::string& error) {
  if (failed_) {error="Scene recording stopped after an execution failure";return false;}
  if (point==ScenePublicationPoint::kPressure) {
    // Reclaim quota without encoding into the title submission, so later
    // prefixes can still stream ahead of it.
    const auto streamed=statistics_.streamed;
    if (!work_.empty() && !Stream(error)) return false;
    if (statistics_.streamed!=streamed) {
      ++statistics_.pressure_cutoffs;
      if (!FrameEncoder::Get().Drain(error)) {failed_=true;return false;}
      return true;
    }
  }
  if (!Synchronize(error)) return false;
  if (work_.empty()) return true;
  const auto scene=Publish(point,title_frame,error);
  if (!scene) return false;
  main_encoded_=true;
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
bool DrainSceneFrameEncoder(std::string& error) { return FrameEncoder::Get().Drain(error); }
std::atomic<uint64_t>& StreamedScenePublications() noexcept {static std::atomic<uint64_t> value{0};return value;}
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
