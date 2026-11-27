#include <rex/ppc/context.h>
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
  for (size_t index = 0; index < sizeof(T); ++index)
    result = T((result << 8) | memory[address + uint32_t(index)]);
  return result;
}
template <typename T> void Store(uint32_t address, T value) {
  for (size_t index = 0; index < sizeof(T); ++index)
    memory[address + uint32_t(index)] = uint8_t(value >> ((sizeof(T) - index - 1) * 8));
}
uint32_t LoadU32(uint8_t*, uint32_t address) { return Load<uint32_t>(address); }
uint16_t LoadU16(uint8_t*, uint32_t address) { return Load<uint16_t>(address); }
uint64_t LoadU64(uint8_t*, uint32_t address) { return Load<uint64_t>(address); }
void StoreU32(uint8_t*, uint32_t address, uint32_t value) { Store(address, value); }
void StoreU64(uint8_t*, uint32_t address, uint64_t value) { Store(address, value); }
struct Event {
  std::string name;
  std::vector<uint64_t> args;
  uint32_t stack, caller;
  bool operator==(const Event&) const = default;
};
std::vector<Event> events;
bool mutation = false;
void Check(bool value, const char* what) {
  if (!value) { std::fprintf(stderr, "geometry differential failure: %s\n", what); std::abort(); }
}
void Call(const char* name, PPCContext& ctx, std::initializer_list<uint64_t> args, uint64_t result) {
  events.push_back({name, args, ctx.r1.u32, uint32_t(ctx.lr)});
  ctx.r3.u64 = result;
}
void __savegprlr_26(PPCContext&, uint8_t*);
void __restgprlr_26(PPCContext&, uint8_t*);
void sub_82A42930(PPCContext& ctx, uint8_t*) {
  Call("declaration", ctx, {ctx.r3.u64, ctx.r4.u64}, 0x6000);
  if (mutation) Store<uint32_t>(0x831C22A4, 0x9100);
}
void sub_82A3B7B0(PPCContext& ctx, uint8_t*) {
  Call("index", ctx, {ctx.r3.u64, ctx.r4.u64}, 0x6001);
  if (mutation) Store<uint32_t>(0x500C, 24);
}
void sub_82A3B690(PPCContext& ctx, uint8_t*) {
  Call("stream", ctx, {ctx.r3.u64, ctx.r4.u64, ctx.r5.u64, ctx.r6.u64, ctx.r7.u64, ctx.r8.u64}, 0x6002);
  if (mutation) Store<uint32_t>(0x831C22A4, 0x9200);
}
void sub_82A3E348(PPCContext& ctx, uint8_t*) {
  Call("draw", ctx, {ctx.r3.u64, ctx.r4.u64, ctx.r5.u64, ctx.r6.u64, ctx.r7.u64}, 0x6003);
}
void sub_828BEA58(PPCContext& ctx, uint8_t*) {
  Call("auxiliary", ctx, {ctx.r3.u64, ctx.r4.u64, ctx.r5.u64, ctx.r6.u64}, 0x6004);
  if (mutation) { Store<uint32_t>(0x402C, 9); Store<uint32_t>(0x4040, 0x7200); }
}
void sub_828BFC00(PPCContext& ctx, uint8_t*) {
  Call("geometry-indexed", ctx, {ctx.r3.u64, ctx.r4.u64, ctx.r5.u64, ctx.r6.u64, ctx.r7.u64}, 0x6005);
}
void sub_828BEAA8(PPCContext& ctx, uint8_t*) {
  Call("auxiliary-clear", ctx, {ctx.r3.u64}, 0x6006);
}
}  // namespace

#define REX_FUNC_PROLOGUE() ((void)0)
#define DEFINE_REX_FUNC(name) void name([[maybe_unused]] PPCContext& ctx, [[maybe_unused]] uint8_t* base)
#define REX_LOAD_U32(address) Load<uint32_t>(uint32_t(address))
#define REX_LOAD_U16(address) Load<uint16_t>(uint32_t(address))
#define REX_LOAD_U64(address) Load<uint64_t>(uint32_t(address))
#define REX_STORE_U32(address, value) Store<uint32_t>(uint32_t(address), uint32_t(value))
#define REX_STORE_U64(address, value) Store<uint64_t>(uint32_t(address), uint64_t(value))

