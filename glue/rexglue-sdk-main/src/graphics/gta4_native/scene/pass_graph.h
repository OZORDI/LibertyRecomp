#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace rex::graphics::gta4_native::scene {

// A resource is named by its owned host storage, never a guest handle. Views
// and packed aliases of the same allocation must supply the same StorageKey.
// The generation changes if the allocation name is reused.
enum class StorageDomain : uint8_t { kGpu, kOwnedBytes };
struct StorageKey {
  uint64_t allocation = 0;
  uint64_t generation = 0;
  StorageDomain domain = StorageDomain::kGpu;
  bool operator==(const StorageKey&) const = default;
};

enum class Aspect : uint8_t { kColor = 1, kDepth = 2, kStencil = 4, kBuffer = 8 };
struct SubresourceRange {
  uint32_t first_mip = 0, mip_count = 1;
  uint32_t first_layer = 0, layer_count = 1;
  uint8_t aspects = uint8_t(Aspect::kColor);
  bool operator==(const SubresourceRange&) const = default;
};
enum class Access { kRead, kWrite, kReadWrite };
struct ResourceUse {
  StorageKey storage;
  SubresourceRange range;
  Access access = Access::kRead;
  // Reads consume before. Writes publish after and require before to identify
  // the preceding contents, even if a clear discards them. A content serial is
  // independent of the storage generation.
  uint64_t before = 0, after = 0;
  std::shared_ptr<const void> owner;
};

enum class PassKind {
  kGeometry, kShadow, kReflection, kLighting, kWater, kPostProcess, kUi, kProcedural,
  kClear, kResolve, kAlias, kReadback, kPresent, kCount
};
enum class Boundary {
  kSubmission, kUnsupported, kClear, kResolve, kAlias, kReadback,
  kViewChange, kTaskChange, kPresent, kDeviceReset,
  kAttachmentChange, kTemporalConsumer, kCount
};
enum class Order {
  kStrict,
  // Set only after proving that the pass has no unlisted side effects and can
  // commute with independent passes in its view/reorder_domain. Resource
  // hazards and explicit predecessors still impose order.
  kIndependent
};

struct Pass {
  // Monotonic on the serialized submission owner, not a guest command serial.
  uint64_t occurrence = 0;
  uint64_t view = 0;
  PassKind kind = PassKind::kGeometry;
  Order order = Order::kStrict;
  uint64_t reorder_domain = 0;
  uint64_t locality_key = 0;
  // Owned semantic payload (for drawing, immutable scene records and realization). Neither this
  // payload nor a resource owner may defer reads of mutable guest memory.
  std::shared_ptr<const void> payload;
  std::vector<ResourceUse> resources;
  std::vector<uint64_t> predecessors;
};

enum class Admission {
  kAccepted, kCapacity, kInvalid, kOccurrence, kVersionConflict,
  kFeedback, kPredecessor, kAllocation, kFailed
};
enum class EncodeResult {
  kEncoded,
  // Absolutely no commands or CPU-visible side effects for this occurrence.
  kRejectedBeforeEncoding,
  // The occurrence is irrevocably owned by this path. Never replay it through
  // compatibility after a partial encode; surface the renderer failure.
  kFailedAfterEncoding
};
class PassEncoder {
 public:
  virtual ~PassEncoder() = default;
  virtual EncodeResult Encode(const Pass& pass) noexcept = 0;
  // Optional compact execution lease, prepared before encoding. It owns every
  // GPU input needed after Encode, but need not retain consumed CPU records.
  // Returning null preserves the original full-payload retirement contract.
  virtual std::shared_ptr<const void> RetirementPayload() const noexcept { return {}; }
};

namespace detail {
struct PassGraphLedger;
struct QueuedPass;
}  // namespace detail

// Attach this lease to the actual GPU submission completion handler. The graph
// retains it until completion; external observers may retain it longer. Both
// count against admission capacity, so eviction cannot revoke in-flight data.
class PassRetirement {
 public:
  enum class State { kInFlight, kCompleted, kFailed };
  bool Complete(bool successful = true) noexcept;
  State state() const noexcept { return state_.load(std::memory_order_acquire); }
  size_t pass_count() const noexcept { return passes_.size(); }

