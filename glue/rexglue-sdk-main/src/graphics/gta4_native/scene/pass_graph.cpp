#include "pass_graph.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace rex::graphics::gta4_native::scene {
namespace detail {
struct PassGraphLedger {
  std::atomic<size_t> retained{0};
  std::atomic<size_t> peak{0};
  std::atomic<uint64_t> progress{0};
  void NotifyProgress() noexcept {
    auto value = progress.load(std::memory_order_relaxed);
    // Saturation forces collection rather than allowing a wrapped stamp to
    // hide a completion from a graph that has not been polled recently.
    for (; value != std::numeric_limits<uint64_t>::max() &&
        !progress.compare_exchange_weak(value, value + 1,
            std::memory_order_release, std::memory_order_relaxed);) {}
  }
};
struct QueuedPass {
  Pass pass;
  std::vector<uint64_t> dependencies;
  std::shared_ptr<PassGraphLedger> ledger;
  bool consumed = false;
  // Strict scene lists already supply a total order. Its transitive chain is
  // sufficient; storing every earlier occurrence makes a simple list quadratic.
  bool strict_prefix = false;
  ~QueuedPass() {
    if (ledger) ledger->retained.fetch_sub(1, std::memory_order_acq_rel);
  }
};
}  // namespace detail
namespace {
bool Writes(Access access) { return access != Access::kRead; }
bool ValidRange(const SubresourceRange& range) {
  constexpr auto maximum = std::numeric_limits<uint32_t>::max();
  constexpr uint8_t all_aspects = uint8_t(Aspect::kColor) | uint8_t(Aspect::kDepth) |
                                uint8_t(Aspect::kStencil) | uint8_t(Aspect::kBuffer);
  return range.mip_count && range.layer_count && range.aspects &&
         !(range.aspects & ~all_aspects) &&
         range.first_mip <= maximum - (range.mip_count - 1) &&
         range.first_layer <= maximum - (range.layer_count - 1);
}
bool SameRange(const ResourceUse& a, const ResourceUse& b) {
  return a.storage == b.storage && a.range == b.range;
}
bool Aliases(const ResourceUse& a, const ResourceUse& b) {
  return a.storage == b.storage && Overlaps(a.range, b.range);
}
bool CanCommute(const Pass& earlier, const Pass& later) {
  return earlier.order == Order::kIndependent && later.order == Order::kIndependent &&
         earlier.reorder_domain && earlier.reorder_domain == later.reorder_domain &&
         earlier.view == later.view;
}
bool ReorderableKind(PassKind kind) {
  // Ordered image operations and history/publication work are fences even when
  // a caller accidentally marks them independent. Geometry families must still
  // supply their specific validation domain.
  return kind == PassKind::kGeometry || kind == PassKind::kShadow ||
         kind == PassKind::kReflection || kind == PassKind::kLighting;
}
}  // namespace

bool Overlaps(const SubresourceRange& a, const SubresourceRange& b) noexcept {
  // Widen before adding so the inclusive UINT32_MAX subresource is representable.
  return (a.aspects & b.aspects) && a.first_mip < uint64_t(b.first_mip) + b.mip_count &&
         b.first_mip < uint64_t(a.first_mip) + a.mip_count &&
         a.first_layer < uint64_t(b.first_layer) + b.layer_count &&
         b.first_layer < uint64_t(a.first_layer) + a.layer_count;
}

bool PassRetirement::Complete(bool successful) noexcept {
  auto expected = State::kInFlight;
  const bool changed = state_.compare_exchange_strong(
      expected, successful ? State::kCompleted : State::kFailed,
      std::memory_order_release, std::memory_order_relaxed);
  if (changed && ledger_) ledger_->NotifyProgress();
  return changed;
}

PassGraph::PassGraph() : PassGraph(Limits{}) {}
PassGraph::PassGraph(Limits limits)
    : limits_(limits), ledger_(std::make_shared<detail::PassGraphLedger>()) {}
PassGraph::~PassGraph() = default;

bool PassGraph::References(StorageKey storage) const noexcept {
  for (const auto& node : queued_)
    for (const auto& use : node->pass.resources)
      if (use.storage == storage) return true;
  return false;
}