namespace {
#include "scene_geometry_ppc_reference.inc"
struct { bool active = true; } g_active_native_capture;
bool PhoneCaptureActive() { return false; }
bool TvDetailActive() { return false; }
#include "gta4_scene_geometry.inc"

std::vector<uint32_t> published;
void scene_geometry::PublishIndexedGeometry(uint8_t*, uint32_t device, uint32_t declaration,
    uint32_t vertex, uint32_t indices, uint32_t topology, uint32_t count) {
  published = {device, declaration, vertex, indices, topology, count};
}

std::array<uint64_t, 6> Preserved(const PPCContext& ctx) {
  return {ctx.r26.u64, ctx.r27.u64, ctx.r28.u64, ctx.r29.u64, ctx.r30.u64, ctx.r31.u64};
}
struct Result { PPCContext context; Memory bytes; std::vector<Event> calls; };
Result Run(PPCFunc* function, PPCContext ctx, const Memory& initial) {
  memory = initial; events.clear(); function(ctx, nullptr);
  return {ctx, memory, events};
}
void Compare(PPCFunc* expected, PPCFunc* actual, PPCContext ctx, const char* name) {
  const auto initial = memory;
  auto a = Run(expected, ctx, initial), b = Run(actual, ctx, initial);
  if (a.calls != b.calls) {
    std::fprintf(stderr, "case %s\n", name);
    for (auto* result : {&a, &b}) for (const auto& call : result->calls) {
      std::fprintf(stderr, "%s sp=%x lr=%x", call.name.c_str(), call.stack, call.caller);
      for (auto arg : call.args) std::fprintf(stderr, " %llx", static_cast<unsigned long long>(arg));
      std::fputs("\n", stderr);
    }
    Check(false, "callee sequence/arguments changed");
  }
  Check(a.bytes == b.bytes, name);
  Check(a.context.r3.u64 == b.context.r3.u64, "return register");
  Check(a.context.r1.u64 == b.context.r1.u64 && b.context.r1.u64 == ctx.r1.u64, "stack restoration");
  Check(a.context.lr == b.context.lr && b.context.lr == ctx.lr, "return address");
  Check(Preserved(a.context) == Preserved(b.context) && Preserved(b.context) == Preserved(ctx), "preserved registers");
}
PPCContext Reset() {
  memory.clear(); mutation = false;
  Store<uint32_t>(0x831C22A4, 0x9000);
  Store<uint32_t>(0x831C22A8, 0);
  Store<uint32_t>(0x4004, 0x7000);
  Store<uint32_t>(0x400C, 0x5000); Store<uint32_t>(0x4014, 0x5100);
  Store<uint32_t>(0x401C, 0x6000); Store<uint32_t>(0x4024, 0x6100);
  Store<uint32_t>(0x402C, 3); Store<uint16_t>(0x4036, 4);
  Store<uint32_t>(0x4040, 0x7100); Store<uint32_t>(0x4044, 0); Store<uint32_t>(0x4048, 0);
  Store<uint32_t>(0x831C6214, 2);
  Store<uint32_t>(0x500C, 16); Store<uint32_t>(0x501C, 0xA000);
  Store<uint32_t>(0x6004, 12); Store<uint32_t>(0x600C, 0xB000);
  Store<uint32_t>(0x7000, 0xC000); Store<uint32_t>(0x800C, 32);
  constexpr std::array<uint32_t, 8> primitives{1, 2, 3, 4, 6, 5, 13, 8};
  for (uint32_t index = 0; index < primitives.size(); ++index)
    Store<uint32_t>(0x82B0B4F4 + index * sizeof(uint32_t), primitives[index]);
  PPCContext ctx{};
  ctx.r1.u64 = 0x10000; ctx.lr = 0xCAFEBABE;
  ctx.r26.u64 = 26; ctx.r27.u64 = 27; ctx.r28.u64 = 28;
  ctx.r29.u64 = 29; ctx.r30.u64 = 30; ctx.r31.u64 = 31;
  return ctx;
}
}  // namespace

int main() {
  for (bool auxiliary : {false, true}) for (bool alternate : {false, true}) for (bool writes : {false, true}) {
    auto ctx = Reset(); ctx.r3.u64 = 0x4000;
    Store<uint32_t>(0x4044, auxiliary ? 0x8000 : 0);
    Store<uint32_t>(0x4048, alternate);
    mutation = writes;
    Compare(ReferenceGeometry, scene_geometry::GeometryBody, ctx, "geometry selection/auxiliary mutation");
  }
  for (uint32_t count : {0u, 3u, 20u, 0x80000001u}) for (uint32_t declaration : {0u, 0x7000u}) {
    auto ctx = Reset(); ctx.r3.u64 = 4; ctx.r4.u64 = declaration;
    ctx.r5.u64 = 0x5000; ctx.r6.u64 = 0x6000; ctx.r7.u64 = count;
    mutation = true;
    Compare(ReferenceIndexed, scene_geometry::IndexedBody, ctx, "indexed count/binding state");
    Store<uint32_t>(0x831C22A8, declaration);
    Compare(ReferenceIndexed, scene_geometry::IndexedBody, ctx, "cached declaration");
  }
  g_active_native_capture.active = false;
  for (uint32_t count : {0u, 3u, 20u, 0x80000001u}) {
    auto ctx = Reset();
    ctx.r3.u64 = 4; ctx.r4.u64 = 0x7000; ctx.r5.u64 = 0x5000;
    ctx.r6.u64 = 0x6000; ctx.r7.u64 = count;
    const auto reference = Run(ReferenceIndexed, ctx, memory);
    const auto& draw = reference.calls.back();
    Check(draw.name == "draw", "generated indexed submission");
    published.clear();
    const auto live = Run(scene_geometry::IndexedBody, ctx, memory);
    Check(live.calls.empty(), "live mesh still dispatched a device call");
    Check(published == std::vector<uint32_t>{uint32_t(draw.args[0]), 0x7000, 0x5000, 0x6000,
          uint32_t(draw.args[1]), uint32_t(draw.args[4])}, "live indexed operands differ from retail");
    Check(Preserved(live.context) == Preserved(ctx) && live.context.lr == ctx.lr &&
          live.context.r1.u64 == ctx.r1.u64, "live mesh caller state");
  }
  std::puts("native scene geometry: generated-PPC differential selection, alternate buffers, mutable binding state, stack and returns passed");
}
