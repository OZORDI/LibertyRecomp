#pragma once
#include <algorithm>
#include <deque>
#include <memory>

namespace rex::graphics::gta4_metal {
// The caller owns synchronization and byte admission. Required visible work
// moves ahead of speculative work without duplicating or abandoning any job.
template <typename Job> class TextureWorkQueue {
 public:
  using Item = std::shared_ptr<Job>;
  bool empty() const { return jobs_.empty(); }
  void Push(const Item& item) { jobs_.push_back(item); }
  bool Promote(const Item& item) {
    const auto found=std::find(jobs_.begin(),jobs_.end(),item);
    if (found==jobs_.end() || found==jobs_.begin()) return false;
    std::rotate(jobs_.begin(),found,std::next(found));
    return true;
  }
  Item Pop() {
    if (jobs_.empty()) return {};
    auto result=std::move(jobs_.front());jobs_.pop_front();return result;
  }
 private:
  std::deque<Item> jobs_;
};
}  // namespace rex::graphics::gta4_metal