 private:
  friend class PassGraph;
  uint64_t device_epoch_ = 0;
  std::shared_ptr<detail::PassGraphLedger> ledger_;
  std::atomic<State> state_{State::kInFlight};
  std::vector<std::shared_ptr<detail::QueuedPass>> passes_;
};

struct DrainResult {
  enum class Status { kDrained, kBlockedBeforeEncoding, kFailedAfterEncoding,
                      kAllocationFailure };
  Status status = Status::kDrained;
  uint64_t stopped_occurrence = 0;
  size_t encoded = 0;
  std::shared_ptr<PassRetirement> retirement;
};
struct GraphStatistics {
  uint64_t admitted = 0, encoded = 0, rejected = 0, reordered = 0;
  uint64_t encode_rejections = 0, failed_occurrences = 0;
  uint64_t withdrawn = 0, abandoned_on_device_loss = 0;
  uint64_t collection_passes = 0, collection_skips = 0;
  std::array<uint64_t, size_t(Boundary::kCount)> boundaries{};
  size_t queued = 0, retained = 0, peak_retained = 0;
};

// Mutations and encoding run on the existing serialized submission owner.
// Complete() and destruction of retirement leases may run on GPU callbacks.
// A drain seals only the work already admitted. It says nothing about later
// producers, a title-frame boundary, or the return of a phase builder.
class PassGraph {
 public:
  struct Limits {
    size_t retained_passes = 256;
    size_t resources_per_pass = 128;
    size_t explicit_predecessors = 256;
  };
  PassGraph();
  explicit PassGraph(Limits limits);
  ~PassGraph();
  PassGraph(const PassGraph&) = delete;
  PassGraph& operator=(const PassGraph&) = delete;

  // Ownership transfers only on kAccepted. A refusal leaves the occurrence
  // entirely with the caller. Drain prior work before executing compatibility.
  // By value: an rvalue transfers its resource list without a copy; a caller
  // that moves the pass in gives it up even when admission refuses it.
  Admission Append(Pass pass) noexcept;
  DrainResult Drain(PassEncoder& encoder, Boundary boundary) noexcept;
  // Transfers admitted semantic passes without executing or claiming success.
  // The parent tracks the sealed child through actual encoding/GPU retirement.
  std::shared_ptr<PassGraph> Seal() noexcept;
  void Collect() noexcept;
  // Recovery for a pre-encode rejection. Only the last still-pending occurrence
  // may be withdrawn, and only when no later occurrence could depend on it.
  std::shared_ptr<const Pass> WithdrawLast(uint64_t occurrence) noexcept;
  // Device loss/reset is the sole cancellation path. Encoded retirement leases
  // remain alive until their real submissions report completion or failure.
  void AbandonAfterDeviceLoss() noexcept;
  bool failed() const noexcept { return failed_; }
  bool References(StorageKey storage) const noexcept;
  GraphStatistics statistics() const noexcept;
  // Predecessors currently inferred from hazards and order policy, useful for
  // validating real submission traces without exposing mutable graph nodes.
  std::span<const uint64_t> dependencies(uint64_t occurrence) const noexcept;

 private:
  Limits limits_;
  std::shared_ptr<detail::PassGraphLedger> ledger_;
  std::vector<std::shared_ptr<detail::QueuedPass>> queued_;
  std::vector<std::shared_ptr<PassRetirement>> in_flight_;
  std::vector<std::shared_ptr<PassGraph>> sealed_;
  bool Contains(uint64_t occurrence) const noexcept;
  static void Accumulate(GraphStatistics&, const GraphStatistics&) noexcept;
  uint64_t last_occurrence_ = 0;
  uint64_t device_epoch_ = 1;
  // Every sealed child observes the same completion progress independently.
  uint64_t collected_progress_ = 0;
  bool failed_ = false;
  GraphStatistics statistics_;
  // A sealed child drains on the frame encoder thread while its parent
  // collects on the scene recording thread; a busy child is skipped.
  mutable std::mutex draining_;
};

bool Overlaps(const SubresourceRange& a, const SubresourceRange& b) noexcept;

}  // namespace rex::graphics::gta4_native::scene
