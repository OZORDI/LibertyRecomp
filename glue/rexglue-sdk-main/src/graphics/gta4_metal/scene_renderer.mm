#include "scene_renderer.h"
#include "scene_consumer.h"
#include "scene_frame.h"
#include "scene_native_pass.h"
#include <rex/logging.h>
#include <algorithm>
#include <chrono>

namespace rex::graphics::gta4_metal {
namespace {
struct Timer {
  uint64_t& total;
  std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  ~Timer() { total += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now()-start).count()); }
};
std::optional<scene::StorageLocation> Locate(const scene::ResourceVersion& resource, scene::ResourceUseRole role) {
  scene::StorageLocation result;
  if (const auto* buffer = dynamic_cast<const SceneBuffer*>(&resource)) {
    if (buffer->bytes) {
      result.storage = {uint64_t(reinterpret_cast<uintptr_t>(buffer)), resource.identity.owned_version,
                        scene::StorageDomain::kOwnedBytes};
      result.range.aspects = uint8_t(scene::Aspect::kBuffer);
      return result;
    }
    if (!buffer->buffer) return {};
    result.storage = {uint64_t(buffer->buffer.gpuAddress), 1};
    result.range.aspects = uint8_t(scene::Aspect::kBuffer);
    return result;
  }
  const auto* texture = dynamic_cast<const SceneTexture*>(&resource);
  if (!texture || !texture->image || !texture->storage || texture->image.buffer) return {};
  // Retained Metal allocations cannot recycle their IDs while a scene or its
  // GPU retirement owns them. Aliased views name the same physical root.
  auto storage = texture->image;
  uint64_t mip=0,layer=0;
  size_t nesting=0;
  while (storage.parentTexture) {
    if (++nesting>8) return {};
    mip+=storage.parentRelativeLevel; layer+=storage.parentRelativeSlice;
    if(mip>UINT32_MAX || layer>UINT32_MAX) return {};
    storage=storage.parentTexture;
  }
  result.storage = {storage.gpuResourceID._impl, 1};
  auto image = texture->image;
  result.range.first_mip = uint32_t(mip);
  result.range.mip_count = uint32_t(image.mipmapLevelCount);
  result.range.first_layer = uint32_t(layer);
  result.range.layer_count = uint32_t(image.arrayLength);
  if (image.textureType == MTLTextureTypeCube || image.textureType == MTLTextureTypeCubeArray)
    result.range.layer_count *= 6;
  const auto format=image.pixelFormat;
  if(format==MTLPixelFormatStencil8 || format==MTLPixelFormatX32_Stencil8)
    result.range.aspects=uint8_t(scene::Aspect::kStencil);
  else if(format==MTLPixelFormatDepth32Float || format==MTLPixelFormatDepth16Unorm)
    result.range.aspects=uint8_t(scene::Aspect::kDepth);
  else if(format==MTLPixelFormatDepth32Float_Stencil8 ||
          storage.pixelFormat==MTLPixelFormatDepth32Float_Stencil8 || role==scene::ResourceUseRole::kDepth)
    result.range.aspects=uint8_t(scene::Aspect::kDepth)|uint8_t(scene::Aspect::kStencil);
  return result;
}
bool ValidTargets(const scene::SceneItem& item) {
  const auto& view=item.view->data;
  if(!view.width || !view.height || !view.samples) return false;
  const auto valid=[&](const scene::Attachment& attachment) {
    if(!attachment.storage) return true;
    const auto texture=std::dynamic_pointer_cast<const SceneTexture>(attachment.storage);
    return texture && texture->image && texture->image.width==view.width &&
        texture->image.height==view.height && texture->image.sampleCount==view.samples &&
        (texture->image.usage & MTLTextureUsageRenderTarget);
  };
  return std::ranges::all_of(item.colors,valid) && std::ranges::all_of(item.auxiliary_colors,valid) && valid(item.depth);
}
// This consumer receives a sealed scene, not the producer's current renderer
// state. It owns encoder creation/continuity and consults only owned records.
class EmptyEncoder final : public scene::PassEncoder {
  scene::EncodeResult Encode(const scene::Pass&) noexcept override { return scene::EncodeResult::kRejectedBeforeEncoding; }
};
}  // namespace

