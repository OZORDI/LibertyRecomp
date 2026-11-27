#include "gta4_scene_identity.h"
#include <rex/graphics/gta4_native/scene_command_requirements.h>
#include <rex/graphics/gta4_native/scene_context.h>
#include <rex/graphics/gta4_native/scene_publication.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <thread>
#include <vector>

namespace identity = gta4::scene_identity;
namespace scene = rex::graphics::gta4_native::scene;
namespace {
void Require(bool value, const char* condition, int line) {
  if (!value) {
    std::fprintf(stderr, "scene identity failure at %d: %s\n", line, condition);
    std::abort();
  }
}
#define CHECK(value) Require(bool(value), #value, __LINE__)

// Generated DC layout, independently calculated with Python. The allocation
// addresses, packed headers, and end cursors are deliberately separate inputs.
constexpr uint32_t kPage = 0x10000000, kEntityDc = 0x10000010, kEndDc = 0x10000050;
constexpr uint32_t kListHeader = 0x00040080, kEntityHeader = 0x00080200, kEndHeader = 0x000C0080;
constexpr uint32_t kTaskAddress = 0x30000000, kArena = 0x82B38B58;
constexpr uint32_t kEntityVtable = 0x82001070;

struct Fixture {
  identity::Registry registry;
  identity::Task task{kTaskAddress, kPage, 0, 0, 31, 7, 1};
  identity::Owner owner;
  identity::Producer producer;
  Fixture(identity::Limits limits = {}) : registry(limits) {
    owner = registry.Construct(0x4000);
    producer = {owner, {5, 2, 4, 8, 0}, 0x823B63A0, 4, 0, 255, registry.Occurrence()};
  }
  void Begin() {
    CHECK(registry.Allocate(kPage, kPage, 16));
    CHECK(registry.BeginTask(task));
    CHECK(registry.Finalize(kPage, 0x82001038, kListHeader, task.address, {}));
    CHECK(registry.Allocate(kPage, kEntityDc, 64));
    CHECK(registry.Finalize(kEntityDc, kEntityVtable, kEntityHeader, task.address, producer));
  }
  void Close() {
    CHECK(registry.Allocate(kPage, kEndDc, 16));
    task.terminal = 3;
    CHECK(registry.CloseTask(task));
    // The retail closing constructor clears TLS+20 before this finalization.
    CHECK(registry.Finalize(kEndDc, 0x82001054, kEndHeader, task.address, {}));
    task.state = 3;
  }
  identity::Ticket Enter() { const auto ticket = registry.Enter(task, kArena); CHECK(ticket); return ticket; }
};

void LifetimeAndSelection() {
  Fixture f;
  CHECK(f.owner);
  CHECK(!f.registry.FindOwner(0xDEAD));
  CHECK(identity::Registry::Size(kEntityHeader) == 64);
  CHECK(identity::Registry::Serial(kEntityHeader) == 2);
  f.Begin();
  // A producer returning is not a publication boundary; the task is still open.
  f.task.state = 3;
  CHECK(!f.registry.Enter(f.task, kArena));
  f.task.state = 1;
  f.Close();
  const auto ticket = f.Enter();
  const auto first = f.registry.Resolve(ticket, 80);
  CHECK(first);
  CHECK(first.producer == f.producer);
  CHECK(first.producer.owner == f.owner);
  CHECK(first.command == kEntityDc);
  CHECK(first.vtable == kEntityVtable);
  CHECK(first.serial == 2);
  CHECK(first.phase == 31);
  CHECK(first.command_generation != first.producer.owner.generation);
  CHECK(first.command_generation != first.task_generation);
  CHECK(!f.registry.Resolve(ticket, 64));
  // Destroy/reuse the entity while its deferred value remains in flight. The
  // old DC's copied identity remains old; a new owner gets a distinct lifetime.
  f.registry.Destroy(f.owner.address);
  const auto replacement = f.registry.Construct(f.owner.address);
  CHECK(replacement && replacement != f.owner);
  CHECK(f.registry.Resolve(ticket, 80).producer.owner == first.producer.owner);
  const auto completion = f.registry.Leave(ticket, true, 96);
  CHECK(completion && completion->commands == 3);
  CHECK(completion->task_generation == first.task_generation);
  CHECK(!f.registry.Resolve(ticket, 80));
  f.registry.ResetPage(kPage);
  CHECK(first.producer.owner == f.owner);
  CHECK(f.registry.PopCompletion() == completion);
  CHECK(!f.registry.PopCompletion());
}

void AddressReuseAndUnknownProducers() {
  Fixture f;
  f.Begin(); f.Close();
  const auto ticket = f.Enter();
  const auto old = f.registry.Resolve(ticket, 80);
  CHECK(old && old.producer.owner);
  // Any allocation at this address invalidates the old owner, even when it is
  // produced by an unsupported family with byte-identical eventual headers.
  CHECK(f.registry.Allocate(kPage, kEntityDc, 64));
  CHECK(!f.registry.Resolve(ticket, 80));
  CHECK(!f.registry.Leave(ticket, true, 96));
  CHECK(!f.registry.PopCompletion());
  CHECK(old.producer.owner == f.owner);

  f.registry.ResetPage(kPage);
  f.task.state = 1; f.task.terminal = 0;
  f.producer.owner = {0x4000, 0};
  f.Begin(); f.Close();
  const auto next = f.Enter();
  const auto unknown = f.registry.Resolve(next, 80);
  CHECK(unknown);
  CHECK(!unknown.producer.owner);
  CHECK(unknown.command_generation != old.command_generation);
  CHECK(unknown.page_epoch != old.page_epoch);
  CHECK(unknown.task_generation != old.task_generation);
  CHECK(f.registry.Leave(next, true, 96));
}

void NestedConsumersAndTerminalRules() {
  Fixture f;
  f.Begin(); f.Close();
  const auto outer = f.Enter(), inner = f.Enter();
  CHECK(outer.execution != inner.execution);
  CHECK(f.registry.Resolve(outer, 80).command_generation ==
        f.registry.Resolve(inner, 80).command_generation);
  CHECK(!f.registry.Leave(inner, true, 96));
  CHECK(!f.registry.PopCompletion());
  const auto complete = f.registry.Leave(outer, true, 96);
  CHECK(complete);
  CHECK(f.registry.statistics().tasks_completed == 1);
  // Repeated completion cannot accidentally publish an occurrence twice.
  CHECK(!f.registry.Leave(outer, true, 96));

  Fixture incomplete;
  incomplete.Begin(); incomplete.Close();
  const auto ticket = incomplete.Enter();
  CHECK(!incomplete.registry.Leave(ticket, true, 80));
  CHECK(!incomplete.registry.PopCompletion());

  Fixture overflow;
  overflow.Begin(); overflow.Close();
  CHECK(!overflow.registry.Leave(overflow.Enter(), false, 96));
  CHECK(!overflow.registry.PopCompletion());

  Fixture gap;
  // Leave the ordinary DC allocation unfinalized. Its caller can still use the
  // compatibility path, but there is no full observed span to publish/seal.
  CHECK(gap.registry.Allocate(kPage, kPage, 16));
  CHECK(gap.registry.BeginTask(gap.task));
  CHECK(gap.registry.Finalize(kPage, 0x82001038, kListHeader, gap.task.address, {}));
  CHECK(gap.registry.Allocate(kPage, kEntityDc, 64));
  gap.Close();
  CHECK(!gap.registry.Leave(gap.Enter(), true, 96));
  CHECK(!gap.registry.PopCompletion());
}

void TaskRingAndPageReuse() {
  Fixture f;
  f.Begin(); f.Close();
  const auto old = f.Enter();
  const auto resolved = f.registry.Resolve(old, 80);
  CHECK(resolved);
  f.task.state = 1; f.task.terminal = 0;
  CHECK(f.registry.BeginTask(f.task));
  CHECK(!f.registry.Resolve(old, 80));
  CHECK(!f.registry.Leave(old, true, 96));

  Fixture second;
  second.Begin(); second.Close();
  const auto old_ticket = second.Enter();
  second.registry.ResetPage(kPage);
  CHECK(!second.registry.Resolve(old_ticket, 80));
  CHECK(!second.registry.Leave(old_ticket, true, 96));
  CHECK(!second.registry.PopCompletion());
  CHECK(second.registry.statistics().commands == 0);

  Fixture invalid_task;
  invalid_task.Begin(); invalid_task.Close();
  const auto invalid_task_ticket = invalid_task.Enter();
  invalid_task.task.page = 0;
  CHECK(!invalid_task.registry.BeginTask(invalid_task.task));
  CHECK(!invalid_task.registry.Resolve(invalid_task_ticket, 80));

  Fixture invalid_allocation;
  invalid_allocation.Begin(); invalid_allocation.Close();
  const auto invalid_allocation_ticket = invalid_allocation.Enter();
  CHECK(!invalid_allocation.registry.Allocate(kPage, kEntityDc, UINT32_MAX));
  CHECK(!invalid_allocation.registry.Resolve(invalid_allocation_ticket, 80));
  CHECK(!invalid_allocation.registry.Leave(invalid_allocation_ticket, true, 96));
}

void ScopeRestorationAndOwnerRanges() {
  identity::Registry registry;
  const auto first = registry.Construct(0x4000), second = registry.Construct(0x4040);
  CHECK(first && second);
  CHECK(!identity::producer.owner);
  {
    identity::SelectionScope select({4, 1, 8, 16, 1});
    identity::ProducerScope a(first.address, 0x8237C768, 8, 2, 127, registry);
    const auto original = identity::producer;
    {
      identity::ProducerScope base(first.address, 0x8244BDE0, 8, 2, 127, registry);
      CHECK(identity::producer == original);
      identity::ProducerScope other(second.address, 0x823B63A0, 8, 2, 127, registry);
      CHECK(identity::producer.owner == second);
      CHECK(identity::producer.occurrence != original.occurrence);
    }
    CHECK(identity::producer == original);
    CHECK(identity::producer.selection == identity::selection);
  }
  CHECK(!identity::producer.owner);
  CHECK(identity::selection.scene == UINT32_MAX);
  registry.DestroyRange(0x4000, 128);
  CHECK(!registry.FindOwner(first.address));
  CHECK(!registry.FindOwner(second.address));
  CHECK(registry.Construct(first.address).generation != first.generation);
}

void BoundedAdmissionAndRetainedCompletions() {
  identity::Limits limits;
  limits.owners = 1; limits.commands = 1; limits.tasks = 1; limits.pages = 1;
  identity::Registry registry(limits);
  const auto first = registry.Construct(0x4000);
  CHECK(first);
  CHECK(!registry.Construct(0x4040));
  registry.Destroy(first.address);
  CHECK(registry.Construct(0x4040));
  CHECK(registry.Allocate(kPage, kPage, 16));
  CHECK(!registry.Allocate(kPage, kEntityDc, 64));
  CHECK(registry.Allocate(kPage, kPage, 16));
  CHECK(!registry.ResetPage(0x20000000));
  auto stats = registry.statistics();
  CHECK(stats.owners == 1 && stats.commands == 1 && stats.pages == 1);

  identity::Limits history_limits;
  history_limits.completions = 1;
  Fixture history(history_limits);
  history.Begin(); history.Close();
  const auto first_complete = history.registry.Leave(history.Enter(), true, 96);
  CHECK(first_complete);
  history.registry.ResetPage(kPage);
  history.task.state = 1; history.task.terminal = 0;
  history.Begin(); history.Close();
  const auto second_complete = history.registry.Leave(history.Enter(), true, 96);
  CHECK(second_complete && *first_complete != *second_complete);
  CHECK(history.registry.PopCompletion() == second_complete);
  CHECK(history.registry.statistics().completions_evicted == 1);
}

void EnvelopeIdentityValidation() {
  std::array<uint8_t, sizeof(scene::Envelope) + sizeof(uint32_t)> storage{};
  const uint32_t draw = 42;
  scene::Context context{};
  context.owner = 0x4000; context.owner_identity = 11; context.owner_generation = 11;
  context.producer_generation = 12; context.command_generation = 13;
  context.arena_generation = 14; context.command_execution = 15;
  context.command = kEntityDc; context.producer_occurrence = 16; context.identity_valid = 1;
  const auto size = scene::Pack(storage, &draw, sizeof(draw), 123, context);
  CHECK(size);
  const void* command = storage.data(); size_t remaining = size; uint32_t abi = scene::kEnvelopeAbi;
  scene::Context copy;
  CHECK(scene::Unpack(command, remaining, abi, copy));
  CHECK(copy == context);
  CHECK(abi == 123 && remaining == sizeof(draw));
  auto corrupt = context; corrupt.command_generation = 0;
  const auto invalid_size = scene::Pack(storage, &draw, sizeof(draw), 123, corrupt);
  command = storage.data(); remaining = invalid_size; abi = scene::kEnvelopeAbi;
  CHECK(!scene::Unpack(command, remaining, abi, copy));
  // Missing durable identity is valid observational metadata, never history.
  corrupt.identity_valid = 0;
  remaining = scene::Pack(storage, &draw, sizeof(draw), 123, corrupt);
  command = storage.data(); abi = scene::kEnvelopeAbi;
  CHECK(scene::Unpack(command, remaining, abi, copy));
}

void CompletionTransportValidation() {
  Fixture f;
  f.Begin(); f.Close();
  const auto completed = f.registry.Leave(f.Enter(), true, 96);
  CHECK(completed);
  rex::graphics::gta4_native::GpuPassOrigin origin;
  origin.scope = 91; origin.retail_phase = completed->phase;
  origin.source = rex::graphics::gta4_native::GpuPassOriginSource::kVerifiedBoth;
  origin.arena = kArena; origin.ordinal = completed->ordinal;
  scene::TaskCompleted event;
  event.closure = scene::kTaskClosure;
  event.producer_generation = completed->task_generation;
  event.arena_generation = completed->page_epoch;
  event.command_execution = completed->execution;
  event.origin_scope = origin.scope; event.executed_commands = completed->commands;
  event.terminal_serial = completed->terminal; event.retail_phase = completed->phase;
  event.ordinal = completed->ordinal;
  CHECK(scene::ValidTaskCompleted(event, origin));
  std::array<uint8_t, 120> bytes{};
  const auto size = rex::graphics::gta4_native::PackGpuPassEnvelope(
      bytes, &event, sizeof(event), scene::kPublicationAbi, origin);
  CHECK(size == bytes.size());
  // The transport owns the evidence bytes independently of later arena reuse.
  f.registry.ResetPage(kPage);
  const void* payload = bytes.data(); size_t remaining = size;
  uint32_t abi = rex::graphics::gta4_native::kGpuPassEnvelopeAbi;
  rex::graphics::gta4_native::GpuPassOrigin decoded_origin;
  CHECK(rex::graphics::gta4_native::UnpackGpuPassEnvelope(payload, remaining, abi, decoded_origin));
  scene::TaskCompleted decoded;
  CHECK(scene::UnpackTaskCompleted(payload, remaining, abi, decoded_origin, decoded));
  CHECK(decoded == event);
  for (auto invalid : {0u, scene::kProducerClosed, scene::kTerminalExecuted, scene::kNestedScopesClosed}) {
    auto corrupt = event; corrupt.closure = invalid;
    CHECK(!scene::UnpackTaskCompleted(&corrupt, sizeof(corrupt), scene::kPublicationAbi, origin, decoded));
    CHECK(decoded == event);
  }
  auto changed_origin = origin; changed_origin.scope = 92;
  CHECK(!scene::ValidTaskCompleted(event, changed_origin));
  changed_origin = origin; changed_origin.retail_phase = 23;
  CHECK(!scene::ValidTaskCompleted(event, changed_origin));
  changed_origin = origin; changed_origin.ordinal = 0;
  CHECK(!scene::ValidTaskCompleted(event, changed_origin));
  changed_origin = origin;
  changed_origin.source = rex::graphics::gta4_native::GpuPassOriginSource::kMismatch;
  CHECK(!scene::ValidTaskCompleted(event, changed_origin));
  auto corrupt = event; corrupt.executed_commands = 64001;
  CHECK(!scene::ValidTaskCompleted(corrupt, origin));
  corrupt = event; corrupt.terminal_serial = 0x4000;
  CHECK(!scene::ValidTaskCompleted(corrupt, origin));
  corrupt = event; corrupt.reserved = 1;
  CHECK(!scene::ValidTaskCompleted(corrupt, origin));
  CHECK(!scene::UnpackTaskCompleted(&event, 71, scene::kPublicationAbi, origin, decoded));
  CHECK(!scene::UnpackTaskCompleted(&event, sizeof(event), 0, origin, decoded));
  CHECK(!scene::UnpackTaskCompleted(nullptr, sizeof(event), scene::kPublicationAbi, origin, decoded));
}

void SubmissionContextRequirements() {
  using namespace rex::graphics::gta4_native;
  for (uint32_t type=0;type<=uint32_t(CommandType::kQueryTemporalUpscaler);++type) {
    const auto command_type=CommandType(type);
    CommandHeader header{sizeof(CommandHeader),command_type};
    const bool draw=command_type==CommandType::kDrawPrimitive ||
        command_type==CommandType::kDrawPrimitiveUp || command_type==CommandType::kDrawIndexedPrimitive;
    CHECK(scene::RequiresDrawContext(kTitleCommandAbi,&header,sizeof(header))==draw);
    // Unknown diagnostic transport retains the complete validated capture.
    CHECK(scene::RequiresDrawContext(0,&header,sizeof(header)));
  }
  CommandHeader update{sizeof(CommandHeader),CommandType::kSetTexture};
  CHECK(!scene::RequiresDrawContext(kTitleCommandAbi,&update,sizeof(update)));
  CHECK(scene::RequiresDrawContext(kTitleCommandAbi,nullptr,sizeof(update)));
  CHECK(scene::RequiresDrawContext(kTitleCommandAbi,&update,0));
  update.size=0;
  CHECK(scene::RequiresDrawContext(kTitleCommandAbi,&update,sizeof(update)));
  update={sizeof(CommandHeader),CommandType(UINT32_MAX)};
  CHECK(scene::RequiresDrawContext(kTitleCommandAbi,&update,sizeof(update)));
  std::puts("scene_submission_context=passed draw_evidence=true state_rescans=false unknown_transport_preserved=true");
}

void ConcurrentLifetimes() {
  identity::Registry registry;
  std::array<std::vector<uint64_t>, 8> generations;
  std::array<std::thread, 8> workers;
  for (size_t thread = 0; thread < workers.size(); ++thread) {
    workers[thread] = std::thread([&, thread] {
      for (uint32_t slot = 0; slot < 32; ++slot) {
        const uint32_t address = 0x50000000 + uint32_t(thread) * 4096 + slot * 16;
        const auto owner = registry.Construct(address);
        CHECK(owner);
        generations[thread].push_back(owner.generation);
        registry.Destroy(address);
        const auto replacement = registry.Construct(address);
        CHECK(replacement && replacement != owner);
        generations[thread].push_back(replacement.generation);
        registry.Destroy(address);
      }
    });
  }
  for (auto& worker : workers) worker.join();
  std::set<uint64_t> distinct;
  for (const auto& sequence : generations)
    for (const auto generation : sequence) CHECK(distinct.insert(generation).second);
  CHECK(registry.statistics().owners == 0);
}
}  // namespace

int main() {
  LifetimeAndSelection();
  AddressReuseAndUnknownProducers();
  NestedConsumersAndTerminalRules();
  TaskRingAndPageReuse();
  ScopeRestorationAndOwnerRanges();
  BoundedAdmissionAndRetainedCompletions();
  EnvelopeIdentityValidation();
  CompletionTransportValidation();
  SubmissionContextRequirements();
  ConcurrentLifetimes();
  std::puts("scene identity tests passed");
}
