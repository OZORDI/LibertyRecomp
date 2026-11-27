// Included at global scope in gta4_native_hooks.cpp. Keep title calculations,
// reference counts, queue publication, and return registers exactly as before.
#include "gta4_scene_identity.h"

namespace gta4::scene_identity {
namespace {
constexpr uint32_t kArena = 0x82B38B58;
bool Enabled() { return rex::graphics::gta4_native::scene::UsesSceneBackend(); }
std::optional<uint32_t> Read(uint8_t* base, uint32_t address) {
  if (!scene_host::Readable(base, address, sizeof(uint32_t))) return {};
  return LoadU32(base, address);
}
std::optional<uint32_t> Field(uint8_t* base, uint32_t address, uint32_t offset) {
  if (!address || uint64_t(address) + offset > UINT32_MAX) return {};
  return Read(base, address + offset);
}
uint32_t Page(uint8_t* base, uint32_t arena, uint32_t selector_offset) {
  const auto selector = Field(base, arena, selector_offset);
  if (!selector || *selector >= 2) return 0;
  return Field(base, arena, *selector * sizeof(uint32_t)).value_or(0);
}
uint32_t TaskAddress(uint8_t* base, uint32_t r13, uint32_t offset) {
  const auto tls = Read(base, r13);
  return tls ? Field(base, *tls, offset).value_or(0) : 0;
}
std::optional<Task> ReadTask(uint8_t* base, uint32_t address, uint32_t page) {
  // Producer and consumer copy seven words in generated sub_821BA7E0.
  if (!page || !scene_host::Readable(base, address, 28)) return {};
  return Task{address, page, LoadU32(base, address), LoadU32(base, address + 4),
              LoadU32(base, address + 8), LoadU32(base, address + 16),
              LoadU32(base, address + 12)};
}
}  // namespace

void ObserveAllocation(uint8_t* base, uint32_t address, uint32_t requested_size,
                       bool wrapped) {
  if (!Enabled()) return;
  registry.Allocate(Page(base, kArena, 20), address, requested_size, wrapped);
}

void Finalize(uint8_t* base, uint32_t command, uint32_t r13) {
  if (!Enabled() || !scene_host::Readable(base, command, 8)) return;
  const uint32_t task = TaskAddress(base, r13, 20);
  registry.Finalize(command, LoadU32(base, command), LoadU32(base, command + 4),
                    task ? task : closing_task, producer);
  // CEndDrawListDC closes the task during construction, before sub_82146790.
  // Its finalization consumes the one saved task address on this producer.
  if (!task) closing_task = 0;
}

Resolved Current(uint8_t* base) {
  if (!Enabled() || !executing) return {};
  const auto& dispatch = rex::graphics::gta4_native::scene::executing_command;
  if (dispatch.occurrence) {
    const auto& pass = gta4::gpu_pass::current;
    if (dispatch.page != executing.page || dispatch.arena != executing.arena ||
        !pass.attributed() || pass.arena != dispatch.arena) return {};
    const auto result = registry.ResolveCommand(executing, dispatch.command, dispatch.header, dispatch.vtable);
    if (result && pass.ordinal == result.ordinal && pass.retail_phase == result.phase) return result;
    return {};
  }
  if (Page(base, executing.arena, 16) != executing.page) return {};
  const auto cursor = Field(base, executing.arena, 24);
  if (!cursor) return {};
  auto result = registry.Resolve(executing, *cursor);
  if (!result) return {};
  const auto vtable = Read(base, result.command);
  const auto header = Field(base, result.command, 4);
  const auto& origin = gta4::gpu_pass::current;
  if (!vtable || *vtable != result.vtable || !header || *header != result.header || !origin.attributed() ||
      origin.arena != executing.arena || origin.ordinal != result.ordinal ||
      origin.retail_phase != result.phase) return {};
  return result;
}

ExecutedListScope::ExecutedListScope(uint8_t* base, uint32_t arena, uint32_t start,
                                     uint32_t terminal, uint32_t ordinal, uint32_t r13)
    : base_(base), enabled_(Enabled()) {
  if (!enabled_) return;
  previous_ = executing;
  executing = {};
  const auto task = ReadTask(base, TaskAddress(base, r13, 16), Page(base, arena, 16));
  if (task && task->start == start && task->terminal == terminal && task->ordinal == ordinal)
    ticket_ = registry.Enter(*task, arena);
  executing = ticket_;
}
std::optional<Completion> ExecutedListScope::Complete(bool terminal_reached) {
  if (!enabled_ || finished_) return {};
  finished_ = true;
  if (!ticket_) return {};
  const auto cursor = Field(base_, ticket_.arena, 24);
  if (Page(base_, ticket_.arena, 16) != ticket_.page) terminal_reached = false;
  return registry.Leave(ticket_, terminal_reached, cursor.value_or(0));
}
ExecutedListScope::~ExecutedListScope() {
  if (!enabled_) return;
  if (!finished_) Complete(false);
  executing = previous_;
}
}  // namespace gta4::scene_identity

