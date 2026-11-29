#pragma once

#import <Metal/Metal.h>
#include "../gta4_native/scene/budget.h"
#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace rex::graphics::gta4_metal {
struct SceneDrawRecord;
struct PreparedSceneDraw;

// One ownership set for a real GPU submission, not one reconstructed set per
// consumed draw group. Resource caches may release names without revoking these
// physical owners. Actual completion/retirement receipts retain this set.
class SceneRetirement final {
  enum class PinKind : uint8_t { kEmpty, kObject, kRoot, kInput };
  struct Pin {
    const void* key = nullptr;
    PinKind kind = PinKind::kEmpty;
    std::shared_ptr<const void> owner;
    id object = nil;
  };
  struct Table {
    std::shared_ptr<const gta4_native::scene::Budget::Lease> charge;
    std::unique_ptr<Pin[]> entries;
    size_t capacity = 0;
  };
 public:
  // Calculated from the actual preparation contract: two programs, six
  // uploaded banks, seventeen transient streams, one index stream and spare
  // visibility ownership. These are metadata slots, not new GPU allocations.
  static constexpr size_t kLateObjectCapacity = 27;
  struct Slot {
    std::shared_ptr<const gta4_native::scene::Budget::Lease> charge;
    std::unique_ptr<Slot> next;
    struct Object { id value = nil; Object* next = nullptr; };
    std::array<Object, kLateObjectCapacity> objects{};
    std::shared_ptr<std::atomic<size_t>> accounted_bytes;
    const SceneRetirement* owner = nullptr;
    uint64_t occurrence = 0;
    ~Slot() { if (accounted_bytes) accounted_bytes->fetch_sub(sizeof(Slot)); }
  };
  struct Statistics {
    size_t unique_owners = 0, draws = 0, metadata_bytes = 0;
    uint64_t owner_reuses = 0, late_object_reuses = 0;
    size_t late_objects = 0, released_preparation_slots = 0;
  };

  static std::shared_ptr<SceneRetirement> Create(
      const std::shared_ptr<gta4_native::scene::Budget>&, id<MTLCommandBuffer>);
  ~SceneRetirement();
  bool Matches(id<MTLCommandBuffer>, const std::shared_ptr<gta4_native::scene::Budget>&) const noexcept;
  bool CanPrepare(const SceneDrawRecord&) const noexcept;
  bool StorePrepared(const SceneDrawRecord&, const PreparedSceneDraw&) noexcept;
  Statistics statistics() const noexcept;

  // Staging is transactional. No table growth, quota acquisition or allocation
  // occurs in Commit; a failed graph admission simply destroys this staging.
  class Admission {
   public:
    explicit Admission(std::shared_ptr<SceneRetirement>);
    ~Admission();
    Admission(const Admission&) = delete;
    Admission& operator=(const Admission&) = delete;
    bool Prepare(const SceneDrawRecord&);
    void Commit(SceneDrawRecord&) noexcept;
   private:
    bool Reuse(const void*, PinKind);
    bool AddObject(__unsafe_unretained id);
    template<class T> bool AddOwner(const std::shared_ptr<const T>&, PinKind);
    std::shared_ptr<SceneRetirement> owner_;
    // Fixed bound derived from every resource field of SceneItem and the
    // already validated native input table. Scratch never allocates a hash set.
    static constexpr size_t kMaximumPins = 323;
    // Steady-state hits allocate no scratch and do not initialize hundreds of
    // unused shared/Objective-C owners on the producer stack.
    std::vector<Pin> pins_;
    size_t count_ = 0;
    uint64_t reuses_ = 0;
    std::unique_ptr<Slot> slot_;
    Table replacement_;
    const SceneDrawRecord* target_ = nullptr;
    bool prepared_ = false, exclusive_ = false;
  };
 private:
  explicit SceneRetirement(std::shared_ptr<const gta4_native::scene::Budget::Lease>, id<MTLCommandBuffer>);
  static size_t Hash(const void*, PinKind) noexcept;
  bool Contains(const void*, PinKind) const noexcept;
  static void Insert(Table&, Pin) noexcept;
  std::shared_ptr<const gta4_native::scene::Budget::Lease> charge_;
  __weak id<MTLCommandBuffer> commands_ = nil;
  Table table_;
  std::unique_ptr<Slot> slots_;
  std::shared_ptr<std::atomic<size_t>> slot_bytes_;
  // Chained cells live inside pre-admitted slots. Resolving a new program or
  // upload buffer never allocates/grows a completion index at consumption.
  std::array<Slot::Object*, 1024> late_objects_{};
  Statistics statistics_;
  bool admission_open_ = false;
  // Admission runs on the scene recording thread while published owned batches
  // of the same submission are prepared on the frame encoder thread.
  mutable std::mutex mutex_;
};
}  // namespace rex::graphics::gta4_metal
