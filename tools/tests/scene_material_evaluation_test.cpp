#include <rex/ppc/context.h>
#include <rex/graphics/gta4_native/scene_context.h>
#include "gta4_scene_identity.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace {
using Memory = std::map<uint32_t, uint8_t>;
Memory memory;
template <typename T> T Load(uint32_t address) {
  T result = 0;
  for (size_t index = 0; index < sizeof(T); ++index) {
    const auto it = memory.find(address + uint32_t(index));
    result = T((result << 8) | (it == memory.end() ? 0 : it->second));
  }
  return result;
}
template <typename T> void Store(uint32_t address, T value) {
  for (size_t index = 0; index < sizeof(T); ++index)
    memory[address + uint32_t(index)] = uint8_t(value >> ((sizeof(T) - index - 1) * 8));
}
uint32_t LoadU32(uint8_t*, uint32_t address) { return Load<uint32_t>(address); }
uint8_t LoadU8(uint8_t*, uint32_t address) { return Load<uint8_t>(address); }

struct Event {
  std::string name;
  std::vector<uint32_t> args;
  uint32_t stack = 0, return_address = 0;
  bool operator==(const Event&) const = default;
};
std::vector<Event> events;
gta4::scene_identity::Resolved origin;
int32_t selected_count = 1;
size_t pass_index = 0;
bool mutate_technique = false, mutate_resources = false, mutate_cleanup = false;
bool mutate_cleanup_pass = false, reject_read = false;
void Check(bool value, const char* what) {
  if (!value) { std::fprintf(stderr, "scene material failure: %s\n", what); std::abort(); }
}
void EventCall(const char* name, const PPCContext& ctx, std::initializer_list<uint32_t> args) {
  events.push_back({name, args, ctx.r1.u32, uint32_t(ctx.lr)});
}
void ReferenceRigid(PPCContext& ctx, uint8_t* base);
void ReferencePosed(PPCContext& ctx, uint8_t* base);
void __savegprlr_22(PPCContext& ctx, uint8_t* base);
void __restgprlr_22(PPCContext& ctx, uint8_t* base);
void __savegprlr_23(PPCContext& ctx, uint8_t* base);
void __restgprlr_23(PPCContext& ctx, uint8_t* base);
void sub_828C6568(PPCContext& ctx, uint8_t*) {
  EventCall("select", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32});
  Store<uint32_t>(0x831C3DE0, 0x5000);
  Store<uint8_t>(0x831C3DD9, ctx.r5.u8);
  ctx.r3.s64 = selected_count;
}
void sub_828C8F38(PPCContext& ctx, uint8_t*) {
  EventCall("apply", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32,
                          Load<uint32_t>(0x831C3DDC), Load<uint32_t>(0x831C3DE0)});
  // Model the visible binding result, consumed by both immediate geometry and
  // cached replay during this same application boundary.
  Store<uint32_t>(0x9000, ctx.r3.u32);
  Store<uint32_t>(0x9004, ctx.r4.u32);
  if (!pass_index && mutate_technique) {
    Store<uint32_t>(0x831C3DE0, 0x5500);
    Store<uint16_t>(0x550C, 1);
  }
  if (!pass_index && mutate_resources) Store<uint32_t>(0x4018, 0x4800);
  ctx.r3.u64 = 0xA000; ctx.r4.u64 = 0xA004; ctx.r5.u64 = 0xA005;
  ctx.r6.u64 = 0xA006; ctx.r7.u64 = 0xA007;
}
void Geometry(PPCContext& ctx, bool posed) {
  EventCall(posed ? "posed_geometry" : "rigid_geometry", ctx,
            {ctx.r3.u32, ctx.r4.u32, posed ? ctx.r5.u32 : 0,
             Load<uint32_t>(0x9000), Load<uint32_t>(0x9004)});
  if (mutate_cleanup) Store<uint8_t>(0x831C3DD9, uint8_t(pass_index % 2));
  if (mutate_cleanup_pass) Store<uint32_t>(0x831C3DDC, 0x7000 + uint32_t(pass_index) * 32);
  ++pass_index;
  ctx.r3.u64 = 0xB000;
}
void sub_828C42F0(PPCContext& ctx, uint8_t*) { Geometry(ctx, false); }
void sub_828C4310(PPCContext& ctx, uint8_t*) { Geometry(ctx, true); }
void sub_827BAEE0(PPCContext& ctx, uint8_t*) {
  EventCall("cleanup", ctx, {ctx.r3.u32}); ctx.r3.u64 = 0xC000;
}
void __imp__sub_828C6620(PPCContext& ctx, uint8_t* base) { ReferenceRigid(ctx, base); }
void __imp__sub_828C66E8(PPCContext& ctx, uint8_t* base) { ReferencePosed(ctx, base); }
}  // namespace