Admission PassGraph::Append(Pass pass) noexcept {
  auto reject = [this](Admission reason) {
    ++statistics_.rejected;
    return reason;
  };
  Collect();
  if (failed_) return reject(Admission::kFailed);
  if (!pass.occurrence || pass.occurrence <= last_occurrence_)
    return reject(Admission::kOccurrence);
  if (!pass.payload || size_t(pass.kind) >= size_t(PassKind::kCount) ||
      (pass.order != Order::kStrict && pass.order != Order::kIndependent) ||
      (pass.order == Order::kIndependent &&
       (!pass.reorder_domain || !pass.view || !ReorderableKind(pass.kind))))
    return reject(Admission::kInvalid);
  if (ledger_->retained.load(std::memory_order_acquire) >= limits_.retained_passes ||
      pass.resources.size() > limits_.resources_per_pass ||
      pass.predecessors.size() > limits_.explicit_predecessors)
    return reject(Admission::kCapacity);
  for (const auto& use : pass.resources) {
    if (!use.storage.allocation || !use.storage.generation || !use.owner ||
        !ValidRange(use.range) ||
        (use.access != Access::kRead && use.access != Access::kWrite &&
         use.access != Access::kReadWrite) ||
        (Writes(use.access) ? use.after <= use.before : use.after != use.before))
      return reject(Admission::kInvalid);
  }
  // Feedback cannot be made safe merely by ordering this pass against others.
  for (size_t i = 0; i < pass.resources.size(); ++i) {
    for (size_t j = 0; j < i; ++j) {
      const auto& a = pass.resources[i];
      const auto& b = pass.resources[j];
      if (Aliases(a, b) && (Writes(a.access) || Writes(b.access)))
        return reject(Admission::kFeedback);
      if (SameRange(a, b) && a.before != b.before)
        return reject(Admission::kVersionConflict);
    }
  }
  for (auto predecessor : pass.predecessors) {
    // A predecessor must already have entered this graph. Passed occurrences
    // may be gaps, so accepting an arbitrary smaller number would be unsafe.
    const auto found = std::ranges::any_of(queued_, [predecessor](const auto& pending) {
      return pending->pass.occurrence == predecessor;
    });
    const auto encoded = std::ranges::any_of(in_flight_, [predecessor](const auto& batch) {
      return std::ranges::any_of(batch->passes_, [predecessor](const auto& pending) {
        return pending->pass.occurrence == predecessor;
      });
    });
    const bool published=std::ranges::any_of(sealed_,[predecessor](const auto& child) {
      const std::lock_guard busy(child->draining_);
      return child->Contains(predecessor);
    });
    if (!found && !encoded && !published) return reject(Admission::kPredecessor);
  }
  // A partial-overlap write establishes a hazard, but cannot prove a complete
  // version for a differently shaped sampled view. Require the owner to split
  // those uses into matching subresources instead of guessing an alias version.
  for (const auto& use : pass.resources) {
    for (auto it = queued_.rbegin(); it != queued_.rend(); ++it) {
      bool found = false;
      for (const auto& previous : (*it)->pass.resources) {
        if (!Aliases(use, previous)) continue;
        if (!SameRange(use, previous)) {
          if (Writes(previous.access) || Writes(use.access))
            return reject(Admission::kVersionConflict);
          continue;
        }
        if (use.before != previous.after) return reject(Admission::kVersionConflict);
        found = true;
      }
      if (found) break;
    }
  }
  try {
    auto node = std::make_shared<detail::QueuedPass>();
    node->pass = std::move(pass);
    const auto& added = node->pass;
    // Every inferred edge points backward in occurrence order, so admission
    // cannot create a cycle and a failed append cannot alter predecessor state.
    node->strict_prefix=added.order==Order::kStrict &&
        (queued_.empty() || queued_.back()->strict_prefix);
    if(node->strict_prefix) {
      if(!queued_.empty())node->dependencies.push_back(queued_.back()->pass.occurrence);
    } else {
    node->dependencies.reserve(queued_.size());
    for (const auto& earlier : queued_) {
      bool depends = !CanCommute(earlier->pass, added) ||
          std::ranges::find(added.predecessors, earlier->pass.occurrence) != added.predecessors.end();
      if (!depends) {
        for (const auto& a : earlier->pass.resources) {
          for (const auto& b : added.resources) {
            if (Aliases(a, b) && (Writes(a.access) || Writes(b.access))) depends = true;
          }
        }
      }
      if (depends) node->dependencies.push_back(earlier->pass.occurrence);
    }
    }
    queued_.push_back(node);
    // All potentially throwing work is finished before ownership transfer.
    node->ledger = ledger_;
    const auto retained = ledger_->retained.fetch_add(1, std::memory_order_acq_rel) + 1;
    auto peak = ledger_->peak.load(std::memory_order_relaxed);
    while (peak < retained && !ledger_->peak.compare_exchange_weak(peak, retained)) {}
    last_occurrence_ = added.occurrence;
    ++statistics_.admitted;
    return Admission::kAccepted;
  } catch (...) {
    return reject(Admission::kAllocation);
  }
}