// Exact CEntity base lifetime, verified in generated .21:57249 and .21:64215.
// Derived pool objects call this base constructor; a generation does not depend
// on a wrapping guest flag byte or on the lifetime of their backing pool block.
extern "C" void sub_823B33F8(PPCContext& ctx, uint8_t* base) {
  const uint32_t entity = ctx.r3.u32;
  __imp__sub_823B33F8(ctx, base);
  if (rex::graphics::gta4_native::scene::UsesSceneBackend())
    gta4::scene_identity::registry.Construct(entity);
}
extern "C" void sub_823B62E0(PPCContext& ctx, uint8_t* base) {
  if (rex::graphics::gta4_native::scene::UsesSceneBackend())
    gta4::scene_identity::registry.Destroy(ctx.r3.u32);
  __imp__sub_823B62E0(ctx, base);
}

// Raw retail vtables corroborate these virtual+136 functions independently:
// CEntity 82014974, CPhysical 8201CF44, CPed 8200F274, CObject 82011AFC,
// CVehicle 820135CC. Each generated entry preserves r3 as its entity owner.
#define GTA4_SCENE_PRODUCER_HOOK(address)                                      \
  extern "C" void sub_##address(PPCContext& ctx, uint8_t* base) {               \
    if (!rex::graphics::gta4_native::scene::UsesSceneBackend()) {                \
      __imp__sub_##address(ctx, base); return;                                \
    }                                                                        \
    gta4::scene_identity::ProducerScope scope(                               \
        ctx.r3.u32, 0x##address, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);          \
    __imp__sub_##address(ctx, base);                                           \
  }
GTA4_SCENE_PRODUCER_HOOK(823B63A0)
GTA4_SCENE_PRODUCER_HOOK(8244BDE0)
GTA4_SCENE_PRODUCER_HOOK(822F8DD8)
GTA4_SCENE_PRODUCER_HOOK(82324AB0)
GTA4_SCENE_PRODUCER_HOOK(8237C768)
#undef GTA4_SCENE_PRODUCER_HOOK

#include "gta4_scene_schedule.inc"
#include "gta4_scene_phases.inc"
#include "gta4_scene_visibility.inc"

extern "C" void sub_8235E030(PPCContext& ctx, uint8_t* base) {
  if (scene::UsesSceneBackend()) scene_phases::PrepareDrawScene(ctx, base);
  else __imp__sub_8235E030(ctx, base);
}

extern "C" void sub_821E0500(PPCContext& ctx, uint8_t* base) {
  if (rex::graphics::gta4_native::scene::UsesSceneBackend()) scene_visibility::Dispatch(ctx, base);
  else __imp__sub_821E0500(ctx, base);
}

extern "C" void sub_8244E688(PPCContext& ctx, uint8_t* base) {
  if (rex::graphics::gta4_native::scene::UsesSceneBackend()) scene_phases::Build<false>(ctx, base);
  else __imp__sub_8244E688(ctx, base);
}

extern "C" void sub_8222DFE0(PPCContext& ctx, uint8_t* base) {
  if (rex::graphics::gta4_native::scene::UsesSceneBackend()) scene_phases::Prepare(ctx, base);
  else __imp__sub_8222DFE0(ctx, base);
}
extern "C" void sub_8222E338(PPCContext& ctx, uint8_t* base) {
  if (rex::graphics::gta4_native::scene::UsesSceneBackend()) scene_phases::Emit(ctx, base);
  else __imp__sub_8222E338(ctx, base);
}

extern "C" void sub_821FC870(PPCContext& ctx, uint8_t* base) {
  if (rex::graphics::gta4_native::scene::UsesSceneBackend()) scene_schedule::Schedule(ctx, base);
  else __imp__sub_821FC870(ctx, base);
}

extern "C" void sub_821DC030(PPCContext& ctx, uint8_t* base) {
  if (!rex::graphics::gta4_native::scene::UsesSceneBackend()) {
    __imp__sub_821DC030(ctx, base); return;
  }
  const gta4::scene_identity::SelectionScope scope(
      {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32});
  scene_schedule::Bucket(ctx, base);
}

extern "C" void sub_821BA858(PPCContext& ctx, uint8_t* base) {
  __imp__sub_821BA858(ctx, base);
  if (!rex::graphics::gta4_native::scene::UsesSceneBackend()) return;
  using namespace gta4::scene_identity;
  closing_task = 0;
  const auto task = ReadTask(base, TaskAddress(base, ctx.r13.u32, 20), Page(base, kArena, 20));
  if (task) registry.BeginTask(*task);
}
extern "C" void sub_821BA750(PPCContext& ctx, uint8_t* base) {
  if (!rex::graphics::gta4_native::scene::UsesSceneBackend()) {
    __imp__sub_821BA750(ctx, base); return;
  }
  using namespace gta4::scene_identity;
  auto task = ReadTask(base, TaskAddress(base, ctx.r13.u32, 20), Page(base, kArena, 20));
  const uint32_t terminal = ctx.r4.u32;
  __imp__sub_821BA750(ctx, base);
  closing_task = 0;
  if (task) {
    task->terminal = terminal;
    if (registry.CloseTask(*task)) closing_task = task->address;
  }
}
extern "C" void sub_821BF990(PPCContext& ctx, uint8_t* base) {
  const uint32_t arena = ctx.r3.u32;
  __imp__sub_821BF990(ctx, base);
  if (rex::graphics::gta4_native::scene::UsesSceneBackend())
    gta4::scene_identity::registry.ResetPage(gta4::scene_identity::Page(base, arena, 20));
}
