#pragma once

#include <rex/graphics/gta4_native/gpu_pass_origin.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace rex::graphics::gta4_native::scene {

// An ordered metadata event, not a guest draw or a frame-completion marker.
// Its producer is the verified deferred executor after terminal completion.
inline constexpr uint32_t kPublicationAbi = 0x53434538;
inline constexpr uint32_t kPublicationVersion = 1;
enum class PublicationKind : uint32_t { kTaskCompleted = 1 };
inline constexpr uint32_t kProducerClosed = 1;
inline constexpr uint32_t kTerminalExecuted = 2;
inline constexpr uint32_t kNestedScopesClosed = 4;
inline constexpr uint32_t kTaskClosure = 7;

struct TaskCompleted {
  uint32_t magic = kPublicationAbi, version = kPublicationVersion;
  PublicationKind kind = PublicationKind::kTaskCompleted;
  uint32_t closure = 0;
  uint64_t producer_generation = 0, arena_generation = 0, command_execution = 0;
  uint64_t origin_scope = 0, executed_commands = 0;
  uint32_t terminal_serial = 0, retail_phase = UINT32_MAX, ordinal = 0, reserved = 0;
  bool operator==(const TaskCompleted&) const = default;
};
static_assert(std::is_trivially_copyable_v<TaskCompleted> && sizeof(TaskCompleted) == 72);

inline bool ValidTaskCompleted(const TaskCompleted& event, const GpuPassOrigin& origin) {
  return event.magic == kPublicationAbi && event.version == kPublicationVersion &&
      event.kind == PublicationKind::kTaskCompleted && event.closure == kTaskClosure && !event.reserved &&
      event.producer_generation && event.arena_generation && event.command_execution &&
      event.origin_scope && event.executed_commands && event.executed_commands <= 64000 &&
      event.terminal_serial <= 0x3FFF && event.retail_phase != UINT32_MAX &&
      origin.attributed() && origin.arena && origin.scope == event.origin_scope &&
      origin.retail_phase == event.retail_phase && origin.ordinal == event.ordinal;
}
inline bool UnpackTaskCompleted(const void* bytes, size_t size, uint32_t abi,
                                const GpuPassOrigin& origin, TaskCompleted& event) {
  if (!bytes || abi != kPublicationAbi || size != sizeof(TaskCompleted)) return false;
  TaskCompleted candidate;
  std::memcpy(&candidate, bytes, sizeof(candidate));
  if (!ValidTaskCompleted(candidate, origin)) return false;
  event = candidate;
  return true;
}

// Task closure does not establish that every draw in the task was migrated.
// Consumers retain their admitted/unsupported occurrence counts separately.
}  // namespace rex::graphics::gta4_native::scene
