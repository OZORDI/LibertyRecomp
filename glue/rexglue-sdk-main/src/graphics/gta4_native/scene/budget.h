#pragma once
#include <atomic>
#include <cstddef>
#include <memory>

namespace rex::graphics::gta4_native::scene {
// Charged ownership includes externally retained observations, not just cache
// entries. A consumer may release on another thread. No wait or unbounded queue.
class Budget : public std::enable_shared_from_this<Budget> {
 public:
  struct Lease {
    std::shared_ptr<Budget> owner;
    const size_t bytes;
    Lease(std::shared_ptr<Budget> budget, size_t count) : owner(std::move(budget)), bytes(count) {}
    ~Lease() { owner->live_.fetch_sub(bytes); }
  };
  // One producer grows a frame reservation. Ownership transfers to the worker
  // with the frame, and all of its record charges retire together.
  class Reservation {
   public:
    explicit Reservation(std::shared_ptr<Budget> budget) : budget_(std::move(budget)) {}
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;
    ~Reservation() { budget_->live_.fetch_sub(bytes_); }
    bool Grow(size_t bytes) {
      if (!budget_->Reserve(bytes)) return false;
      bytes_ += bytes;
      return true;
    }
    void Undo(size_t bytes) {
      bytes_ -= bytes;
      budget_->live_.fetch_sub(bytes);
    }
   private:
    std::shared_ptr<Budget> budget_;
    size_t bytes_ = 0;
  };
  explicit Budget(size_t limit) : limit_(limit) {}
  std::shared_ptr<const Lease> Acquire(size_t bytes) {
    if (!Reserve(bytes)) return {};
    try { return std::make_shared<const Lease>(shared_from_this(), bytes); }
    catch (...) { live_.fetch_sub(bytes); throw; }
  }
  size_t live() const { return live_.load(); }
  size_t peak() const { return peak_.load(); }
 private:
  bool Reserve(size_t bytes) {
    auto live = live_.load();
    do {
      if (live > limit_ || bytes > limit_ - live) return false;
    } while (!live_.compare_exchange_weak(live, live + bytes));
    auto peak = peak_.load();
    while (peak < live + bytes && !peak_.compare_exchange_weak(peak, live + bytes)) {}
    return true;
  }
  size_t limit_;
  std::atomic<size_t> live_{0}, peak_{0};
};

}  // namespace rex::graphics::gta4_native::scene