namespace gta4::scene_identity {
Resolved Current(uint8_t*) { return origin; }
}
namespace scene_host {
bool Readable(uint8_t*, uint32_t address, size_t) { return address && !reject_read; }
}
namespace level1 {
// The differential fixture runs with host profiling disabled, as in the
// default renderer configuration. Only guest state and guest calls are compared.
struct StageTiming { uint64_t apply_ns{}, applies{}, geometry_ns{}, geometries{}; } timing;
struct StageTimer { StageTimer(uint64_t&, uint64_t&) {} };
struct PassScope { PassScope(uint8_t*, bool, uint32_t, uint32_t, uint32_t) {} };
}
namespace gta4::scene_producer {
struct SelectedMaterialScope { explicit SelectedMaterialScope(uint32_t) {} };
}
#define REX_FUNC_PROLOGUE() ((void)0)
#define DEFINE_REX_FUNC(name) void name([[maybe_unused]] PPCContext& ctx, [[maybe_unused]] uint8_t* base)
#define REX_LOAD_U32(address) Load<uint32_t>(uint32_t(address))
#define REX_LOAD_U8(address) Load<uint8_t>(uint32_t(address))
#define REX_LOAD_U64(address) Load<uint64_t>(uint32_t(address))
#define REX_STORE_U32(address, value) Store<uint32_t>(uint32_t(address), uint32_t(value))
#define REX_STORE_U64(address, value) Store<uint64_t>(uint32_t(address), uint64_t(value))

