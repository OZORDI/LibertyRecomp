#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <span>
#include <type_traits>
#include <rex/graphics/gta4_native/scene_resource_stamps.h>

namespace rex::graphics::gta4_native::scene {
// Resolved from the active graphics-system capability. Scene ownership has no
// runtime disable or compatibility-renderer switch.
bool UsesSceneBackend() noexcept;

// An execution occurrence is distinct from the stored DC and its entity's
// lifetime. Cached lists inherit the occurrence that actually invokes them.
struct DeferredCommand {
  uint64_t occurrence = 0;
  uint32_t arena = 0, page = 0, command = 0, header = 0, vtable = 0, method = 0;
};
inline thread_local DeferredCommand executing_command{};
class DeferredCommandScope {
 public:
  DeferredCommandScope(uint32_t arena, uint32_t page, uint32_t command,
                       uint32_t header, uint32_t vtable, uint32_t method)
      : previous_(executing_command) {
    static std::atomic<uint64_t> next{1};
    executing_command = {next.fetch_add(1, std::memory_order_relaxed), arena, page,
                         command, header, vtable, method};
  }
  ~DeferredCommandScope() { executing_command = previous_; }
  DeferredCommandScope(const DeferredCommandScope&) = delete;
  DeferredCommandScope& operator=(const DeferredCommandScope&) = delete;
 private:
  DeferredCommand previous_;
};

enum class GeometryKind : uint32_t { kUnknown, kRigid, kPosed };
// Addresses below are diagnostic provenance, never dereferenced by a packet
// consumer and never used as persistent instance/allocation/history identities.
struct InstanceContext {
  uint64_t instance_occurrence = 0, submitted_sequence = 0;
  // owner_identity identifies one observed CEntity lifetime, not a whole mesh
  // occurrence or an automatically valid temporal-history key. A fragment,
  // attached model, or conflicting repeated submission still needs its own key.
  uint64_t owner_identity = 0, owner_generation = 0, producer_generation = 0;
  uint64_t command_generation = 0, arena_generation = 0, command_execution = 0;
  uint64_t producer_occurrence = 0;
  uint32_t owner = 0, command = 0, command_serial = 0, identity_valid = 0;
  uint32_t producer_function = 0, scene_id = UINT32_MAX, visibility_bucket = UINT32_MAX;
  uint32_t render_category = UINT32_MAX, pass_mask = 0, filter = 0;
  uint32_t producer_category = 0, producer_mode = 0, producer_fade = 0;
  uint64_t pose_version = 0;
  uint32_t pose_geometry = 0, pose_register_first = 0, pose_register_count = 0, pose_valid = 0;
  uint32_t device = 0, drawable = 0, model = 0, geometry = 0;
  uint32_t material_owner = 0, material = 0, column = 0, explicit_technique = 0;
  uint32_t technique = 0, pass = 0, pass_mode = 0, bucket = 0, lod = 0;
  uint32_t view = 0, matrix_source = 0;
  GeometryKind kind = GeometryKind::kUnknown;
  uint32_t world_valid = 0, camera_valid = 0, cached_replay = 0;
  uint32_t command_list = 0, replay_ordinal = 0;
  std::array<float, 16> world{}, projection{}, inverse_view{};
  bool operator==(const InstanceContext&) const = default;
};
struct Context : InstanceContext {
  BoundAllocations allocations{};
  bool operator==(const Context&) const = default;
};
static_assert(std::is_trivially_copyable_v<Context>);
inline thread_local Context current{};

// Save/restore nested execution context. In particular, a posed route that
// calls the rigid geometry leaf must not turn into an ordinary rigid instance.
class Scope {
 public:
  explicit Scope(const Context& next) : previous_(current) { current = next; }
  ~Scope() { current = previous_; }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;
 private:
  Context previous_;
};

inline constexpr uint32_t kEnvelopeAbi = 0x53434E31;
struct Envelope {
  uint32_t magic = kEnvelopeAbi, version = 3, inner_abi = 0, payload_size = 0;
  Context context{};
};
inline size_t Pack(std::span<uint8_t> storage, const void* command, size_t size,
                   uint32_t abi, const Context& context) {
  if (!command || !size || size > UINT32_MAX || abi == kEnvelopeAbi ||
      storage.size() < sizeof(Envelope) || size > storage.size() - sizeof(Envelope)) return 0;
  const Envelope header{kEnvelopeAbi, 3, abi, uint32_t(size), context};
  std::memcpy(storage.data(), &header, sizeof(header));
  std::memcpy(storage.data() + sizeof(header), command, size);
  return sizeof(header) + size;
}
inline bool Unpack(const void*& command, size_t& size, uint32_t& abi, Context& context) {
  if (!command || size < sizeof(Envelope)) return false;
  Envelope header;
  std::memcpy(&header, command, sizeof(header));
  if (header.magic != kEnvelopeAbi || header.version != 3 || !header.payload_size ||
      header.payload_size != size - sizeof(header) || header.inner_abi == kEnvelopeAbi ||
      uint32_t(header.context.kind) > uint32_t(GeometryKind::kPosed) ||
      header.context.world_valid > 1 || header.context.camera_valid > 1 ||
      header.context.cached_replay > 1 || header.context.identity_valid > 1 ||
      header.context.pose_valid > 1 || !header.context.allocations.Valid()) return false;
  const auto& c = header.context;
  if (c.identity_valid && (!c.owner || !c.owner_identity || !c.owner_generation ||
      !c.producer_generation || !c.command_generation || !c.arena_generation ||
      !c.command_execution || !c.command || !c.producer_occurrence)) return false;
  if (c.pose_valid && (!c.pose_version || !c.pose_geometry || c.pose_register_first != 64 ||
      !c.pose_register_count || c.pose_register_count > 192 || c.pose_register_count % 3)) return false;
  abi = header.inner_abi;
  context = header.context;
  command = static_cast<const uint8_t*>(command) + sizeof(header);
  size = header.payload_size;
  return true;
}
}  // namespace rex::graphics::gta4_native::scene