bool SceneRenderer::ReferencesTexture(id<MTLTexture> image) const noexcept {
  // Unsealed lean records are not in the graph; treat them as referencing
  // every image so an alias/resolve always orders after them.
  if (image && lean_ && !lean_->empty()) return true;
  if (!image || pending_.empty()) return false;
  size_t nesting=0;
  for (; image.parentTexture && nesting<8; ++nesting) image=image.parentTexture;
  if (image.parentTexture || image.buffer) return true;
  return graph_.References({image.gpuResourceID._impl,1});
}

SceneRenderer::~SceneRenderer() {
  if(!stats_->attempted) return;
  const auto s=statistics();
  REXLOG_INFO("gta4-scene-render: attempted={} admitted={} encoded={} refused={} segments={} task-segments={} "
      "max-segment={} passes={} prepare-cpu-ns={} encode-cpu-ns={} upload-bytes={} upload-reuses={} retained={} peak={} graph-peak={}",
      s.attempted,s.admitted,s.encoded,s.refused,s.sealed_segments,s.completed_task_segments,s.peak_segment_items,
      s.render_passes,s.prepare_ns,s.encode_ns,s.uploads.bytes,s.uploads.reuses,s.retained_bytes,s.peak_retained_bytes,s.graph.peak_retained);
}
SceneAdmission SceneRenderer::Queue(const ScenePacket& packet,id<MTLCommandBuffer> commands,
    ui::metal::UploadArena& arena,std::string& error) noexcept {
  ++stats_->attempted;
  const auto refuse=[&](const char* reason, SceneAdmission status=SceneAdmission::kRejected) {
    ++stats_->refused;
    try {
      if(error.empty()) error=reason;
      if(stats_->refused<=4) REXLOG_WARN("gta4-scene-render: admission-refused occurrence={} reason={}",packet.occurrence,error);
    } catch(...) {}
    return status;
  };
  try {
    graph_.Collect();
    if(failed_ || graph_.failed()) { error="Scene scheduler is failed"; return SceneAdmission::kFailed; }
    if(!commands || commands.status>=MTLCommandBufferStatusCommitted) return refuse("Scene submission is not recordable");
    if(lean_ && !lean_->empty() && !FlushLean(error)) { failed_=true; return SceneAdmission::kFailed; }
    if (packet.ordered_inputs && packet.ordered_commands != commands)
      return refuse("Queue-ordered scene resources belong to a different submission");
    if(pending() && (commands_!=commands || arena_!=&arena || pending_.size()>=kMaximumSegmentItems))
      if(!Boundary(scene::Boundary::kSubmission,error)) return SceneAdmission::kFailed;
    Timer timer{stats_->prepare_ns};
    pending_.reserve(kMaximumSegmentItems);
    records_.reserve(kMaximumSegmentItems);
    const auto publication=publication_.Publish(packet);
    if(!publication) return refuse("Scene publication refused the record",
        publication.failure==scene::PublicationFailure::kCapacity || publication.failure==scene::PublicationFailure::kAllocation
            ? SceneAdmission::kCapacity : SceneAdmission::kRejected);
    if(!ValidTargets(*publication.item)) return refuse("Scene output realization is invalid");
    auto dependencies=scene::BuildDependencies(*publication.item,Locate);
    if(!dependencies) return refuse("Scene resource dependencies are incomplete or conflicting");
    auto charge=budget_->Acquire(sizeof(SceneDrawRecord)+sizeof(PreparedSceneDraw)+
        sizeof(scene::SceneSegment)+sizeof(std::shared_ptr<const scene::SceneItem>)+
        sizeof(std::shared_ptr<const SceneDrawRecord>)*2);
    if(!charge) return refuse("Scene execution-record budget is exhausted",SceneAdmission::kCapacity);
    auto record=std::make_shared<SceneDrawRecord>();
    record->charge=std::move(charge); record->item=publication.item;
    record->realization=static_cast<const SceneBindings&>(packet);
    if(record->realization.PipelineDevice()!=commands.device ||
        !ValidateSceneItem(*record->item,record->realization,record->inputs,error))
      return refuse("Scene input validation refused the draw");
    // One owner per submission: the graph's PassRetirement keeps every
    // encoded record (and through it each version) until the command buffer
    // completes, and that buffer retains every Metal object it encoded.
    scene::Pass pass; pass.occurrence=packet.occurrence; pass.view=record->item->view->id;
    pass.payload=record; pass.resources=std::move(dependencies.uses);
    pass.kind=record->item->pass_kind;
    const auto kind=pass.kind;
    const auto admission=graph_.Append(std::move(pass));
    if(admission==scene::Admission::kFailed || admission==scene::Admission::kOccurrence) {
      failed_=true; error="Scene graph failed or an occurrence was submitted twice"; return SceneAdmission::kFailed;
    }
    if(admission!=scene::Admission::kAccepted) return refuse("Scene dependency admission refused the draw",
        admission==scene::Admission::kCapacity || admission==scene::Admission::kAllocation
            ? SceneAdmission::kCapacity : SceneAdmission::kRejected);
    pending_.push_back(publication.item); records_.push_back(std::move(record));
    commands_=commands; arena_=&arena;
    ++stats_->admitted; ++stats_->families[size_t(kind)]; stats_->peak_segment_items=std::max(stats_->peak_segment_items,pending_.size());
    return SceneAdmission::kAccepted;
  } catch(...) { return refuse("Scene admission allocation failed",SceneAdmission::kCapacity); }
}

