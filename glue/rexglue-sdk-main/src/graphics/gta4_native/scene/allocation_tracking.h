#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <list>
#include <iterator>
#include <new>
#include <unordered_map>

#include <rex/graphics/gta4_native/scene_resource_stamps.h>

namespace rex::graphics::gta4_native::scene {

// Cache admission evidence, separate from the allocation registry and owned
// packets. Losing a tracking entry forces CPU source revalidation; it never
// permits a stale converted buffer or asset texture to become authoritative.
class AllocationTracking {
 public:
  enum class Kind { kBuffer, kTexture };
  enum class Action { kKeep, kValidateContents, kRetireLifetime };
  struct Source {
    Kind kind = Kind::kBuffer;
    uint32_t handle = 0;
    std::array<AllocationStamp, 3> allocations{};
    std::array<bool, 3> required{};
    uint64_t cached_host_version = 0;
    bool gpu_produced = false;
  };
  struct Decision {
    Action action = Action::kKeep;
    bool complete = false;
    bool gpu_ambiguous = false;
    bool capacity_failure = false;
  };
  struct Statistics {
    uint64_t observations = 0, contents = 0, lifetimes = 0;
    uint64_t unknown = 0, gpu_ambiguous = 0, evictions = 0, capacity_failures = 0;
    size_t entries = 0, peak_entries = 0;
  };

  explicit AllocationTracking(size_t maximum_entries = 4096) : maximum_entries_(maximum_entries) {}

  Decision Observe(const Source& source) {
    ++statistics_.observations;
    Decision decision;
    if (!source.handle) return decision;
    decision.complete = true;
    for (size_t component = 0; component < source.allocations.size(); ++component)
      if (!source.allocations[component].Valid() ||
          (source.required[component] && !source.allocations[component].generation))
        decision.complete = false;
    if (!decision.complete) ++statistics_.unknown;

    const auto found = entries_.find(source.handle);
    if (found == entries_.end()) {
      // A GPU result may already be a legitimately produced input. Absence of
      // allocation evidence cannot authorize clearing it. CPU source caches can
      // safely perform an exact comparison against their owned source bytes.
      decision.action = source.gpu_produced ? Action::kKeep : Action::kValidateContents;
      decision.gpu_ambiguous = source.gpu_produced && source.cached_host_version;
      Admit(source, decision);
      Count(decision);
      return decision;
    }

    auto& previous = found->second;
    recency_.splice(recency_.end(), recency_, previous.recency);
    bool lifetime_changed = previous.source.kind != source.kind;
    bool contents_changed = false;
    for (size_t component = 0; component < source.allocations.size(); ++component) {
      const auto& before = previous.source.allocations[component];
      const auto& after = source.allocations[component];
      if (!after.Valid() || !after.generation) continue;
      if (before.generation) {
        lifetime_changed |= before.generation != after.generation ||
            before.allocation_base != after.allocation_base ||
            before.allocation_size != after.allocation_size ||
            before.physical_base != after.physical_base;
        contents_changed |= before.content != after.content;
      }
      previous.source.allocations[component] = after;
    }
    if (lifetime_changed) {
      // A changed Metal generation means an output may have been produced after
      // the title allocation changed. Consumer-side stamps cannot order those
      // events. Preserve it and expose the missing producer proof explicitly.
      decision.gpu_ambiguous = source.gpu_produced && source.cached_host_version &&
          source.cached_host_version != previous.source.cached_host_version;
      decision.action = decision.gpu_ambiguous ? Action::kKeep : Action::kRetireLifetime;
    } else if (contents_changed || (!source.gpu_produced && !decision.complete)) {
      decision.action = source.gpu_produced ? Action::kRetireLifetime : Action::kValidateContents;
    } else if (source.gpu_produced && !decision.complete) {
      decision.gpu_ambiguous = true;
    }
    if (source.gpu_produced && decision.action == Action::kKeep && previous.gpu_ambiguous) {
      // A newly created host image under the same completely known title
      // lifetime establishes a fresh baseline. Merely revisiting an ambiguous
      // image does not turn absence of proof into an ownership guarantee.
      const bool new_proven_host = !lifetime_changed && decision.complete && previous.complete &&
          source.cached_host_version && source.cached_host_version != previous.source.cached_host_version;
      if (!new_proven_host) decision.gpu_ambiguous = true;
    }
    previous.source.kind = source.kind;
    previous.source.required = source.required;
    previous.source.cached_host_version = decision.action == Action::kRetireLifetime
        ? 0 : source.cached_host_version;
    previous.source.gpu_produced = source.gpu_produced;
    previous.gpu_ambiguous = decision.gpu_ambiguous;
    previous.complete = decision.complete;
    Count(decision);
    return decision;
  }

  void Forget(uint32_t handle) {
    if (const auto found = entries_.find(handle); found != entries_.end()) {
      recency_.erase(found->second.recency);
      entries_.erase(found);
    }
  }
  void Clear() { entries_.clear(); recency_.clear(); }
  Statistics statistics() const {
    auto result = statistics_;
    result.entries = entries_.size();
    return result;
  }

 private:
  struct Entry {
    Source source;
    std::list<uint32_t>::iterator recency;
    bool gpu_ambiguous = false, complete = false;
  };
  void Count(const Decision& decision) {
    if (decision.action == Action::kValidateContents) ++statistics_.contents;
    if (decision.action == Action::kRetireLifetime) ++statistics_.lifetimes;
    if (decision.gpu_ambiguous) ++statistics_.gpu_ambiguous;
  }
  void Admit(const Source& source, Decision& decision) {
    if (!maximum_entries_) {
      decision.capacity_failure = true;
      ++statistics_.capacity_failures;
      return;
    }
    if (entries_.size() >= maximum_entries_) {
      Forget(recency_.front());
      ++statistics_.evictions;
    }
    try {
      recency_.push_back(source.handle);
      try {
        entries_.emplace(source.handle, Entry{source, std::prev(recency_.end()),
            decision.gpu_ambiguous, decision.complete});
      } catch (...) {
        recency_.pop_back();
        throw;
      }
      statistics_.peak_entries = std::max(statistics_.peak_entries, entries_.size());
    } catch (const std::bad_alloc&) {
      decision.capacity_failure = true;
      ++statistics_.capacity_failures;
    }
  }
  const size_t maximum_entries_;
  std::list<uint32_t> recency_;
  std::unordered_map<uint32_t, Entry> entries_;
  Statistics statistics_;
};
}  // namespace rex::graphics::gta4_native::scene
