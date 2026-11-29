#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

namespace rex::graphics::gta4_native::scene {

// Guest addresses are lookup keys, never lifetime identities. Entries originate
// only at an observed allocator return; a readable page does not create one.
// This registry covers the instrumented allocators, not arbitrary guest writes.
class AllocationRegistry {
  struct Accounting {
    explicit Accounting(size_t maximum) : capacity(maximum) {}
    const size_t capacity;
    std::atomic<size_t> retained{0};
    std::atomic<size_t> peak{0};
  };

 public:
  struct Record {
    const uint32_t address;
    const uint32_t size;
    const uint32_t allocator;
    const uint32_t physical_address;
    const uint64_t generation;
    const uint64_t content;
    const uint64_t event;
    ~Record() { accounting_->retained.fetch_sub(1, std::memory_order_relaxed); }

   private:
    friend class AllocationRegistry;
    Record(uint32_t address, uint32_t size, uint32_t allocator, uint32_t physical_address,
           uint64_t generation, uint64_t content, uint64_t event,
           std::shared_ptr<Accounting> accounting)
        : address(address), size(size), allocator(allocator), physical_address(physical_address), generation(generation),
          content(content), event(event), accounting_(std::move(accounting)) {}
    const std::shared_ptr<Accounting> accounting_;
  };
  using Version = std::shared_ptr<const Record>;

  struct Statistics {
    uint64_t allocations = 0, retirements = 0, writes = 0;
    uint64_t untracked_frees = 0, admission_failures = 0, overlaps = 0;
    size_t resident_records = 0, retained_records = 0, peak_records = 0;
    uint64_t event = 0;
  };

  // One lock covers the read/copy transaction and the actual allocator free.
  // Recursive entry permits a title allocator wrapper to call another observed
  // wrapper on the same thread. Never call the renderer while a mutation guard
  // is held: take the read guard before the renderer's submission lock instead.
  using Guard = std::unique_lock<std::recursive_mutex>;
  explicit AllocationRegistry(size_t maximum_records = 32768)
      : accounting_(std::make_shared<Accounting>(maximum_records)) {}
  Guard Acquire() const { return Guard(mutex_); }
  uint64_t Revision(const Guard& guard) const {
    return guard.owns_lock() && guard.mutex() == &mutex_ ? event_ : 0;
  }

  // Always establishes a new allocation lifetime, including same-address and
  // same-size reuse. Overlaps are retired conservatively before publication.
  Version Allocate(uint32_t address, uint32_t size, uint32_t allocator = 0,
                   uint32_t physical_address = UINT32_MAX) {
    auto lock = Acquire();
    if (!ValidRange(address, size)) return {};
    const auto event = NextEvent();
    if (!event || generation_ == std::numeric_limits<uint64_t>::max()) return {};
    RetireOverlaps(address, size, true);
    if (physical_address != UINT32_MAX) {
      if (uint64_t(physical_address) + size > uint64_t(UINT32_MAX) + 1) physical_address = UINT32_MAX;
      else RetirePhysicalOverlaps(physical_address, size);
    }
    const auto generation = ++generation_;
    auto record = Make(address, size, allocator, physical_address, generation, 1, event);
    if (!record) return {};
    try {
      records_.emplace(address, record);
      if (physical_address != UINT32_MAX) physical_records_.emplace(physical_address, record);
    } catch (const std::bad_alloc&) {
      if (auto it = records_.find(address); it != records_.end()) Erase(it);
      ++statistics_.admission_failures;
      return {};
    }
    ++statistics_.allocations;
    return record;
  }

  // Call before the allocator is allowed to reclaim memory, with an outer
  // Guard held through the original free. An interior pointer invalidates its
  // containing observed allocation instead of retaining potentially stale data.
  void Retire(uint32_t address) {
    if (!address) return;
    auto lock = Acquire();
    NextEvent();
    auto it = Containing(address);
    if (it == records_.end()) {
      ++statistics_.untracked_frees;
      return;
    }
    Erase(it);
    ++statistics_.retirements;
  }

  void RetireRange(uint32_t address, uint32_t size) {
    auto lock = Acquire();
    if (!ValidRange(address, size)) return;
    NextEvent();
    RetireOverlaps(address, size, false);
  }

  // Dirty publication changes content identity without changing allocation
  // identity. A failed metadata admission revokes lookup; it cannot return an
  // old clean version. Previously published snapshots remain independent.
  void Written(uint32_t address, uint32_t size) {
    auto lock = Acquire();
    if (!ValidRange(address, size)) return;
    const auto event = NextEvent();
    const auto end = uint64_t(address) + size;
    auto it = FirstOverlap(address);
    while (it != records_.end() && it->first < end) {
      auto current = it++;
      auto old = current->second;
      if (uint64_t(old->address) + old->size <= address) continue;
      auto next = event && old->content != std::numeric_limits<uint64_t>::max()
          ? Make(old->address, old->size, old->allocator, old->physical_address, old->generation,
                 old->content + 1, event) : Version{};
      if (next) {
        if (old->physical_address != UINT32_MAX) physical_records_.find(old->physical_address)->second = next;
        current->second = std::move(next);
      } else Erase(current);
      ++statistics_.writes;
    }
  }