DrainResult PassGraph::Drain(PassEncoder& encoder, Boundary boundary) noexcept {
  const std::lock_guard draining(draining_);
  DrainResult result;
  if (size_t(boundary) < statistics_.boundaries.size()) ++statistics_.boundaries[size_t(boundary)];
  Collect();
  if (failed_) {
    result.status = DrainResult::Status::kFailedAfterEncoding;
    return result;
  }
  if (queued_.empty()) return result;
  std::shared_ptr<PassRetirement> retirement;
  std::vector<std::shared_ptr<detail::QueuedPass>> ordered;
  try {
    retirement = std::make_shared<PassRetirement>();
    retirement->device_epoch_ = device_epoch_;
    retirement->ledger_ = ledger_;
    retirement->passes_.reserve(queued_.size());
    ordered.reserve(queued_.size());
    in_flight_.reserve(in_flight_.size() + 1);
    const bool ordered_list=std::ranges::all_of(queued_,[](const auto& node) {
      return node->pass.order==Order::kStrict;
    });
    if(ordered_list) {
      // Like Skate's ordered native draw lists, a proved fixed order is a
      // linear traversal. Resource version/feedback validation still happens
      // during admission; only redundant DAG construction/sorting is avoided.
      ordered.assign(queued_.begin(),queued_.end());
    } else {
    std::vector<size_t> remaining(queued_.size(), 0);
    std::vector<bool> scheduled(queued_.size(), false);
    for (size_t i = 0; i < queued_.size(); ++i) {
      for (auto dependency : queued_[i]->dependencies) {
        auto it = std::lower_bound(queued_.begin(), queued_.end(), dependency,
            [](const auto& node, uint64_t occurrence) { return node->pass.occurrence < occurrence; });
        if (it != queued_.end() && (*it)->pass.occurrence == dependency) ++remaining[i];
      }
    }
    // Stable topological scheduling. A locality key is consulted only among
    // ready, explicitly validated independent passes; strict passes have edges
    // to every prior occurrence and block every later occurrence.
    while (ordered.size() != queued_.size()) {
      size_t chosen = queued_.size();
      for (size_t i = 0; i < queued_.size(); ++i) {
        if (scheduled[i] || remaining[i]) continue;
        if (chosen == queued_.size() ||
            queued_[i]->pass.locality_key < queued_[chosen]->pass.locality_key)
          chosen = i;
      }
      // Backward-only edges make this unreachable for valid internal state.
      if (chosen == queued_.size()) {
        result.status = DrainResult::Status::kBlockedBeforeEncoding;
        return result;
      }
      scheduled[chosen] = true;
      ordered.push_back(queued_[chosen]);
      const auto occurrence = queued_[chosen]->pass.occurrence;
      for (size_t i = 0; i < queued_.size(); ++i) {
        if (!scheduled[i] &&
            std::binary_search(queued_[i]->dependencies.begin(), queued_[i]->dependencies.end(),
                               occurrence))
          --remaining[i];
      }
    }
    }
  } catch (...) {
    result.status = DrainResult::Status::kAllocationFailure;
    return result;
  }
  const auto compact=encoder.RetirementPayload();
  for (const auto& node : ordered) {
    const auto encoded = encoder.Encode(node->pass);
    if (encoded == EncodeResult::kRejectedBeforeEncoding) {
      ++statistics_.encode_rejections;
      result.status = DrainResult::Status::kBlockedBeforeEncoding;
      result.stopped_occurrence = node->pass.occurrence;
      break;
    }
    // Retain even a partial encode. All allocations were reserved before any
    // encoder side effect, so failure cannot lose its resource retirement lease.
    retirement->passes_.push_back(node);
    node->consumed = true;
    if (compact) {
      // Uploaded constants/geometry no longer need their CPU source snapshots.
      // Preserve the occurrence receipt and compact GPU lease, including after
      // a partial encode. No allocation can fail after ownership transfers.
      node->pass.payload=compact;
      std::vector<ResourceUse>().swap(node->pass.resources);
      std::vector<uint64_t>().swap(node->pass.predecessors);
      std::vector<uint64_t>().swap(node->dependencies);
    }
    if (encoded != EncodeResult::kEncoded) {
      failed_ = true;
      ledger_->NotifyProgress();
      ++statistics_.failed_occurrences;
      result.status = DrainResult::Status::kFailedAfterEncoding;
      result.stopped_occurrence = node->pass.occurrence;
      break;
    }
    if (queued_[result.encoded] != node) ++statistics_.reordered;
    ++result.encoded;
    ++statistics_.encoded;
  }
  std::erase_if(queued_, [](const auto& node) { return node->consumed; });
  if (!retirement->passes_.empty()) {
    in_flight_.push_back(retirement);
    result.retirement = std::move(retirement);
  }
  return result;
}

