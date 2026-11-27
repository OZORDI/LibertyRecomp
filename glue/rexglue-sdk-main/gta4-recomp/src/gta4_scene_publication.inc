// Included at global scope after gta4_scene_identity.inc. This bypasses cached
// title-command capture: completion belongs to actual execution, never to a
// cached list's construction. The submitting renderer's normal lock orders it
// after this execution's preceding submissions, while other tasks stay distinct.
namespace gta4::scene_identity {
std::atomic<uint64_t> completion_events{0}, completion_event_failures{0};
bool PublishCompletedTask(const Completion& completion) {
  namespace scene = rex::graphics::gta4_native::scene;
  using namespace rex::graphics::gta4_native;
  if (!scene::UsesSceneBackend()) return false;
  const auto& origin = gta4::gpu_pass::current;
  scene::TaskCompleted event;
  event.closure = scene::kTaskClosure;
  event.producer_generation = completion.task_generation;
  event.arena_generation = completion.page_epoch;
  event.command_execution = completion.execution;
  event.origin_scope = origin.scope;
  event.executed_commands = completion.commands;
  event.terminal_serial = completion.terminal;
  event.retail_phase = completion.phase;
  event.ordinal = completion.ordinal;
  bool accepted = false;
  if (scene::ValidTaskCompleted(event, origin)) {
    if (auto* graphics = GetNativeGraphicsSystem()) {
      std::array<uint8_t, sizeof(GpuPassEnvelopeHeader) + sizeof(scene::TaskCompleted)> storage{};
      const size_t size = PackGpuPassEnvelope(storage, &event, sizeof(event), scene::kPublicationAbi, origin);
      accepted = size && graphics->SubmitTitleCommand(kTitleId, kGpuPassEnvelopeAbi, storage.data(), size);
    }
  }
  if (accepted) completion_events.fetch_add(1, std::memory_order_relaxed);
  else {
    const uint64_t failure = completion_event_failures.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ShouldLogNativeHookCall(failure))
      REXLOG_WARN("gta4-scene: completion metadata rejected task={} execution={} phase={} terminal={} failures={}",
                  event.producer_generation, event.command_execution, event.retail_phase,
                  event.terminal_serial, failure);
  }
  return accepted;
}
}  // namespace gta4::scene_identity
