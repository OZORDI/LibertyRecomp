#pragma once
#include "budget.h"
#include <algorithm>
#include <cstdint>
#include <span>
#include <vector>

namespace rex::graphics::gta4_native::scene {
struct Bytes {
  std::shared_ptr<const Budget::Lease> charge;
  std::vector<uint8_t> values;
};
// Full versions remove bootstrap/predecessor dependencies. Reuse requires exact
// byte equality, including initialization; a dirty mask is never an identity.
inline std::shared_ptr<const Bytes> CopyBytes(const std::shared_ptr<Budget>& budget,
    std::span<const uint8_t> source, const std::shared_ptr<const Bytes>& previous = {}) {
  if (previous && std::ranges::equal(source, previous->values)) return previous;
  if (source.size() > SIZE_MAX - sizeof(Bytes)) return {};
  auto charge = budget->Acquire(sizeof(Bytes) + source.size());
  if (!charge) return {};
  return std::make_shared<const Bytes>(Bytes{std::move(charge), {source.begin(), source.end()}});
}
}  // namespace rex::graphics::gta4_native::scene