bool PassGraph::Contains(uint64_t occurrence) const noexcept {
  for (const auto& node:queued_) if (node->pass.occurrence==occurrence) return true;
  for (const auto& batch:in_flight_)
    for (const auto& node:batch->passes_) if (node->pass.occurrence==occurrence) return true;
  return std::ranges::any_of(sealed_,[occurrence](const auto& child){
    const std::lock_guard busy(child->draining_);
    return child->Contains(occurrence);
  });
}
void PassGraph::Accumulate(GraphStatistics& destination,const GraphStatistics& source) noexcept {
  destination.encoded+=source.encoded;destination.encode_rejections+=source.encode_rejections;
  destination.failed_occurrences+=source.failed_occurrences;destination.reordered+=source.reordered;
  destination.abandoned_on_device_loss+=source.abandoned_on_device_loss;
  destination.collection_passes+=source.collection_passes;
  destination.collection_skips+=source.collection_skips;
  for (size_t i=0;i<destination.boundaries.size();++i) destination.boundaries[i]+=source.boundaries[i];
}
std::shared_ptr<PassGraph> PassGraph::Seal() noexcept {
  Collect();
  if (failed_ || queued_.empty()) return {};
  try {
    auto child=std::make_shared<PassGraph>(limits_);
    child->ledger_=ledger_;child->device_epoch_=device_epoch_;child->last_occurrence_=last_occurrence_;
    sealed_.push_back(child);
    child->queued_.swap(queued_);
    return child;
  } catch (...) { return {}; }
}

void PassGraph::Collect() noexcept {
  // Skate batches destruction at a frame/completed-submission boundary. Our
  // sealed children likewise cannot become reclaimable without completion or
  // an explicit cancellation/failure event. Do not rescan the submission tree
  // for each draw when no such event occurred.
  const auto progress = ledger_->progress.load(std::memory_order_acquire);
  if (progress == collected_progress_ && progress != std::numeric_limits<uint64_t>::max()) {
    ++statistics_.collection_skips;
    return;
  }
  ++statistics_.collection_passes;
  // Snapshot before the scan. A concurrent callback during collection must
  // remain visible to the next call, not be marked observed by a final load.
  collected_progress_ = progress;
  std::erase_if(in_flight_, [this](const auto& batch) {
    if (batch->device_epoch_ == device_epoch_ && batch->state() == PassRetirement::State::kFailed)
      failed_ = true;
    return batch->state() != PassRetirement::State::kInFlight;
  });
  std::erase_if(sealed_,[this](const auto& child) {
    const std::unique_lock busy(child->draining_, std::try_to_lock);
    if (!busy.owns_lock()) return false;
    child->Collect();
    if (child->device_epoch_==device_epoch_ && child->failed_) failed_=true;
    if (!child->queued_.empty() || !child->in_flight_.empty() || !child->sealed_.empty()) return false;
    Accumulate(statistics_,child->statistics_);
    return true;
  });
}

std::shared_ptr<const Pass> PassGraph::WithdrawLast(uint64_t occurrence) noexcept {
  if (failed_ || queued_.empty() || queued_.back()->pass.occurrence != occurrence) return {};
  auto node = std::move(queued_.back());
  queued_.pop_back();
  ledger_->NotifyProgress();
  ++statistics_.withdrawn;
  // An aliasing shared_ptr retains the resident-node lease along with the pass.
  const auto* pass = &node->pass;
  return {std::move(node), pass};
}

void PassGraph::AbandonAfterDeviceLoss() noexcept {
  statistics_.abandoned_on_device_loss += queued_.size();
  ++statistics_.boundaries[size_t(Boundary::kDeviceReset)];
  queued_.clear();
  for (const auto& child:sealed_) {
    const std::lock_guard busy(child->draining_);
    child->AbandonAfterDeviceLoss();
  }
  failed_ = device_epoch_ == std::numeric_limits<uint64_t>::max();
  if (!failed_) ++device_epoch_;
  ledger_->NotifyProgress();
}

GraphStatistics PassGraph::statistics() const noexcept {
  auto result = statistics_;
  result.queued = queued_.size();
  for (const auto& child:sealed_) {
    const std::lock_guard busy(child->draining_);
    const auto published=child->statistics();
    Accumulate(result,published);result.queued+=published.queued;
  }
  result.retained = ledger_->retained.load(std::memory_order_acquire);
  result.peak_retained = ledger_->peak.load(std::memory_order_acquire);
  return result;
}

std::span<const uint64_t> PassGraph::dependencies(uint64_t occurrence) const noexcept {
  for (const auto& node : queued_)
    if (node->pass.occurrence == occurrence) return node->dependencies;
  return {};
}

}  // namespace rex::graphics::gta4_native::scene