bool SceneRenderer::CollectCompleted(std::string& error) noexcept {
  graph_.Collect();
  if (!failed_ && !graph_.failed()) return true;
  failed_ = true;
  try { error = "Scene submission failed before resource retirement"; } catch (...) {}
  return false;
}

bool SceneRenderer::Boundary(scene::Boundary boundary,std::string& error) noexcept {
  return Drain(boundary,nullptr,error);
}
namespace {
class OwnedSceneBatch final : public SceneFrameWork {
 public:
  std::shared_ptr<const scene::SceneSegment> segment;
  std::vector<std::shared_ptr<const SceneDrawRecord>> records;
  std::shared_ptr<scene::PassGraph> graph;
  std::shared_ptr<scene::Budget> budget;
  std::shared_ptr<SceneRenderer::Statistics> totals;
  scene::Boundary boundary{};
  SceneWorkKind kind() const noexcept override { return SceneWorkKind::kGeometry; }
  size_t owned_bytes() const noexcept override {
    return sizeof(*this)+records.capacity()*sizeof(decltype(records)::value_type);
  }
  bool Prewarm(std::string& error) const override {
    for (const auto& record:records) if (record->realization.pipeline_request &&
        !record->realization.pipeline_request->Start(error)) return false;
    return true;
  }
  bool Encode(const SceneFrameExecution& execution,std::string& error) const override {
    const std::array<const OwnedSceneBatch*,1> group{this};
    return EncodeGroup(group,execution,error);
  }
  bool Accesses(std::vector<FrameTextureAccess>& out) const override {
    const auto image=[](const scene::Attachment& attachment) -> id<MTLTexture> {
      return attachment.storage ? std::static_pointer_cast<const SceneTexture>(attachment.storage)->image : nil;
    };
    for (const auto& record:records) {
      const auto& item=*record->item;
      const auto& actions=record->realization.pass_actions;
      const auto& inputs=record->inputs;
      for (size_t i=0;i<inputs.resource_count && i<inputs.resources.size();++i)
        if ([inputs.resources[i] conformsToProtocol:@protocol(MTLTexture)])
          out.push_back({(id<MTLTexture>)inputs.resources[i],false});
      for (const auto& color:item.auxiliary_colors) if (auto texture=image(color)) out.push_back({texture,false});
      for (size_t i=0;i<item.colors.size();++i)
        if (auto texture=image(item.colors[i])) out.push_back({texture,actions.colors[i]==MTLLoadActionClear});
      if (auto texture=image(item.depth))
        out.push_back({texture,actions.depth==MTLLoadActionClear && actions.stencil==MTLLoadActionClear});
    }
    return true;
  }
  size_t EncodeFollowing(std::span<const SceneFrameEntry> following,
      const SceneFrameExecution& execution,std::string& error) const override {
    std::vector<const OwnedSceneBatch*> group;
    size_t items=0;
    for (const auto& entry:following) {
      const auto* next=dynamic_cast<const OwnedSceneBatch*>(entry.operation.get());
      if (!next || next->budget!=budget || next->totals!=totals || next->records.size()>4096-items) break;
      group.push_back(next);items+=next->records.size();
    }
    if (group.empty()) {error="Owned scene group is empty";return 0;}
    // A full-surface MSAA resolve right after the group may be performed by the
    // group's last render pass; it then consumes no encoder of its own.
    const auto* fold=group.size()<following.size()
        ?dynamic_cast<const NativeMsaaResolve*>(following[group.size()].operation.get()):nullptr;
    bool folded=false;
    if (!EncodeGroup(group,execution,error,fold,&folded)) return 0;
    return group.size()+(folded?1:0);
  }
 private:
  bool EncodeGroup(std::span<const OwnedSceneBatch* const> group,
      const SceneFrameExecution& execution,std::string& error,
      const NativeMsaaResolve* fold=nullptr,bool* folded=nullptr) const {
    if (!execution.arena || !execution.uploads) {error="Owned scene batch has no frame upload context";return false;}
    Timer timer{totals->encode_ns};
    size_t count=0;
    for (const auto* part:group) {
      if (!part->segment || !part->graph || part->records.size()>4096-count) {
        error="Owned scene group exceeds its bounded preparation extent";return false;
      }
      count+=part->records.size();
    }
    auto combined=std::make_shared<scene::SceneSegment>();
    // Queue prepaid the combined header, input references and prepared entry
    // with every execution record. Reusing that lease cannot fail at a full quota.
    combined->charge=group.front()->records.front()->charge;
    combined->items.reserve(count);
    std::vector<std::shared_ptr<const SceneDrawRecord>> inputs;inputs.reserve(count);
    for (const auto* part:group) {
      combined->items.insert(combined->items.end(),part->segment->items.begin(),part->segment->items.end());
      inputs.insert(inputs.end(),part->records.begin(),part->records.end());
    }
    // This is an execution cutoff across already sealed inputs, not evidence
    // that a guest phase builder or every task in a game frame has completed.
    combined->evidence.last_occurrence=combined->items.back()->occurrence;
    SceneConsumer consumer(combined,execution.commands,totals->render_passes,error);
    if (!consumer.Prepare(inputs,*execution.arena,*execution.uploads,totals->uploads,budget)) return false;
    consumer.SetExecution(&execution,execution.entry+group.size()-1);
    if (fold) consumer.FoldResolve(fold);
    bool successful=true;
    for (const auto* part:group) {
      auto result=part->graph->Drain(consumer,part->boundary);
      if (result.retirement) {
        const auto retirement=result.retirement;
        [execution.commands addCompletedHandler:^(id<MTLCommandBuffer> commands) {
          retirement->Complete(commands.status==MTLCommandBufferStatusCompleted);
        }];
      }
      totals->encoded+=result.encoded;
      if (result.status!=scene::DrainResult::Status::kDrained || result.encoded!=part->segment->items.size()) {
        successful=false;
        if (error.empty()) error="Published scene batch failed; replay is forbidden";
        break;
      }
    }
    // Close the last pass explicitly so a folded resolve can pick its store action.
    const bool resolved=consumer.Finish();
    if (folded) *folded=successful && fold && resolved;
    if (folded && *folded) ++totals->folded_msaa_resolves;
    const auto bindings=consumer.statistics();
    totals->bindings.calls+=bindings.calls;totals->bindings.skipped+=bindings.skipped;
    totals->bindings.residency_calls+=bindings.residency_calls;
    totals->bindings.residency_skipped+=bindings.residency_skipped;
    return successful;
  }
};
}
bool SceneRenderer::Drain(scene::Boundary boundary,const scene::SealEvidence* completed,std::string& error) noexcept {
  try {
    graph_.Collect();
    if(failed_ || graph_.failed()) { error="Scene scheduler cannot continue after failure"; return false; }
    if(lean_ && !lean_->empty()) {
      if(!pending_.empty()) { failed_=true; error="Owned and lean scene records are both pending"; return false; }
      if(!FlushLean(error)) { failed_=true; return false; }
      return true;
    }
    if(pending_.empty()) return true;
    scene::SealEvidence evidence=completed?*completed:scene::SealEvidence{};
    evidence.last_occurrence=pending_.back()->occurrence;
    const auto segment=publication_.Seal(pending_,evidence);
    if(!segment || !commands_ || !arena_ || records_.size()!=pending_.size() ||
        commands_.status>=MTLCommandBufferStatusCommitted) {
      failed_=true; error="Accepted scene could not be sealed before its consumer"; return false;
    }
    auto work=std::make_shared<OwnedSceneBatch>();
    work->segment=segment;work->records=records_;work->budget=budget_;work->totals=stats_;work->boundary=boundary;
    work->graph=graph_.Seal();
    if (!work->graph) {error="Accepted scene graph could not be published";failed_=true;return false;}
    if (auto* recording=CurrentSceneFrameRecording(commands_)) {
      if (!recording->Append(work,error)) {failed_=true;return false;}
    } else {
      SceneFrameExecution execution{commands_,arena_,&UploadCache(commands_)};
      if (!work->Prewarm(error) || !work->Encode(execution,error)) {failed_=true;return false;}
    }
    ++stats_->sealed_segments;
    stats_->completed_task_segments+=evidence.kind==scene::SealKind::kCompletedTask;
    pending_.clear();records_.clear();commands_=nil;arena_=nullptr;
    return true;
  } catch (...) {
    failed_=true;try {error="Scene publication failed";} catch (...) {}return false;
  }
}
bool SceneRenderer::CompleteTask(const scene::TaskCompleted& task,const gta4_native::GpuPassOrigin& origin,
    std::string& error) noexcept {
  try {
    if(!scene::ValidTaskCompleted(task,origin)) { error="Invalid scene task completion evidence"; return false; }
    for(const auto& previous:completed_) if(previous.producer_generation==task.producer_generation &&
        previous.arena_generation==task.arena_generation && previous.command_execution==task.command_execution) {
      if(previous!=task) { error="Conflicting scene task completion receipt"; return false; }
      return Boundary(scene::Boundary::kTaskChange,error);
    }
    scene::SealEvidence evidence;
    evidence.task={task.producer_generation,task.arena_generation,task.command_execution};
    if(pending() && std::ranges::all_of(pending_,[&](const auto& item){return item->epoch==evidence.task;})) {
      evidence.kind=scene::SealKind::kCompletedTask;
      evidence.terminal_serial=task.terminal_serial; evidence.executed_commands=uint32_t(task.executed_commands);
      evidence.producer_closed=evidence.terminal_executed=evidence.nested_scopes_closed=true;
    }
    if(!Drain(scene::Boundary::kTaskChange,&evidence,error)) return false;
    completed_[next_completed_++ % completed_.size()]=task; ++stats_->completed_tasks;
    return true;
  } catch(...) { try { error="Scene task completion failed"; } catch(...) {} return false; }
}
void SceneRenderer::DeviceLost() noexcept {
  graph_.AbandonAfterDeviceLoss(); pending_.clear(); records_.clear(); commands_=nil; arena_=nullptr;
  lean_.reset();
  uploads_.Clear(); upload_commands_=nil; failed_=false;
}
SceneAdmission SceneRenderer::QueueLean(LeanDraw&& draw, const std::shared_ptr<ScenePipeline>& pipeline,
    const std::shared_ptr<SceneDepthState>& depth, id<MTLCommandBuffer> commands, bool cache_state,
    std::string& error) noexcept {
  try {
    graph_.Collect();
    if(failed_ || graph_.failed()) { error="Scene scheduler is failed"; return SceneAdmission::kFailed; }
    if(!commands || commands.status>=MTLCommandBufferStatusCommitted) return SceneAdmission::kRejected;
    // Earlier owned items take their recording position before this record.
    if(!pending_.empty() && !Drain(scene::Boundary::kSubmission,nullptr,error)) return SceneAdmission::kFailed;
    if(lean_ && (lean_->commands()!=commands || lean_->full() || lean_->cache_state()!=cache_state) &&
        !FlushLean(error)) { failed_=true; return SceneAdmission::kFailed; }
    if(!lean_) lean_=std::make_shared<LeanBatch>(commands,cache_state);
    if(!lean_->Append(std::move(draw),pipeline,depth)) return SceneAdmission::kRejected;
    return SceneAdmission::kAccepted;
  } catch(...) { return SceneAdmission::kCapacity; }
}
bool SceneRenderer::FlushLean(std::string& error) noexcept {
  try {
    auto work=std::move(lean_); lean_.reset();
    if(!work || work->empty()) return true;
    GlobalLeanStatistics().batches.fetch_add(1,std::memory_order_relaxed);
    if(auto* recording=CurrentSceneFrameRecording(work->commands())) return recording->Append(std::move(work),error);
    SceneFrameExecution execution{work->commands(),arena_,&UploadCache(work->commands())};
    return work->Prewarm(error) && work->Encode(execution,error);
  } catch(...) { try { error="Lean scene publication failed"; } catch(...) {} return false; }
}
SceneRenderer::Statistics SceneRenderer::statistics() const {
  auto result=*stats_; result.graph=graph_.statistics();
  result.retained_bytes=budget_->live()+publication_.retained_bytes();
  result.peak_retained_bytes=budget_->peak()+publication_.peak_retained_bytes();
  return result;
}
}  // namespace rex::graphics::gta4_metal
