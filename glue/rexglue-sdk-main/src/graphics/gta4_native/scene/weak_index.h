#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <list>
#include <memory>
#include <unordered_map>

namespace rex::graphics::gta4_native::scene {
// Memoization is not ownership admission. Published records own their versions;
// expiring or replacing this bounded lookup cannot revoke those references.
template <typename Key, typename Value, typename Hash = std::hash<Key>>
class WeakIndex {
 public:
  struct Statistics { uint64_t hits = 0, misses = 0, evicted = 0, unindexed = 0; };
  explicit WeakIndex(size_t capacity) : capacity_(capacity) {}
  WeakIndex(const WeakIndex&) = delete;
  WeakIndex& operator=(const WeakIndex&) = delete;
  std::shared_ptr<const Value> Find(const Key& key) {
    const auto found = entries_.find(key);
    if (found != entries_.end()) {
      if (auto value = found->second.value.lock()) {
        recency_.splice(recency_.end(), recency_, found->second.recency);
        ++statistics_.hits;
        return value;
      }
      Erase(found);
    }
    ++statistics_.misses;
    return {};
  }
  // Failure to cache an already-owned version must not refuse the scene draw.
  void Remember(const Key& key, const std::shared_ptr<const Value>& value) noexcept {
    if (!capacity_ || !value) { ++statistics_.unindexed; return; }
    try {
      if (const auto found = entries_.find(key); found != entries_.end()) {
        found->second.value = value;
        recency_.splice(recency_.end(), recency_, found->second.recency);
        return;
      }
      if (entries_.size() == capacity_) {
        Erase(entries_.find(recency_.front()));
        ++statistics_.evicted;
      }
      recency_.push_back(key);
      try {
        entries_.emplace(key, Entry{value, std::prev(recency_.end())});
      } catch (...) {
        recency_.pop_back();
        throw;
      }
    } catch (...) { ++statistics_.unindexed; }
  }
  void CollectExpired() {
    for (auto entry = entries_.begin(); entry != entries_.end();) {
      if (entry->second.value.expired()) entry = Erase(entry);
      else ++entry;
    }
  }
  void Clear() { entries_.clear(); recency_.clear(); }
  size_t size() const { return entries_.size(); }
  Statistics statistics() const { return statistics_; }
 private:
  struct Entry { std::weak_ptr<const Value> value; typename std::list<Key>::iterator recency; };
  using Entries = std::unordered_map<Key, Entry, Hash>;
  typename Entries::iterator Erase(typename Entries::iterator entry) {
    recency_.erase(entry->second.recency);
    return entries_.erase(entry);
  }
  size_t capacity_;
  Entries entries_;
  std::list<Key> recency_;
  Statistics statistics_{};
};
}  // namespace rex::graphics::gta4_native::scene
