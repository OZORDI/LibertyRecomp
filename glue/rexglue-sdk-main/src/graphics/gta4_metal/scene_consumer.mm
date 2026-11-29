#include "scene_consumer.h"
#include "scene_gpu_timing.h"
#include "scene_native_pass.h"
#include <algorithm>
#include <rex/logging.h>

namespace rex::graphics::gta4_metal {
namespace {
id<MTLTexture> Image(const scene::Attachment& attachment) {
  return attachment.storage ? std::static_pointer_cast<const SceneTexture>(attachment.storage)->image : nil;
}
}  // namespace
SceneConsumer::SceneConsumer(std::shared_ptr<const scene::SceneSegment> segment,
    id<MTLCommandBuffer> commands, uint64_t& passes, std::string& error)
    : segment_(std::move(segment)), commands_(commands), passes_(passes), error_(error) {}
SceneConsumer::~SceneConsumer() { End(); }

bool SceneConsumer::Prepare(std::span<const std::shared_ptr<const SceneDrawRecord>> records,
    ui::metal::UploadArena& arena, ConstantUploadCache<ui::metal::UploadSlice>& uploads,
    SceneUploadStatistics& statistics, const std::shared_ptr<scene::Budget>& budget) noexcept {
  try {
    if (ready_ || !segment_ || !commands_ || commands_.status >= MTLCommandBufferStatusCommitted ||
        records.empty() || records.size() != segment_->items.size()) {
      error_ = "Invalid sealed-scene execution context"; return false;
    }
    prepared_.clear(); prepared_.reserve(records.size());
    const auto retirement = records.front() ? records.front()->retirement : nullptr;
    for (size_t i=0;i<records.size();++i) {
      if (!records[i] || records[i]->item!=segment_->items[i]) {
        error_="Execution records do not match the sealed publication"; return false;
      }
      if (records[i]->retirement != retirement ||
          (retirement && (!retirement->Matches(execution_ ? execution_->Identity() : commands_,budget) || !retirement->CanPrepare(*records[i])))) {
        error_="Prepaid scene resources belong to a different submission or were already prepared"; return false;
      }
    }
    // Give independent compiler requests the whole segment's preparation lead
    // time. This happens only after publication; admission never starts Metal.
    for (const auto& record : records) {
      const auto& request=record->realization.pipeline_request;
      if (request && !request->Start(error_)) return false;
    }
    // Resolve every input before any load action or primitive is encoded.
    // A preparation failure never leaves a partly drawn publication.
    for (size_t i = 0; i < records.size(); ++i) {
      const auto& record = records[i];
      if (!record || record->item != segment_->items[i]) {
        error_ = "Execution records do not match the sealed publication"; return false;
      }
      Entry entry; entry.record = record;
      const std::shared_ptr<const SceneInputBindings> inputs(record, &record->inputs);
      if (!UploadSceneItem(*record->item, record->realization, inputs,
          commands_.device, arena, uploads, statistics, entry.draw, error_)) return false;
      prepared_.push_back(std::move(entry));
    }
    if (retirement) {
      for (const auto& entry : prepared_)
        if (!retirement->StorePrepared(*entry.record, entry.draw)) {
          error_="Unable to retain the prepared Metal inputs"; return false;
        }
    }
    retirement_ = retirement;
    encoded_.assign(prepared_.size(), false);
    ready_ = true; return true;
  } catch (...) {
    try { error_ = "Sealed-scene preparation failed"; } catch (...) {}
    return false;
  }
}
scene::EncodeResult SceneConsumer::Encode(const scene::Pass& pass) noexcept {
  try {
    const auto record = std::static_pointer_cast<const SceneDrawRecord>(pass.payload);
    if (!ready_ || !record || !record->item) {
      error_ = "Scene pass has no prepared owned draw";
      return scene::EncodeResult::kRejectedBeforeEncoding;
    }
    const auto found = std::lower_bound(prepared_.begin(), prepared_.end(), pass.occurrence,
        [](const auto& entry, uint64_t occurrence) { return entry.record->item->occurrence < occurrence; });
    if (found == prepared_.end() || found->record != record) {
      error_ = "Scheduled draw is not in the sealed scene";
      return scene::EncodeResult::kRejectedBeforeEncoding;
    }
    if (!Begin(*record)) return scene::EncodeResult::kRejectedBeforeEncoding;
    encoded_[size_t(found - prepared_.begin())] = true;
    // Pass creation can execute load clears: failures after this point are
    // irrevocable even if no primitive has been recorded yet.
    const auto result = EncodePreparedSceneItem(*record->item, record->realization,
        found->draw, encoder_, bindings_, error_);
    if (result == scene::EncodeResult::kEncoded && profile_.active())
      profile_.Draw(record->realization.profile_key, record->item->indexed ? 0 : record->item->count,
          record->item->indexed ? record->item->count : 0);
    return result == scene::EncodeResult::kEncoded ? result : scene::EncodeResult::kFailedAfterEncoding;
  } catch (...) {
    try { error_ = "Sealed scene pass failed"; } catch (...) {}
    return encoder_ ? scene::EncodeResult::kFailedAfterEncoding : scene::EncodeResult::kRejectedBeforeEncoding;
  }
}
void SceneConsumer::End() {
  if (profile_.active()) {
    REXLOG_INFO("gta4-metal-profile-scope recording={} scope={} width={} height={} entries={} draws={} overflow={}",
        profile_.recording(),profile_.scope(),profile_.width(),profile_.height(),
        profile_.members().size(),profile_.draws(),profile_.overflow());
    for (const auto& value : profile_.members()) REXLOG_INFO(
        "gta4-metal-profile-member recording={} scope={} phase={} vs={:016X} ps={:016X} variant={:X} samples={} draws={} vertices={} indices={}",
        profile_.recording(),profile_.scope(),value.key.phase,value.key.vertex,value.key.pixel,
        value.key.variant,value.key.samples,value.draws,value.vertices,value.indices);
    profile_.End();
  }
  if (encoder_) {
    // Only the final pass of the consumer resolves a fold; an earlier pass with
    // the same source stores normally and leaves the resolve to the fallback.
    static const SceneFrameExecution kNoExecution{};
    folded_ |= stores_.End(encoder_, [&](id<MTLTexture> texture) { return NextUse(texture); },
                           execution_ ? *execution_ : kNoExecution, group_entry_, finishing_);
    [encoder_ endEncoding]; encoder_ = nil;
  }
  active_ = nullptr; visibility_ = nil; bindings_.Reset(cache_state_);
}
PassStores::Next SceneConsumer::NextUse(id<MTLTexture> texture) const noexcept {
  for (size_t i = 0; i < prepared_.size(); ++i) {
    if (encoded_[i]) continue;
    const auto& item = *prepared_[i].record->item;
    for (const auto& color : item.colors) if (Image(color) == texture) return PassStores::Next::kUses;
    for (const auto& color : item.auxiliary_colors) if (Image(color) == texture) return PassStores::Next::kUses;
    if (Image(item.depth) == texture) return PassStores::Next::kUses;
    const auto& inputs = prepared_[i].record->inputs;
    for (size_t r = 0; r < inputs.resource_count && r < inputs.resources.size(); ++r)
      if (inputs.resources[r] == texture) return PassStores::Next::kUses;
  }
  return PassStores::Next::kNone;
}
bool SceneConsumer::FoldResolve(const NativeMsaaResolve* fold) noexcept {
  if (!ready_ || encoder_ || !fold || !fold->source || !fold->destination || fold->source == fold->destination) return false;
  id<MTLTexture> destination = fold->destination;
  for (const auto& entry : prepared_) {
    const auto& item = *entry.record->item;
    for (const auto& color : item.colors) if (Image(color) == destination) return false;
    for (const auto& color : item.auxiliary_colors) if (Image(color) == destination) return false;
    if (Image(item.depth) == destination) return false;
    const auto& inputs = entry.record->inputs;
    for (size_t i = 0; i < inputs.resource_count && i < inputs.resources.size(); ++i)
      if (inputs.resources[i] == destination) return false;
  }
  fold_ = fold;
  return true;
}
bool SceneConsumer::Finish() noexcept {
  finishing_ = true; End(); finishing_ = false;
  return folded_;
}
bool SceneConsumer::Begin(const SceneDrawRecord& record) {
    const auto& item=*record.item;
    const auto& view=item.view->data;
    const auto& actions=record.realization.pass_actions;
    bool same=encoder_ && visibility_==record.realization.visibility &&
        profiling_==record.realization.profile && cache_state_==record.realization.cache_state &&
        active_->view->data.width==view.width && active_->view->data.height==view.height &&
        active_->view->data.samples==view.samples && Image(active_->depth)==Image(item.depth);
    if(same) {
      for(size_t i=0;i<item.colors.size();++i)
        same &= Image(active_->colors[i])==Image(item.colors[i]) &&
            (!item.colors[i].storage || actions.colors[i]==MTLLoadActionLoad);
      for(size_t i=0;i<item.auxiliary_colors.size();++i)
        same &= Image(active_->auxiliary_colors[i])==Image(item.auxiliary_colors[i]);
      same &= !item.depth.storage || (actions.depth==MTLLoadActionLoad && actions.stencil==MTLLoadActionLoad);
    }
    if(same) return true;
    End();
    cache_state_ = record.realization.cache_state; bindings_.Reset(cache_state_);
    visibility_ = record.realization.visibility; profiling_ = record.realization.profile;
    auto descriptor=[MTLRenderPassDescriptor renderPassDescriptor];
    descriptor.visibilityResultBuffer=visibility_;
    for(size_t i=0;i<item.colors.size();++i) if(auto image=Image(item.colors[i])) {
      auto attachment=descriptor.colorAttachments[i];
      attachment.texture=image; attachment.loadAction=actions.colors[i];
      attachment.clearColor=actions.clear_colors[i];
    }
    for(size_t i=0;i<item.auxiliary_colors.size();++i) if(auto image=Image(item.auxiliary_colors[i])) {
      auto attachment=descriptor.colorAttachments[item.colors.size()+i];
      attachment.texture=image; attachment.loadAction=MTLLoadActionLoad;
    }
    if(auto image=Image(item.depth)) {
      descriptor.depthAttachment.texture=descriptor.stencilAttachment.texture=image;
      descriptor.depthAttachment.loadAction=actions.depth; descriptor.stencilAttachment.loadAction=actions.stencil;
      descriptor.depthAttachment.clearDepth=actions.clear_depth; descriptor.stencilAttachment.clearStencil=actions.clear_stencil;
    }
    stores_.Begin(descriptor,fold_);
    descriptor.renderTargetWidth=view.width; descriptor.renderTargetHeight=view.height;
    descriptor.defaultRasterSampleCount=view.samples;
    if (auto* timing=CurrentSceneGpuTiming()) timing->Render(descriptor,
        [NSString stringWithFormat:@"Scene phase=%u kind=%u %ux%u samples=%u",item.origin.retail_phase,
            uint32_t(item.pass_kind),view.width,view.height,view.samples]);
    encoder_=[commands_ renderCommandEncoderWithDescriptor:descriptor];
    if(!encoder_) { error_="Owned scene render pass creation failed"; return false; }
    // Formatted labels allocate per pass; keep them for GPU timing/captures.
    encoder_.label=CurrentSceneGpuTiming()||[MTLCaptureManager sharedCaptureManager].isCapturing
        ?[NSString stringWithFormat:@"Liberty owned scene phase=%u scope=%llu",item.origin.retail_phase,item.origin.scope]
        :@"Liberty owned scene";
    active_=&item; ++passes_;
    if (profiling_) {
      profile_.Begin(record.realization.recording,passes_,view.width,view.height);
      encoder_.label=[NSString stringWithFormat:@"Liberty scene r%llu s%llu",record.realization.recording,passes_];
    }
    return true;
  }
}  // namespace rex::graphics::gta4_metal