namespace {
#include "scene_material_ppc_reference.inc"
#include "gta4_scene_materials.inc"

std::array<uint64_t, 18> Preserved(const PPCContext& ctx) {
  return {ctx.r14.u64, ctx.r15.u64, ctx.r16.u64, ctx.r17.u64, ctx.r18.u64, ctx.r19.u64,
          ctx.r20.u64, ctx.r21.u64, ctx.r22.u64, ctx.r23.u64, ctx.r24.u64, ctx.r25.u64,
          ctx.r26.u64, ctx.r27.u64, ctx.r28.u64, ctx.r29.u64, ctx.r30.u64, ctx.r31.u64};
}
struct Result { PPCContext ctx; Memory bytes; std::vector<Event> calls; };
Result Run(PPCFunc* function, PPCContext ctx, const Memory& initial) {
  memory = initial; events.clear(); pass_index = 0;
  function(ctx, nullptr);
  return {ctx, memory, events};
}
void Compare(PPCFunc* expected, PPCFunc* actual, PPCContext ctx, const char* name) {
  const Memory initial = memory;
  const auto left = Run(expected, ctx, initial), right = Run(actual, ctx, initial);
  if (left.calls != right.calls) {
    std::fprintf(stderr, "case %s: callee trace mismatch\n", name);
    for (const auto* result : {&left, &right}) {
      for (const auto& event : result->calls) {
        std::fprintf(stderr, "%s sp=%08x lr=%08x", event.name.c_str(), event.stack, event.return_address);
        for (auto arg : event.args) std::fprintf(stderr, " %08x", arg);
        std::fprintf(stderr, "\n");
      }
      std::fprintf(stderr, "---\n");
    }
    std::abort();
  }
  Check(left.bytes == right.bytes, name);
  Check(left.ctx.r3.u64 == right.ctx.r3.u64, "return register differs");
  Check(left.ctx.r1.u64 == right.ctx.r1.u64 && right.ctx.r1.u64 == ctx.r1.u64, "stack differs");
  Check(left.ctx.lr == right.ctx.lr && right.ctx.lr == ctx.lr, "return address differs");
  Check(Preserved(left.ctx) == Preserved(right.ctx) && Preserved(right.ctx) == Preserved(ctx),
        "callee saved registers differ");
}
PPCContext Reset(bool posed, uint32_t cleanup, int32_t count) {
  memory.clear(); events.clear(); origin = {}; selected_count = count; pass_index = 0;
  mutate_technique = mutate_resources = mutate_cleanup = mutate_cleanup_pass = reject_read = false;
  Store<uint32_t>(0x4018, 0x4700);
  Store<uint32_t>(0x5008, 0x6000); Store<uint16_t>(0x500C, 4);
  Store<uint32_t>(0x5508, 0x6800); Store<uint16_t>(0x550C, 4);
  Store<uint32_t>(0x831C3DDC, 0xDEAD); Store<uint32_t>(0x831C3DE0, 0xFFFF);
  Store<uint8_t>(0x831C3DD9, 255);
  PPCContext ctx{};
  ctx.r1.u64 = 0x10000; ctx.lr = 0xCAFEBABE;
  ctx.r3.u64 = 0x4000; ctx.r4.u64 = 0x4500; ctx.r5.u64 = 2;
  ctx.r6.u64 = posed ? 0x7600 : 1; ctx.r7.u64 = posed ? 1 : cleanup;
  ctx.r8.u64 = posed ? cleanup : 42;
  ctx.r22.u64 = 22; ctx.r23.u64 = 23; ctx.r29.u64 = 29; ctx.r31.u64 = 31;
  return ctx;
}
void Cases(bool posed) {
  auto expected = posed ? ReferencePosed : ReferenceRigid;
  auto actual = posed ? scene_materials::EvaluateBody<true> : scene_materials::EvaluateBody<false>;
  auto wrapper = posed ? scene_materials::Posed : scene_materials::Rigid;
  for (int32_t count : {-1, 0, 1, 3}) {
    for (uint32_t cleanup : {0u, 1u, 256u}) {
      auto ctx = Reset(posed, cleanup, count);
      Compare(expected, actual, ctx, "selected pass count and low byte cleanup");
      if (count <= 0) Check(Load<uint32_t>(0x831C3DDC) == 0xDEAD, "empty selection must retain active pass");
      else Check(Load<uint32_t>(0x831C3DDC) == 0, "completed pass clears active pass");
      Check(Load<uint32_t>(0x831C3DE0) == 0, "evaluation always clears active technique");
    }
  }
  auto ctx = Reset(posed, 1, 3); mutate_technique = true;
  Compare(expected, actual, ctx, "live technique pointer with fixed pass count");
  ctx = Reset(posed, 1, 3); mutate_resources = true;
  Compare(expected, actual, ctx, "live material resource pointer");
  ctx = Reset(posed, 1, 3); mutate_cleanup = true;
  Compare(expected, actual, ctx, "cleanup mode changes during geometry");
  ctx = Reset(posed, 1, 3); mutate_cleanup_pass = true;
  Compare(expected, actual, ctx, "cleanup reads effective active pass");
  ctx = Reset(posed, 1, 3);
  mutate_technique = mutate_resources = mutate_cleanup = mutate_cleanup_pass = true;
  Compare(expected, actual, ctx, "combined mutable state preserves pass ordering");
  ctx = Reset(posed, 1, 3);
  Compare(expected, wrapper, ctx, "unattributed material execution");
  origin.command_generation = origin.execution = 1; origin.producer.owner = {0x8000, 2};
  Compare(expected, wrapper, ctx, "admitted material executes native once");
  reject_read = true;
  Compare(expected, wrapper, ctx, "failed admission falls back before any side effect");
}
}  // namespace

int main() {
  Cases(false); Cases(true);
  std::puts("scene material evaluation matches authoritative generated PPC");
}