  // The returned immutable record survives retirement, but is not a memory pin.
  // Keep an outer Guard until the corresponding source bytes have been copied.
  Version Find(uint32_t address, size_t size) const {
    auto lock = Acquire();
    if (!ValidRange(address, size)) return {};
    auto it = Containing(address);
    if (it == records_.end()) return {};
    const auto& record = it->second;
    return uint64_t(address) + size <= uint64_t(record->address) + record->size
        ? record : Version{};
  }

  bool IsCurrent(const Version& version) const {
    if (!version) return false;
    auto lock = Acquire();
    auto it = records_.find(version->address);
    return it != records_.end() && it->second->generation == version->generation &&
           it->second->content == version->content;
  }

  // Only allocator-return mappings supplied by Memory::GetPhysicalAddress are
  // indexed here. In particular, this does not invent an 0xA0000000 alias.
  Version FindPhysical(uint32_t address, size_t size) const {
    auto lock = Acquire();
    if (!size || size > uint64_t(UINT32_MAX) - address + 1) return {};
    auto it = physical_records_.upper_bound(address);
    if (it == physical_records_.begin()) return {};
    --it;
    return uint64_t(address) + size <= uint64_t(it->first) + it->second->size
        ? it->second : Version{};
  }

  Statistics statistics() const {
    auto lock = Acquire();
    auto result = statistics_;
    result.resident_records = records_.size();
    result.retained_records = accounting_->retained.load(std::memory_order_relaxed);
    result.peak_records = accounting_->peak.load(std::memory_order_relaxed);
    result.event = event_;
    return result;
  }

 private:
  using Records = std::map<uint32_t, Version>;
  static bool ValidRange(uint32_t address, size_t size) {
    return address && size && size <= uint64_t(UINT32_MAX) - address + 1;
  }
  uint64_t NextEvent() {
    if (event_ == std::numeric_limits<uint64_t>::max()) {
      records_.clear();
      physical_records_.clear();
      return 0;
    }
    return ++event_;
  }
  Records::const_iterator Containing(uint32_t address) const {
    auto it = records_.upper_bound(address);
    if (it == records_.begin()) return records_.end();
    --it;
    return uint64_t(address) < uint64_t(it->first) + it->second->size
        ? it : records_.end();
  }
  Records::iterator Containing(uint32_t address) {
    auto it = records_.upper_bound(address);
    if (it == records_.begin()) return records_.end();
    --it;
    return uint64_t(address) < uint64_t(it->first) + it->second->size
        ? it : records_.end();
  }
  Records::iterator FirstOverlap(uint32_t address) {
    auto it = records_.lower_bound(address);
    if (it != records_.begin()) {
      auto previous = std::prev(it);
      if (uint64_t(previous->first) + previous->second->size > address) it = previous;
    }
    return it;
  }
  void RetireOverlaps(uint32_t address, uint32_t size, bool allocation) {
    const auto end = uint64_t(address) + size;
    auto it = FirstOverlap(address);
    while (it != records_.end() && it->first < end) {
      it = Erase(it);
      ++statistics_.retirements;
      if (allocation) ++statistics_.overlaps;
    }
  }
  Records::iterator Erase(Records::iterator it) {
    const auto physical = it->second->physical_address;
    if (physical != UINT32_MAX) physical_records_.erase(physical);
    return records_.erase(it);
  }
  void RetirePhysicalOverlaps(uint32_t address, uint32_t size) {
    auto it = physical_records_.lower_bound(address);
    if (it != physical_records_.begin()) {
      auto previous = std::prev(it);
      if (uint64_t(previous->first) + previous->second->size > address) it = previous;
    }
    const auto end = uint64_t(address) + size;
    while (it != physical_records_.end() && it->first < end) {
      auto current = it++;
      const auto owner = records_.find(current->second->address);
      Erase(owner);
      ++statistics_.retirements;
      ++statistics_.overlaps;
    }
  }
  Version Make(uint32_t address, uint32_t size, uint32_t allocator, uint32_t physical_address,
               uint64_t generation, uint64_t content, uint64_t event) {
    const auto live = accounting_->retained.load(std::memory_order_relaxed);
    if (live >= accounting_->capacity) {
      ++statistics_.admission_failures;
      return {};
    }
    accounting_->retained.fetch_add(1, std::memory_order_relaxed);
    auto peak = accounting_->peak.load(std::memory_order_relaxed);
    while (peak < live + 1 && !accounting_->peak.compare_exchange_weak(
               peak, live + 1, std::memory_order_relaxed)) {}
    Record* record = nullptr;
    try {
      record = new Record(address, size, allocator, physical_address, generation, content, event, accounting_);
      // shared_ptr deletes record on control-block allocation failure.
      return Version(record);
    } catch (const std::bad_alloc&) {
      if (!record) accounting_->retained.fetch_sub(1, std::memory_order_relaxed);
      ++statistics_.admission_failures;
      return {};
    }
  }

  mutable std::recursive_mutex mutex_;
  Records records_;
  Records physical_records_;
  std::shared_ptr<Accounting> accounting_;
  uint64_t generation_ = 0, event_ = 0;
  Statistics statistics_;
};

}  // namespace rex::graphics::gta4_native::scene
