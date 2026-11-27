#include <rex/ppc/context.h>
#include <rex/ppc/intrinsics.h>
#include <rex/graphics/gta4_native/scene_context.h>
#include "gta4_scene_identity.h"
#include "gta4_scene_screen_vertices.h"
#include "../../glue/rexglue-sdk-main/src/graphics/gta4_native/scene/input.h"

#include <array>
#include <bit>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

namespace {
struct alignas(16) Block {
  std::array<uint8_t, 16> bytes{};
  bool operator==(const Block&) const = default;
};
using Memory = std::map<uint32_t, Block>;
Memory memory;
template <typename T> T Load(uint32_t address) {
  T result = 0;
  for (size_t index = 0; index < sizeof(T); ++index) {
    const uint32_t byte = address + uint32_t(index);
    const auto it = memory.find(byte & ~uint32_t{15});
    result = T((result << 8) | (it == memory.end() ? 0 : it->second.bytes[byte & 15]));
  }
  return result;
}
template <typename T> void Store(uint32_t address, T value) {
  for (size_t index = 0; index < sizeof(T); ++index) {
    const uint32_t byte = address + uint32_t(index);
    memory[byte & ~uint32_t{15}].bytes[byte & 15] = uint8_t(value >> ((sizeof(T) - index - 1) * 8));
  }
}
uint8_t* Raw(uint32_t address) { return memory[address & ~uint32_t{15}].bytes.data() + (address & 15); }
uint32_t LoadU32(uint8_t*, uint32_t address) { return Load<uint32_t>(address); }
uint16_t LoadU16(uint8_t*, uint32_t address) { return Load<uint16_t>(address); }
uint8_t LoadU8(uint8_t*, uint32_t address) { return Load<uint8_t>(address); }

struct Event {
  std::string name;
  std::vector<uint32_t> args;
  uint32_t stack = 0, return_address = 0;
  bool operator==(const Event&) const = default;
};
std::vector<Event> events;
std::vector<uint32_t> bounds_results;
size_t bounds_index = 0, material_index = 0;
bool replace_override = false, shrink_count = false, expand_count = false, shrink_list = false;
gta4::scene_identity::Resolved current_origin;

void Check(bool condition, const char* what) {
  if (!condition) { std::fprintf(stderr, "scene traversal failure: %s\n", what); std::abort(); }
}
void EventCall(const char* name, PPCContext& ctx, std::initializer_list<uint32_t> args) {
  events.push_back({name, args, ctx.r1.u32, uint32_t(ctx.lr)});
}
bool force_extended = false;
void sub_8235CA58(PPCContext& ctx, uint8_t*) {
  EventCall("entity fade", ctx, {std::bit_cast<uint32_t>(float(ctx.f1.f64))});
}
void sub_8235CAC8(PPCContext& ctx, uint8_t*) {
  EventCall("entity variation", ctx, {std::bit_cast<uint32_t>(float(ctx.f1.f64))});
}
void sub_8235CF60(PPCContext& ctx, uint8_t*) {EventCall("entity mode", ctx, {ctx.r3.u32});}
void sub_82860058(PPCContext& ctx, uint8_t*) {
  EventCall("entity matrix", ctx, {ctx.r3.u32, ctx.r4.u32});
  for (uint32_t i = 0; i < 4; ++i)
    events.back().args.push_back(Load<uint32_t>(ctx.r4.u32 + i * sizeof(float)));
}
void sub_828C4078(PPCContext& ctx, uint8_t*) {
  EventCall("entity selection", ctx, {});
  ctx.r3.u64 = force_extended;
}
bool phase_fixture = false, mutate_phases = false;
void sub_821DC4D8(PPCContext& ctx, uint8_t*) {
  EventCall("cull cells", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32});
  if (mutate_phases) {
    Store<uint32_t>(0x40100, 0x43000);
    Store<uint32_t>(0x82B76950 + 58580, 1);
    Store<uint32_t>(0x82B743B8 + 9620, 1);
    Store<uint32_t>(0x82A931A8, 2);
  }
  ctx.r3.s64 = -900;
}
void sub_821B3A70(PPCContext& ctx, uint8_t*) {
  EventCall("finish cells", ctx, {});
  if (mutate_phases) Store<uint8_t>(0x82B98461, 1);
  ctx.r3.s64 = -901;
}
void sub_821EE700(PPCContext& ctx, uint8_t*) {
  EventCall("publish visibility", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32});
  if (mutate_phases) Store<uint8_t>(0x82B98461, 0);
  ctx.r3.s64 = -902;
}
void sub_821DFE40(PPCContext& ctx, uint8_t*) { EventCall("finish visibility", ctx, {}); ctx.r3.s64 = -903; }
void sub_82222438(PPCContext& ctx, uint8_t*) { EventCall("frame prefix",ctx,{ctx.r3.u32}); }
void sub_821BB4C8(PPCContext& ctx, uint8_t*) { EventCall("new list",ctx,{ctx.r3.u32,ctx.r4.u32}); }
void sub_821BB568(PPCContext& ctx, uint8_t*) { EventCall("end list",ctx,{ctx.r3.u32}); }
void sub_821BC7C8(PPCContext& ctx, uint8_t*) {
  EventCall("bind phase attachment", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32});
}
void sub_821BC948(PPCContext& ctx, uint8_t*) { EventCall("push viewport", ctx, {ctx.r3.u32, ctx.r4.u32}); }
void sub_821BC848(PPCContext& ctx, uint8_t*) { EventCall("unbind phase attachment", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32}); }
void sub_8222E258(PPCContext& ctx, uint8_t*) { EventCall("phase preamble",ctx,{}); }
void sub_82165060(PPCContext& ctx, uint8_t*) { EventCall("absent phase",ctx,{ctx.r3.u32,ctx.r4.u32}); }
void sub_821C0C98(PPCContext& ctx, uint8_t*) { EventCall("visibility barrier",ctx,{}); }
void sub_821E0500(PPCContext& ctx, uint8_t*) { EventCall("visibility scenes",ctx,{ctx.r3.u32,ctx.r4.u32}); }
void sub_8244E1F8(PPCContext& ctx, uint8_t*) {
  EventCall("prepare phase", ctx, {ctx.r3.u32});
  Store<uint8_t>(ctx.r3.u32 + 27,1);
}
void rexcrt_memset(PPCContext& ctx, uint8_t*) {
  EventCall("clear scene list", ctx, {ctx.r3.u32,ctx.r4.u32,ctx.r5.u32});
  for (size_t i=0;i<ctx.r5.u32;++i) Store<uint8_t>(ctx.r3.u32+i,ctx.r4.u8);
}
bool list_fixture = false, mutate_schedule = false, allocate_dc = false;
void sub_822B4548(PPCContext& ctx, uint8_t*) { EventCall("scene begin", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32}); }
void sub_821FC640(PPCContext& ctx, uint8_t*) { EventCall("additional scene", ctx, {ctx.r3.u32}); }
void sub_821DC030(PPCContext& ctx, uint8_t*) {
  EventCall("bucket", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32});
  if (mutate_schedule) Store<uint8_t>(0x82B7430A, Load<uint8_t>(0x82B7430A) ^ 1);
  ctx.r3.u64 = 0x88776655;
}
void sub_821BB3D8(PPCContext& ctx, uint8_t*) {
  EventCall("allocate DC", ctx, {ctx.r3.u32, ctx.r4.u32});
  ctx.r3.u64 = allocate_dc ? 0x5500 : 0;
}
void sub_821BCCB0(PPCContext& ctx, uint8_t*) { EventCall("init DC", ctx, {ctx.r3.u32, ctx.r4.u32}); }
void sub_82146790(PPCContext& ctx, uint8_t*) { EventCall("close DC", ctx, {ctx.r3.u32}); }
void sub_821DAC40(PPCContext& ctx, uint8_t*) { EventCall("special visibility", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32}); }
void sub_821DB3C0(PPCContext& ctx, uint8_t*) { EventCall("visibility", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32}); }
void __savegprlr_28(PPCContext&, uint8_t*);
void __restgprlr_28(PPCContext&, uint8_t*);
void __savegprlr_21(PPCContext&, uint8_t*);
void __restgprlr_21(PPCContext&, uint8_t*);
void __savegprlr_26(PPCContext&, uint8_t*);
void __restgprlr_26(PPCContext&, uint8_t*);
void sub_822BCA90(PPCContext& ctx, uint8_t*) {
  if (phase_fixture) { EventCall("phase gate",ctx,{ctx.r3.u32,ctx.r4.u32}); return; }
  EventCall("list signal", ctx, {ctx.r3.u32, ctx.r11.u32, ctx.r10.u32, ctx.r25.u32});
  if (ctx.lr == 0x821BB3BC && ctx.r28.u32 == 4) Store<uint8_t>(0x9008, 1);
}
bool fullscreen_fixture=false;
void EntityCallback(PPCContext& ctx, uint32_t target) {
  if (fullscreen_fixture) {
    if(ctx.lr==0x822CF34C || ctx.lr==0x822CF364) {
      EventCall("target extent",ctx,{target,ctx.r3.u32});
      ctx.r3.u64=Load<uint32_t>(ctx.r3.u32+(ctx.lr==0x822CF34C ? 4 : 8));
    } else {
      EventCall("target stack",ctx,{target,ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32});
      if(ctx.lr==0x822CF394) Store<uint32_t>(0x48000+108,0x4b000);
    }
    return;
  }
  if (phase_fixture) {
    EventCall("phase method",ctx,{target,ctx.r3.u32});
    const auto phase = ctx.r3.u32;
    if (mutate_phases && phase == 0x41000) {
      Store<uint16_t>(0x40000 + 56, 4);
      Store<uint32_t>(0x40000 + 52, 0x40200);
    }
    if (ctx.lr == 0x8222E08C || ctx.lr == 0x8222E0B4) ctx.r3.u64=Load<uint32_t>(phase + 8);
    switch (ctx.lr) {
      case 0x821E05F0: case 0x821E0614: case 0x821E064C: case 0x821E0668:
      case 0x8244E6CC: case 0x8267D384: ctx.r3.u64 = Load<uint32_t>(phase + 8); break;
      case 0x8244E7AC: case 0x8267D3E4:
        if (mutate_phases) {
          Store<uint8_t>(phase + 28, !Load<uint8_t>(phase + 28));
          Store<uint32_t>(phase + 2192, 0);
          Store<uint32_t>(phase + 2240, 0xAA01);
        }
        break;
      case 0x8244E800: case 0x8244E8DC: case 0x8244E968:
        ctx.r3.s64 = mutate_phases ? -17 : 31;
        Store<uint32_t>(phase, 0x5600);
        break;
      case 0x8244E83C: case 0x8244E918: case 0x8244E9A4:
        ctx.r3.s64 = mutate_phases ? -39 : 45;
        Store<uint32_t>(phase + 4, Load<uint32_t>(phase + 4) ^ 0x908DB931);
        break;
    }
    return;
  }
  if (list_fixture) {
    EventCall("execute DC", ctx, {target, ctx.r3.u32, ctx.r10.u32, ctx.r11.u32, ctx.r31.u32,
              Load<uint32_t>(0x9018), Load<uint32_t>(0x82B38B4C)});
    if (ctx.r28.u32 == 1) Store<uint32_t>(ctx.r3.u32 + 4, (2u << 18) | (16u << 3));
    if (ctx.r28.u32 == 2) Store<uint32_t>(0x9010, 1);
    if (ctx.r28.u32 == 3) Store<uint8_t>(0x9008, 1);
    return;
  }
  EventCall("entity drawable", ctx, {target, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32});
  for (uint32_t i = 0; i < 4; ++i)
    events.back().args.push_back(Load<uint32_t>(ctx.r4.u32 + 48 + i * sizeof(float)));
}
void sub_82A020D4(PPCContext& ctx, uint8_t*) { EventCall("probe", ctx, {ctx.r12.u32}); }
void rexcrt_memcpy(PPCContext& ctx, uint8_t*) {
  EventCall("matrix", ctx, {ctx.r3.u32,ctx.r4.u32,ctx.r5.u32});
  for (uint32_t i = 0; i < ctx.r5.u32; ++i) Store<uint8_t>(ctx.r3.u32 + i, Load<uint8_t>(ctx.r4.u32 + i));
}
void sub_828BFE48(PPCContext& ctx, uint8_t*) { EventCall("skin upload", ctx, {ctx.r3.u32,ctx.r4.u32,ctx.r5.u32}); }
void sub_828E7000(PPCContext& ctx, uint8_t*) { EntityCallback(ctx, ctx.ctr.u32); }
void ReferenceModel(PPCContext& ctx, uint8_t* base);
void ReferenceDrawable(PPCContext& ctx, uint8_t* base);
void ReferencePosedModel(PPCContext& ctx, uint8_t* base);
void ReferencePosedDrawable(PPCContext& ctx, uint8_t* base);
void sub_828C42F0(PPCContext& ctx, uint8_t*) {
  EventCall("rigid geometry", ctx, {ctx.r3.u32, ctx.r4.u32});
}
void sub_828C4310(PPCContext& ctx, uint8_t*) {
  EventCall("skin geometry", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32});
}
void __savegprlr_25(PPCContext&, uint8_t*);
void __restgprlr_25(PPCContext&, uint8_t*);
void __savegprlr_15(PPCContext& ctx, uint8_t* base);
void __restgprlr_15(PPCContext& ctx, uint8_t* base);
void __savegprlr_29(PPCContext& ctx, uint8_t* base);
void __restgprlr_29(PPCContext& ctx, uint8_t* base);
void __savegprlr_16(PPCContext& ctx, uint8_t* base);
void __restgprlr_16(PPCContext& ctx, uint8_t* base);
void __savegprlr_18(PPCContext& ctx, uint8_t* base);
void __restgprlr_18(PPCContext& ctx, uint8_t* base);
void __savegprlr_23(PPCContext& ctx, uint8_t* base);
void __restgprlr_23(PPCContext& ctx, uint8_t* base);
void __savegprlr_24(PPCContext& ctx, uint8_t* base);
void __restgprlr_24(PPCContext& ctx, uint8_t* base);
void sub_828BD250(PPCContext& ctx, uint8_t*) {
  EventCall("world", ctx, {ctx.r3.u32, ctx.r4.u32});
  for (uint32_t word = 0; word < 16; ++word)
    events.back().args.push_back(Load<uint32_t>(ctx.r4.u32 + word * sizeof(uint32_t)));
  ctx.r3.u64 = 0x5000;
}
void sub_828C4338(PPCContext& ctx, uint8_t*) {
  EventCall("model", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32});
  if (shrink_list) Store<uint16_t>(0x5004, 1);
  ctx.r3.u64 = 0x5001;
}
void sub_828BD478(PPCContext& ctx, uint8_t*) {
  EventCall("bounds", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32});
  Check(bounds_index < bounds_results.size(), "unexpected visibility evaluation");
  ctx.r3.u64 = bounds_results[bounds_index++];
}
void sub_828E12D0(PPCContext& ctx, uint8_t*) {
  EventCall("collector", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32});
  Store<uint32_t>(0x9000, Load<uint32_t>(0x9000) + 1);
  ctx.r3.u64 = 0x5002;
}
void sub_828C6620(PPCContext& ctx, uint8_t*) {
  EventCall("material", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32});
  Store<uint32_t>(0x9000, Load<uint32_t>(0x9000) + 1);
  if (!material_index && replace_override) Store<uint32_t>(0x831C2F54, 0x6400);
  if (!material_index && shrink_count) Store<uint16_t>(0x401A, 1);
  if (!material_index && expand_count) Store<uint16_t>(0x401A, 3);
  ++material_index;
  ctx.r3.u64 = 0x5003;
}
void sub_828C66E8(PPCContext& ctx, uint8_t*) {
  EventCall("posed_material", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32});
  Store<uint32_t>(0x9000, Load<uint32_t>(0x9000) + 1);
  if (!material_index && replace_override) Store<uint32_t>(0x831C2F54, 0x6400);
  if (!material_index && shrink_count) Store<uint16_t>(0x401A, 1);
  if (!material_index && expand_count) Store<uint16_t>(0x401A, 3);
  ++material_index;
  ctx.r3.u64 = 0x5004;
}
void sub_828C4578(PPCContext& ctx, uint8_t*) {
  EventCall("posed_model", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32});
  if (shrink_list) Store<uint16_t>(0x5004, 1);
  ctx.r3.u64 = 0x5005;
}
void sub_828CAF58(PPCContext& ctx, uint8_t*) {
  EventCall("bone", ctx, {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32});
  // Python-generated nontrivial rows, with non-identity scale and translation.
  constexpr std::array<uint32_t, 16> values{
      0x3f800000, 0x3f000000, 0xbf000000, 0x00000000,
      0xbf400000, 0x40000000, 0x3e800000, 0x00000000,
      0x3e000000, 0xbe800000, 0x3f000000, 0x00000000,
      0x40e00000, 0xc0800000, 0x3f800000, 0x3f800000};
  for (size_t word = 0; word < values.size(); ++word)
    Store<uint32_t>(ctx.r4.u32 + uint32_t(word) * sizeof(uint32_t), values[word]);
  ctx.r3.u64 = 0x5006;
}
void __imp__sub_828D41A8(PPCContext& ctx, uint8_t* base) { ReferenceDrawable(ctx, base); }
void __imp__sub_828C4338(PPCContext& ctx, uint8_t* base) { ReferenceModel(ctx, base); }
void __imp__sub_828C4578(PPCContext& ctx, uint8_t* base) { ReferencePosedModel(ctx, base); }
void __imp__sub_828D4268(PPCContext& ctx, uint8_t* base) { ReferencePosedDrawable(ctx, base); }
}  // namespace
namespace gta4::scene_producer {
struct FilteredMaterialScope { static void ParametersChanged() {} };
}
namespace scene_host {
bool Readable(uint8_t*, uint32_t address, size_t) { return address != 0; }
}
namespace gta4::scene_identity {
Resolved Current(uint8_t*) { return current_origin; }
void Finalize(uint8_t*, uint32_t, uint32_t) {}
}

#define REX_CALL_INDIRECT_FUNC(target) EntityCallback(ctx, target)
#define REX_FUNC_PROLOGUE() ((void)0)
#define DEFINE_REX_FUNC(name) void name([[maybe_unused]] PPCContext& ctx, [[maybe_unused]] uint8_t* base)
#define REX_LOAD_U32(address) Load<uint32_t>(uint32_t(address))
#define REX_LOAD_U16(address) Load<uint16_t>(uint32_t(address))
#define REX_LOAD_U8(address) Load<uint8_t>(uint32_t(address))
#define REX_LOAD_U64(address) Load<uint64_t>(uint32_t(address))
#define REX_STORE_U8(address, value) Store<uint8_t>(uint32_t(address), uint8_t(value))
#define REX_STORE_U32(address, value) Store<uint32_t>(uint32_t(address), uint32_t(value))
#define REX_STORE_U64(address, value) Store<uint64_t>(uint32_t(address), uint64_t(value))
#define REX_RAW_ADDR(address) Raw(uint32_t(address))

namespace {
constexpr uint32_t kDeferredDeviceGlobal = 0x831C22A4, kDeferredWidthGlobal = 0x83016B1C,
                   kDeferredHeightGlobal = 0x83016B20, kRetailNullClearColorGlobal = 0x82000A34;
void __savegprlr_22(PPCContext&, uint8_t*);
void __restgprlr_22(PPCContext&, uint8_t*);
void ReferenceTileBegin(PPCContext&, uint8_t*);
void ppc_trap(PPCContext&, uint8_t*, uint32_t) { Check(false,"PPC trap in phase reference"); }
void sub_824F4D90(PPCContext& ctx, uint8_t*) { EventCall("select G-buffer targets",ctx,{}); }
void sub_82A3F268(PPCContext& ctx, uint8_t*) { EventCall("select batch mode",ctx,{ctx.r3.u32,ctx.r4.u32}); }
void sub_824F4FC8(PPCContext& ctx, uint8_t*) { EventCall("start geometry",ctx,{}); ctx.r3.s64 = -17; }
void sub_828BD248(PPCContext& ctx, uint8_t*) { EventCall("depth direction",ctx,{ctx.r3.u32}); ctx.r3.u64=Load<uint8_t>(ctx.r3.u32); }
void sub_82A3B640(PPCContext& ctx, uint8_t*) {
  EventCall("get viewport",ctx,{ctx.r3.u32});
  for(uint32_t i=0;i<24;i+=4) Store<uint32_t>(ctx.r4.u32+i,Load<uint32_t>(ctx.r3.u32+12640+i));
}
void ViewCall(const char* name, PPCContext& ctx, uint32_t offset, uint32_t words) {
  EventCall(name,ctx,{ctx.r3.u32});
  for(uint32_t i=0;i<words;++i) {
    auto v=Load<uint32_t>(ctx.r4.u32+i*4);
    events.back().args.push_back(v); Store<uint32_t>(ctx.r3.u32+offset+i*4,v);
  }
}
void sub_82A3BE18(PPCContext& ctx,uint8_t*) { ViewCall("set viewport",ctx,12640,6); }
void D3DDevice_SetViewportF(PPCContext& ctx,uint8_t*) { ViewCall("restore viewport",ctx,12640,7); }
void sub_82A3B540(PPCContext& ctx,uint8_t*) { ViewCall("set scissor",ctx,12668,4); }
void sub_82A457B0(PPCContext& ctx,uint8_t*) {
  EventCall("initial clear",ctx,{ctx.r3.u32,ctx.r4.u32,ctx.r8.u32,std::bit_cast<uint32_t>(float(ctx.f1.f64))});
  for (auto pointer:{ctx.r5.u32,ctx.r6.u32})
    for(uint32_t i=0;i<4;++i) events.back().args.push_back(Load<uint32_t>(pointer+i*4));
}
void ClearGBuffer(PPCContext& ctx,uint8_t* base) { sub_82A457B0(ctx,base); }
void sub_82A45E40(PPCContext& ctx,uint8_t* base) {
  if(ctx.r5.u32) return sub_82A457B0(ctx,base);
  EventCall("full clear",ctx,{ctx.r3.u32,ctx.r4.u32,ctx.r8.u32,std::bit_cast<uint32_t>(float(ctx.f1.f64))});
  for(size_t i=0;i<4;++i)events.back().args.push_back(Load<uint32_t>(ctx.r6.u32+i*4));
}
void sub_82A45F68(PPCContext&,uint8_t*);
void __savegprlr_27(PPCContext&,uint8_t*);
void __restgprlr_27(PPCContext&,uint8_t*);
void sub_82A3BAA8(PPCContext& ctx,uint8_t*) { EventCall("dirty all",ctx,{ctx.r3.u32,ctx.r4.u32}); }
// Only the serials of the XDK's tile command allocator are visible to the title.
void sub_82A4F258(PPCContext& ctx,uint8_t*) {
  Store<uint32_t>(ctx.r3.u32+13216,Load<uint32_t>(ctx.r3.u32+13224));
  Store<uint32_t>(ctx.r3.u32+13220,Load<uint32_t>(ctx.r3.u32+13228)+1);
}
void sub_82A49458(PPCContext&,uint8_t*) { Check(false,"unexpected ring allocation"); }
void sub_82A499B8(PPCContext&,uint8_t*) { Check(false,"unexpected device allocation"); }
void sub_82A4DC58(PPCContext&,uint8_t*) {}
void sub_82A3E910(PPCContext& ctx,uint8_t* base) {
  // Reference the existing single full-frame native backing.
  Check(ctx.r5.u32==3,"RAGE tile count");
  Store<uint32_t>(ctx.r6.u32+12,Load<uint32_t>(kDeferredHeightGlobal));ctx.r5.u64=1;
  ReferenceTileBegin(ctx,base);
}
void __savefpr_22(PPCContext&,uint8_t*);
void __restfpr_22(PPCContext&,uint8_t*);
void sub_828CD4B8(PPCContext&,uint8_t*);
void sub_828C2290(PPCContext&,uint8_t*);
void sub_828BF810(PPCContext& ctx,uint8_t*) { EventCall("display mode",ctx,{}); ctx.r3.u64=ctx.lr==0x822CF4AC; }
void sub_828C6568(PPCContext& ctx,uint8_t*) {
  EventCall("select technique",ctx,{ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32});
  Store<uint32_t>(0x48000+108,0x4d000);
}
void sub_828C64C8(PPCContext& ctx,uint8_t*) { EventCall("select pass",ctx,{ctx.r3.u32,ctx.r4.u32}); }
void sub_828CD498(PPCContext& ctx,uint8_t*) { EventCall("begin quad",ctx,{ctx.r3.u32}); }
void sub_828CD4B0(PPCContext& ctx,uint8_t*) { EventCall("end quad",ctx,{}); }
void sub_828C6500(PPCContext& ctx,uint8_t*) { EventCall("end pass",ctx,{ctx.r3.u32}); Store<uint32_t>(0x48000+108,0x4c000); }
void sub_828C60A0(PPCContext& ctx,uint8_t*) { EventCall("end effect",ctx,{ctx.r3.u32}); }
void sub_8218E978(PPCContext& ctx,uint8_t*) { EventCall("phase callback",ctx,{ctx.r3.u32}); }
void sub_821BCB48(PPCContext& ctx,uint8_t*) { EventCall("set state mask",ctx,{ctx.r3.u32,ctx.r4.u32,ctx.r5.u32}); }
void sub_821BED98(PPCContext& ctx,uint8_t*) { EventCall("clear depth",ctx,{ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r8.u32,ctx.r9.u32,std::bit_cast<uint32_t>(float(ctx.f1.f64))}); }
void sub_821FC870(PPCContext& ctx,uint8_t*) { EventCall("schedule visibility",ctx,{ctx.r3.u32,ctx.r4.u32,ctx.r5.u32}); }
void sub_824F0C20(PPCContext& ctx,uint8_t*) { EventCall("allocate scene",ctx,{ctx.r3.u32});ctx.r3.u64=17; }
void sub_822A2908(PPCContext& ctx,uint8_t*) {
  EventCall("init visibility",ctx,{ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r7.u32,ctx.r8.u32});
  Store<uint32_t>(ctx.r6.u32+2344,99);
}
void sub_821FC468(PPCContext& ctx,uint8_t*) { EventCall("populate visibility",ctx,{ctx.r3.u32}); }
void sub_822A1B38(PPCContext& ctx,uint8_t*) { EventCall("close visibility",ctx,{}); }
void sub_821B9790(PPCContext& ctx,uint8_t*) { EventCall("register scene",ctx,{ctx.r3.u32,ctx.r4.u32}); }
using rex::graphics::gta4_native::ResolveRectangle;
using rex::graphics::gta4_native::ResolvePoint;
#include "gta4_scene_target_resolve.inc"
namespace scene = rex::graphics::gta4_native::scene;
#include "gta4_scene_clear.inc"
std::vector<uint32_t> ResolveFields(uint32_t device,uint32_t flags,const ResolveRectangle& rect,uint32_t texture,
                                    const std::optional<ResolvePoint>& point,uint32_t level,uint32_t slice,
                                    const std::optional<std::array<uint32_t,4>>& color,double depth,uint32_t stencil,uint32_t caller) {
  std::vector<uint32_t> values{device,flags,uint32_t(rect.left),uint32_t(rect.top),uint32_t(rect.right),
      uint32_t(rect.bottom),texture,bool(point),level,slice,bool(color),std::bit_cast<uint32_t>(float(depth)),stencil,caller};
  if(point){values.push_back(point->x);values.push_back(point->y);}
  if(color)values.insert(values.end(),color->begin(),color->end());
  return values;
}
void sub_82A3CC68(PPCContext& c,uint8_t*) {
  std::optional<std::array<uint32_t,4>> color;
  if(c.r10.u32) {auto& v=color.emplace();for(size_t i=0;i<v.size();++i)v[i]=Load<uint32_t>(c.r10.u32+i*4);}
  std::optional<ResolvePoint> point;
  if(c.r7.u32)point=ResolvePoint{int32_t(Load<uint32_t>(c.r7.u32)),int32_t(Load<uint32_t>(c.r7.u32+4))};
  const auto r=c.r5.u32;
  const ResolveRectangle rect{int32_t(Load<uint32_t>(r)),int32_t(Load<uint32_t>(r+4)),int32_t(Load<uint32_t>(r+8)),int32_t(Load<uint32_t>(r+12))};
  events.push_back({"resolve",ResolveFields(c.r3.u32,c.r4.u32,rect,c.r6.u32,point,c.r8.u32,c.r9.u32,color,c.f1.f64,Load<uint32_t>(c.r1.u32+92),c.lr)});
}
#include "scene_model_ppc_reference.inc"
#include "gta4_scene_models.inc"
#include "gta4_scene_list.inc"
#include "gta4_scene_skin.inc"
#include "gta4_scene_schedule.inc"
#include "gta4_scene_phases.inc"
#include "gta4_scene_visibility.inc"
#include "gta4_scene_deferred.inc"
#include "gta4_scene_fullscreen.inc"

std::array<uint64_t, 18> Preserved(const PPCContext& ctx) {
  return {ctx.r14.u64, ctx.r15.u64, ctx.r16.u64, ctx.r17.u64, ctx.r18.u64, ctx.r19.u64,
          ctx.r20.u64, ctx.r21.u64, ctx.r22.u64, ctx.r23.u64, ctx.r24.u64, ctx.r25.u64,
          ctx.r26.u64, ctx.r27.u64, ctx.r28.u64, ctx.r29.u64, ctx.r30.u64, ctx.r31.u64};
}
struct Result { PPCContext ctx; Memory bytes; std::vector<Event> calls; };
Result Run(PPCFunc* function, PPCContext ctx, const Memory& initial) {
  memory = initial; events.clear(); bounds_index = material_index = 0;
  function(ctx, nullptr);
  return {ctx, memory, events};
}
void Compare(PPCFunc* expected, PPCFunc* actual, PPCContext ctx, const char* name) {
  const Memory initial = memory;
  const auto left = Run(expected, ctx, initial);
  const auto right = Run(actual, ctx, initial);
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
  Check(left.ctx.f31.u64 == right.ctx.f31.u64 && right.ctx.f31.u64 == ctx.f31.u64, "f31 differs");
  Check(left.ctx.lr == right.ctx.lr && right.ctx.lr == ctx.lr, "return address differs");
  Check(Preserved(left.ctx) == Preserved(right.ctx) && Preserved(right.ctx) == Preserved(ctx),
        "callee-saved register differs");
}
PPCContext Reset() {
  memory.clear(); bounds_results.clear(); events.clear();
  current_origin = {};
  replace_override = shrink_count = expand_count = shrink_list = false;
  Store<uint32_t>(0x831C2200, 0x8000);
  Store<uint32_t>(0x831C2F0C, 0);
  Store<uint32_t>(0x831C2F54, 0);
  Store<uint8_t>(0x831C2F52, 0);
  Store<uint32_t>(0x400C, 0);
  Store<uint32_t>(0x4010, 0x7000);
  Store<uint16_t>(0x401A, 3);
  Store<uint32_t>(0x4508, 0x7100);
  for (uint32_t index = 0; index < 3; ++index) {
    Store<uint16_t>(0x7000 + index * 2, uint16_t(index));
    Store<uint32_t>(0x7100 + index * 4, 0x6000 + index * 256);
    Store<uint8_t>(0x6009 + index * 256, 2);
    Store<uint16_t>(0x600E + index * 256, 7);
  }
  Store<uint8_t>(0x6309, 2); Store<uint8_t>(0x630B, 0);
  Store<uint8_t>(0x6409, 3); Store<uint8_t>(0x640B, 0);
  PPCContext ctx{};
  ctx.r1.u64 = 0x10000; ctx.lr = 0xCAFEBABE;
  ctx.r3.u64 = 0x4000; ctx.r4.u64 = 0x4500; ctx.r5.u64 = 2; ctx.r6.u64 = 1;
  ctx.r18.u64 = 18; ctx.r19.u64 = 19; ctx.r24.u64 = 24; ctx.r31.u64 = 31;
  return ctx;
}

void ModelCases() {
  auto ctx = Reset();
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "adjacent material cleanup");
  ctx = Reset(); Store<uint16_t>(0x610E, 8);
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "different material groups");
  ctx = Reset(); Store<uint8_t>(0x6109, 3);
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "rejected middle bucket");
  ctx = Reset(); Store<uint16_t>(0x401A, 0);
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "empty model");
  ctx = Reset(); Store<uint32_t>(0x400C, 0x7200); Store<uint8_t>(0x831C2F52, 1); bounds_results = {0};
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "whole model visibility rejection");
  ctx = Reset(); Store<uint32_t>(0x400C, 0x7200); Store<uint8_t>(0x831C2F52, 1); bounds_results = {2};
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "whole model visibility acceptance");
  for (const auto& results : std::vector<std::vector<uint32_t>>{{1, 1, 0, 1}, {1, 0, 1, 0}, {1, 0, 0, 0}, {1, 1, 1, 1}}) {
    ctx = Reset(); Store<uint32_t>(0x400C, 0x7200); Store<uint8_t>(0x831C2F52, 1); bounds_results = results;
    Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "visibility lookahead and cleanup");
  }
  ctx = Reset(); Store<uint32_t>(0x400C, 0x7200); Store<uint8_t>(0x831C2F52, 1);
  Store<uint16_t>(0x401A, 1); bounds_results = {1};
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "single geometry visibility mode");
  ctx = Reset(); Store<uint32_t>(0x831C2F54, 0x6300);
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "material override");
  ctx = Reset(); Store<uint32_t>(0x831C2F54, 0x6300); Store<uint8_t>(0x630B, 1); Store<uint8_t>(0x6109, 3);
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "override uses original buckets");
  ctx = Reset(); Store<uint32_t>(0x831C2F54, 0x6300); replace_override = true;
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "mutable override retains initial bucket");
  ctx = Reset(); Store<uint32_t>(0x831C2F0C, 0xA000);
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "custom collector bookkeeping");
  ctx = Reset(); shrink_count = true;
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "live count shrinks");
  ctx = Reset(); Store<uint16_t>(0x401A, 2); expand_count = true;
  Compare(ReferenceModel, scene_models::RigidModelBody, ctx, "live count expands");
  ctx = Reset(); current_origin = {};
  Compare(ReferenceModel, scene_models::RigidModel, ctx, "unattributed rigid model");
}
void DrawableCases() {
  for (uint32_t flags : {0u, 2u}) {
    auto ctx = Reset();
    ctx.r5.u64 = 0x4800; ctx.r6.u64 = 2; ctx.r7.u64 = 1; ctx.r8.u64 = 0x7400;
    Store<uint32_t>(0x4034, 0x5000); Store<uint32_t>(0x5000, 0x5100); Store<uint16_t>(0x5004, 3);
    Store<uint32_t>(0x5100, 0x5200); Store<uint32_t>(0x5104, 0); Store<uint32_t>(0x5108, 0x5300);
    Store<uint32_t>(0x7400, 0x7500); Store<uint32_t>(0x7500, flags);
    Compare(ReferenceDrawable, scene_models::RigidDrawableBody, ctx, "LOD visibility and null models");
    shrink_list = true;
    Compare(ReferenceDrawable, scene_models::RigidDrawableBody, ctx, "live drawable count");
  }
  auto ctx = Reset();
  ctx.r5.u64 = 0x4800; ctx.r6.u64 = 2; ctx.r7.u64 = 1; ctx.r8.u64 = 0;
  Store<uint32_t>(0x4034, 0x5000); Store<uint32_t>(0x5000, 0x5100); Store<uint16_t>(0x5004, 0);
  Compare(ReferenceDrawable, scene_models::RigidDrawableBody, ctx, "empty list still updates world");
  current_origin = {};
  Compare(ReferenceDrawable, scene_models::RigidDrawable, ctx, "unattributed drawable falls back once");
}

PPCContext ResetPosedModel() {
  auto ctx = Reset();
  ctx.r5.u64 = 0x7600; ctx.r6.u64 = 2; ctx.r7.u64 = 1;
  return ctx;
}
void PosedModelCases() {
  auto ctx = ResetPosedModel();
  Compare(ReferencePosedModel, scene_models::PosedModelBody, ctx, "posed adjacent material cleanup");
  ctx = ResetPosedModel(); Store<uint16_t>(0x610E, 8);
  Compare(ReferencePosedModel, scene_models::PosedModelBody, ctx, "posed different material groups");
  ctx = ResetPosedModel(); Store<uint8_t>(0x6109, 3);
  Compare(ReferencePosedModel, scene_models::PosedModelBody, ctx, "posed rejected middle bucket");
  ctx = ResetPosedModel(); Store<uint16_t>(0x401A, 0);
  Compare(ReferencePosedModel, scene_models::PosedModelBody, ctx, "empty posed model");
  ctx = ResetPosedModel(); Store<uint32_t>(0x831C2F54, 0x6300);
  Compare(ReferencePosedModel, scene_models::PosedModelBody, ctx, "posed material override");
  ctx = ResetPosedModel(); Store<uint32_t>(0x831C2F54, 0x6300); Store<uint8_t>(0x630B, 1); Store<uint8_t>(0x6109, 3);
  Compare(ReferencePosedModel, scene_models::PosedModelBody, ctx, "posed override uses original buckets");
  ctx = ResetPosedModel(); Store<uint32_t>(0x831C2F54, 0x6300); replace_override = true;
  Compare(ReferencePosedModel, scene_models::PosedModelBody, ctx, "posed mutable override retains initial bucket");
  ctx = ResetPosedModel(); shrink_count = true;
  Compare(ReferencePosedModel, scene_models::PosedModelBody, ctx, "live posed count shrinks");
  ctx = ResetPosedModel(); Store<uint16_t>(0x401A, 2); expand_count = true;
  Compare(ReferencePosedModel, scene_models::PosedModelBody, ctx, "live posed count expands");
  ctx = ResetPosedModel();
  Compare(ReferencePosedModel, scene_models::PosedModel, ctx, "unattributed posed model");
  current_origin.command_generation = current_origin.execution = 1;
  current_origin.producer.owner = {0x8000, 2};
  Compare(ReferencePosedModel, scene_models::PosedModel, ctx, "attributed posed model executes native once");
}
PPCContext ResetPosedDrawable() {
  auto ctx = Reset();
  ctx.r5.u64 = 0x4800; ctx.r6.u64 = 0x7600; ctx.r7.u64 = 2; ctx.r8.u64 = 1; ctx.r9.u64 = 0;
  Store<uint32_t>(0x4034, 0x5000); Store<uint32_t>(0x5000, 0x5100); Store<uint16_t>(0x5004, 4);
  Store<uint32_t>(0x5100, 0x5200); Store<uint32_t>(0x5104, 0x5300);
  Store<uint32_t>(0x5108, 0x5400); Store<uint32_t>(0x510C, 0x5500);
  for (uint32_t model : {0x5200, 0x5300, 0x5400, 0x5500}) {
    Store<uint8_t>(model + 23, 1); Store<uint8_t>(model + 25, 1);
  }
  // Exact float encodings and fixture offsets computed with Python.
  constexpr std::array<uint32_t, 16> world{
      0x40000000, 0x3e800000, 0xbf400000, 0x00000000,
      0x3f800000, 0x40400000, 0x3e000000, 0x00000000,
      0xbf000000, 0x3f800000, 0x3f400000, 0x00000000,
      0x40800000, 0xc0000000, 0x40c00000, 0x3f800000};
  for (size_t word = 0; word < world.size(); ++word)
    Store<uint32_t>(0x4800 + uint32_t(word) * sizeof(uint32_t), world[word]);
  Store<uint32_t>(0x7610, 0x40800000); Store<uint32_t>(0x7614, 0xc0000000);
  Store<uint32_t>(0x7618, 0x40c00000); Store<uint32_t>(0x761C, 0x3f800000);
  Store<uint32_t>(0x82000D48, 0x3f800000); Store<uint32_t>(0x82000A34, 0);
  Store<uint32_t>(0xFEFC, 0xCCCCCCCC); Store<uint32_t>(0xFF0C, 0xDDDDDDDD);
  Store<uint32_t>(0xFF1C, 0xEEEEEEEE);
  return ctx;
}
void PosedDrawableCases() {
  auto ctx = ResetPosedDrawable();
  Compare(ReferencePosedDrawable, scene_models::PosedDrawableBody, ctx, "posed world installed once for adjacent skins");
  ctx = ResetPosedDrawable(); ctx.r5.u64 = 0;
  Compare(ReferencePosedDrawable, scene_models::PosedDrawableBody, ctx, "null world preserves stack w and pose translation");
  for (bool supplied_world : {false, true}) {
    ctx = ResetPosedDrawable(); if (!supplied_world) ctx.r5.u64 = 0;
    Store<uint8_t>(0x5319, 0); Store<uint8_t>(0x5419, 0);
    Compare(ReferencePosedDrawable, scene_models::PosedDrawableBody, ctx, "skin rigid attachment transition and cached bone");
    Store<uint8_t>(0x5417, 2);
    Compare(ReferencePosedDrawable, scene_models::PosedDrawableBody, ctx, "different attachment bone composes world");
  }
  ctx = ResetPosedDrawable(); Store<uint8_t>(0x5219, 0); Store<uint8_t>(0x5319, 0);
  Store<uint8_t>(0x5419, 0); Store<uint8_t>(0x5519, 0);
  Compare(ReferencePosedDrawable, scene_models::PosedDrawableBody, ctx, "rigid attachments share bone transform");
  ctx = ResetPosedDrawable(); ctx.r9.u64 = 0x7400; Store<uint32_t>(0x7400, 0x7500);
  for (uint32_t flags : {0u, 1u, 2u, 4u, 8u, 15u}) {
    Store<uint32_t>(0x7500, flags);
    Compare(ReferencePosedDrawable, scene_models::PosedDrawableBody, ctx, "per model posed visibility");
  }
  ctx = ResetPosedDrawable(); Store<uint32_t>(0x5104, 0);
  Compare(ReferencePosedDrawable, scene_models::PosedDrawableBody, ctx, "posed null model");
  shrink_list = true;
  Compare(ReferencePosedDrawable, scene_models::PosedDrawableBody, ctx, "live posed drawable count");
  ctx = ResetPosedDrawable(); Store<uint16_t>(0x5004, 0);
  Compare(ReferencePosedDrawable, scene_models::PosedDrawableBody, ctx, "empty posed drawable still writes transient root");
  ctx = ResetPosedDrawable();
  Compare(ReferencePosedDrawable, scene_models::PosedDrawable, ctx, "unattributed posed drawable");
  current_origin.command_generation = current_origin.execution = 1;
  current_origin.producer.owner = {0x8000, 2};
  Compare(ReferencePosedDrawable, scene_models::PosedDrawable, ctx, "attributed posed drawable executes native once");
}
void FilteredCases() {
  for (auto filter : {UINT32_MAX, 0u, 3u, 6u}) for (uint32_t modes = 0; modes <= 3; ++modes)
    for (bool world : {false, true}) {
      auto ctx = ResetPosedDrawable();
      ctx.r3.u64 = 0x4000; ctx.r4.u64 = world ? 0x4800 : 0;
      ctx.r5.u64 = 0x7600; ctx.r6.u64 = 1; ctx.r7.u64 = modes; ctx.r8.u64 = filter;
      Store<uint32_t>(0x4044, 0x5000);
      Store<uint32_t>(0x4008, 0x6100); Store<uint32_t>(0x6108, 0x6800);
      Store<uint32_t>(0x6800, 0x6900); Store<uint32_t>(0x6804, 0x6A00);
      Store<uint8_t>(0x6909, 3); Store<uint8_t>(0x6A09, 6);
      for (uint32_t i = 0; i < 4; ++i) {
        const uint32_t model = 0x5200 + i * 256;
        Store<uint32_t>(0x5100 + i * 4, model);
        Store<uint16_t>(model + 26, 3); Store<uint8_t>(model + 23, i & 1);
        Store<uint8_t>(model + 25, i & 1); Store<uint32_t>(model + 16, 0x6700);
      }
      Store<uint16_t>(0x6700, 0); Store<uint16_t>(0x6702, 1); Store<uint16_t>(0x6704, 0);
      Compare(ReferenceFilteredDrawable, scene_models::FilteredDrawableBody, ctx, "filtered drawable order and transforms");
    }
}

void SkinCases() {
  for (uint32_t count : {0u,1u,5u,64u}) for (uint32_t method : {0x828E7000u,0x12345678u}) {
    auto ctx = Reset();
    ctx.r3.u64 = 0x7000; ctx.r4.u64 = 0x20000;
    Store<uint16_t>(0x703E,count); Store<uint32_t>(0x7038,0x8000);
    Store<uint32_t>(0x7000,0x8100); Store<uint32_t>(0x8108,method);
    for (uint32_t i = 0; i < count; ++i) Store<uint16_t>(0x8000 + 2*i, uint16_t((i+3)%7));
    for (uint32_t i = 0; i < 7*48; ++i) Store<uint8_t>(0x20020 + i, uint8_t(i*37));
    Compare(ReferenceSkin, scene_skin::Draw, ctx, "resolved skin remap");
  }
}
void PhaseCases() {
  phase_fixture=true;
  for (bool prepare : {false,true}) for (bool mutate : {false,true})
    for (uint32_t count : {0u,1u,3u}) for (uint32_t flags=0;flags<16;++flags) {
      auto ctx=Reset();
      mutate_phases=mutate; allocate_dc=flags&1;
      ctx.r3.u64=0x40000;
      Store<uint32_t>(0x40000+52,0x40100);
      Store<uint16_t>(0x40000+56,count);
      for (uint32_t i=0;i<4;++i) {
        const uint32_t phase=0x41000+i*0x1000;
        const uint32_t slot=(!prepare && i==2 && !(flags&2)) ? 0 : phase;
        Store<uint32_t>(0x40100+i*4,slot); Store<uint32_t>(0x40200+i*4,i==1?0x44000:slot);
        Store<uint32_t>(phase,0x48000); Store<uint32_t>(phase+8,i==0?17:i==2?33:31);
        Store<uint32_t>(phase+2344,i); Store<uint8_t>(phase+25,(flags&2)?0x80:0);
        Store<uint8_t>(phase+27,0xFF); Store<uint32_t>(phase+52,i);
      }
      Store<uint32_t>(0x48000+28,0x82987650); Store<uint32_t>(0x48000+36,0x82987660);
      Store<uint8_t>(0x82A93172,1); Store<uint8_t>(0x82A93174,flags&4);
      Store<uint8_t>(0x83032952,flags&8); Store<uint32_t>(0x82BEF9B0,19);
      Store<uint32_t>(0x82A925F0,0xFFFFFFFF); Store<uint32_t>(0x5504,0x88223776);
      if (prepare) Compare(ReferencePreparePhases,scene_phases::Prepare,ctx,"phase preparation");
      else Compare(ReferenceEmitPhases,scene_phases::Emit,ctx,"phase emission");
    }
  for (bool gbuffer : {false, true}) for (bool mutate : {false, true})
    for (uint32_t mask = 0; mask < 64; ++mask) {
      auto ctx = Reset();
      const uint32_t phase = 0x41000;
      ctx.r3.u64 = phase;
      mutate_phases = mutate;
      allocate_dc = (mask & 32) != 0;
      Store<uint32_t>(phase, 0x48000);
      Store<uint32_t>(phase + 8, 31);
      Store<uint8_t>(phase + 28, (mask & 16) != 0);
      Store<uint32_t>(0x48000 + 32, 0x82800008);
      Store<uint32_t>(0x48000 + 36, 0x8280000C);
      Store<uint32_t>(0x5600 + 8, 0x82800010);
      for (uint32_t slot = 0; slot < 4; ++slot) {
        const uint32_t field = phase + 2192 + slot * 16;
        Store<uint32_t>(field, mask & (1u << slot) ? 0xCC00 + slot : 0);
        Store<uint32_t>(field + 8, slot % 2 ? 0xDD00 + slot : 0);
      }
      Store<uint32_t>(0x82A925F0, 0xFFFFFFFF);
      if (gbuffer) Compare(ReferenceGBufferPhase, scene_phases::Build<true>, ctx, "G-buffer phase command construction");
      else Compare(ReferenceBasePhase, scene_phases::Build<false>, ctx, "base phase command construction");
    }
  phase_fixture=false; mutate_phases=false;
}
void VisibilityCases() {
  phase_fixture = true;
  for (int count : {-1, 0, 3}) for (unsigned flags = 0; flags < 128; ++flags) {
    auto ctx = Reset();
    mutate_phases = (flags & 1) != 0;
    ctx.r3.u64 = 0x40100; ctx.r4.s64 = count; ctx.f31.f64 = -13.0;
    for (uint32_t i = 0; i < 3; ++i) {
      const auto phase = 0x41000 + i * 0x1000;
      Store<uint32_t>(0x40100 + i * 4, phase);
      Store<uint32_t>(phase, 0x48000); Store<uint32_t>(phase + 8, i == 0 ? 37 : i == 1 ? 31 : 17);
      Store<uint32_t>(phase + 2344, (flags & 4) ? 63 + i : i);
      Store<uint32_t>(phase + 2312, std::bit_cast<uint32_t>((flags & 8) ? 2.f : 0.f));
    }
    Store<uint32_t>(0x48000 + 36, 0x82800024);
    Store<uint32_t>(0x82000D68, std::bit_cast<uint32_t>(1.f));
    Store<uint8_t>(0x82B7436A, flags == 127); Store<uint8_t>(0x82B742FB, flags & 4);
    Store<uint8_t>(0x82B742F0, flags & 2); Store<uint32_t>(0x82A931A8, 3);
    Store<uint8_t>(0x82B98460, flags & 16); Store<uint8_t>(0x82B98461, flags & 32);
    Store<uint8_t>(0x82A93173, flags & 64); Store<uint8_t>(0x82A93175, flags & 8);
    Store<uint32_t>(0x82B307A0, flags & 1);
    for (const auto& grid : {scene_visibility::kExterior, scene_visibility::kInterior}) {
      Store<uint32_t>(grid.address + 4, UINT32_MAX);
      Store<uint32_t>(grid.address + grid.row_begin, UINT32_MAX);
      Store<uint32_t>(grid.address + grid.row_end, 2);
      for (uint32_t i = 0; i < 4; ++i) {
        Store<uint32_t>(grid.address + grid.first_column + i * 4, i == 0 ? -5 : i);
        Store<uint32_t>(grid.address + grid.last_column + i * 4, i == 2 ? -10 : 34);
      }
    }
    Compare(ReferenceVisibility, scene_visibility::Dispatch, ctx, "visibility masks and spatial jobs");
  }
  phase_fixture = mutate_phases = false;
}

void ScheduleCases() {
  auto ctx = Reset();
  for (uint32_t mode : {0u, 2u, 4u, 8u, UINT32_MAX}) {
    for (uint32_t low = 0; low < 32; ++low) for (uint32_t high = 0; high < 16; ++high) {
      ctx.r3.u64 = 31; ctx.r4.u64 = low | ((high & 3) << 8) | ((high & 12) << 9); ctx.r5.u64 = mode;
      for (uint32_t variation = 0; variation < (mode == 4 ? 4u : 1u); ++variation) {
        Store<uint8_t>(0x82B7430A, variation & 1);
        Store<uint8_t>(0x82A93198, variation >> 1);
        mutate_schedule = variation == 3;
        Compare(ReferenceSchedule, scene_schedule::Schedule, ctx, "scene bucket schedule");
      }
    }
  }
  mutate_schedule = false;
  Store<uint32_t>(0x82FEFDE4, 0x7000); Store<uint32_t>(0x7000, 0x7100);
  Store<uint32_t>(0x7100 + 40, 0x7200);
  for (bool allocation : {false, true}) for (uint32_t pass : {0u, 4u, 8u, 16u, 32u})
    for (uint32_t category = 0; category < 6; ++category) for (uint32_t filter : {0u, 1u, 4u}) {
      allocate_dc = allocation;
      ctx.r3.u64 = 17; ctx.r4.u64 = 3; ctx.r5.u64 = category; ctx.r6.u64 = pass; ctx.r7.u64 = filter;
      Compare(ReferenceBucket, scene_schedule::Bucket, ctx, "scene bucket construction");
    }
}
void NativeList(PPCContext& ctx, uint8_t* base) {
  scene_list::Execute(ctx, base, [&](uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {
    EntityCallback(ctx, ctx.ctr.u32);
  });
}
void ListCases() {
  list_fixture = true;
  for (unsigned scenario = 0; scenario != 6; ++scenario) {
    auto ctx = Reset();
    ctx.r3.u64 = 0x9000; ctx.r4.u64 = 16; ctx.r5.u64 = 2; ctx.r6.u64 = scenario;
    Store<uint32_t>(0x9000, 0xA000); Store<uint32_t>(0x9004, 0xB000);
    Store<uint8_t>(0x9008, scenario == 5);
    Store<uint32_t>(0x9010, 0);
    Store<uint32_t>(0xC004, 0x821BB6D8); Store<uint32_t>(0xD004, 0x821BB638);
    for (uint32_t page : {0xA000u, 0xB000u}) {
      Store<uint32_t>(page + 16, 0xC000);
      Store<uint32_t>(page + 20, (1u << 18) | (16u << 3));
      Store<uint32_t>(page + 32, 0xD000);
      Store<uint32_t>(page + 36, (2u << 18) | (16u << 3));
    }
    Compare(ReferenceSceneList, NativeList, ctx, "deferred command-list execution");
  }
  list_fixture = false;
}
void EntityCases() {
  for (int link : {0, 1, 2, 3}) for (bool forced : {false, true})
    for (int mode : {0, 2}) for (float x : {0.f, 0.5f, -2.25f}) {
      auto ctx = Reset();
      force_extended = forced;
      ctx.r3.u64 = 0x7100;
      ctx.f31.f64 = -92.5;
      Store<uint16_t>(0x7130, 3);
      Store<uint32_t>(0x82B3A1AC, link ? 0x8100 : 0);
      Store<uint32_t>(0x8108, link == 1 ? 0x8200 : 0);
      Store<uint32_t>(0x8200 + 180, 0x8300);
      Store<uint32_t>(0x810C, link == 2 ? 0x8400 : 0);
      Store<uint32_t>(0x8400, 0x8300);
      Store<uint32_t>(0x8300, 0x8500);
      Store<uint32_t>(0x8500 + 32, 0x8600);
      Store<uint32_t>(0x8500 + 44, 0x8700);
      Store<uint8_t>(0x7132, 128); Store<uint8_t>(0x7133, 211);
      Store<uint8_t>(0x7134, 3); Store<uint8_t>(0x7135, 23); Store<uint8_t>(0x7136, mode);
      Store<uint32_t>(0x820BEF94, 0x3B808081);
      Store<uint64_t>(0x820BED20, std::bit_cast<uint64_t>(0.5));
      Store<uint64_t>(0x820BED18, std::bit_cast<uint64_t>(1.0));
      for (size_t i = 0; i < 4; ++i) {
        Store<uint32_t>(0x7110 + i * sizeof(float), std::bit_cast<uint32_t>(x * float(i + 1)));
        Store<uint32_t>(0x7120 + i * sizeof(float), std::bit_cast<uint32_t>(float(i + 5)));
      }
      Compare(ReferenceEntity, scene_models::DrawEntityBody, ctx, "deferred entity execution");
    }
}

void ScreenVertexCases() {
  auto c = Reset();
  constexpr uint32_t data = 0x48000;
  Store<uint32_t>(0x831C2D28, data);
  Store<uint32_t>(0x831C2D38, 4);
  Store<uint32_t>(0x831C2D3C, 0);
  gta4::scene_producer::ScreenVertices vertices;
  for (size_t i = 0; i < vertices.vertices.size(); ++i) {
    c.f1.f64 = -0.0; c.f2.f64 = 17.25 * i; c.f3.f64 = -1.375;
    c.f4.f64 = 0.125; c.f5.f64 = -153.8333; c.f6.f64 = 1.0;
    c.f7.f64 = 0.33; c.f8.f64 = 1.0 - c.f2.f64;
    c.r9.u32 = 0xB7294A73u + uint32_t(i);
    vertices.Set(i, c);
    sub_828C2290(c, nullptr);
  }
  const auto bytes = vertices.Bytes();
  for (size_t i = 0; i < bytes.size(); ++i)
    Check(bytes[i] == Load<uint8_t>(data + uint32_t(i)), "native HUD vertex differs from RAGE");
  Check(Load<uint32_t>(0x831C2D28) == data + bytes.size(), "RAGE screen strip extent");
}

void ClearPassCases() {
  constexpr uint32_t device=0x48000;
  for(bool rectangular:{false,true}) for(uint32_t enables=0;enables<8;++enables)
    for(bool reverse:{false,true}) for(bool force_forward:{false,true}) {
      auto c=Reset(); const auto color=0xB317A456u;
      Store<uint32_t>(kDeferredDeviceGlobal,device);
      Store<uint32_t>(0x82B0B494,reverse?0x1A220197u:0);
      Store<uint8_t>(0x82B0B469,force_forward);
      Store<uint32_t>(0x82000D48,std::bit_cast<uint32_t>(1.f));
      for(size_t i=0;i<4;++i){Store<uint32_t>(0x820B0760+i*4,0x47008081);Store<uint32_t>(0x820B0770+i*4,0xC7008081);}
      c.f1.f64=0.375;
      if(rectangular) {
        c.r3.s64=-15;c.r4.u64=31;c.r5.u64=73;c.r6.u64=7;c.r8.u64=color;
        c.r7.u64=enables&1;c.r9.u64=enables&2;Store<uint8_t>(c.r1.u32+87,enables&4);Store<uint32_t>(c.r1.u32+92,0x43);
      }else{
        c.r3.u64=enables&1;c.r5.u64=enables&2;c.r7.u64=enables&4;c.r4.u64=color;c.r8.u64=0x43;
      }
      const auto request=scene_clear::Read(c,nullptr,rectangular);
      const auto left=Run(rectangular?ReferenceRectangleClear:ReferenceFullClear,c,memory);
      std::vector<uint32_t> args{request.device,request.flags,request.stencil,std::bit_cast<uint32_t>(float(request.depth))};
      if(request.rectangle){const auto& r=*request.rectangle;args.insert(args.end(),{uint32_t(r.left),uint32_t(r.top),uint32_t(r.right),uint32_t(r.bottom)});}
      args.insert(args.end(),request.color.begin(),request.color.end());
      Check(left.calls.size()==1 && left.calls[0].args==args,"RAGE clear arguments and linear color conversion");
    }
}

void TargetResolveCases() {
  constexpr uint32_t wrapper=0x48000,clear=0x49000;
  for(auto type:{0u,2u,5u,7u}) for (bool options:{false,true}) for(auto faces:{0u,1u,4u})
    for(bool inverted:{false,true}) for(bool texture:{false,true}) {
      auto c=Reset();c.r3.u64=wrapper;c.r4.u64=options?clear:0;c.r5.u64=2;c.r6.u64=3;
      Store<uint32_t>(wrapper+20,type);Store<uint32_t>(wrapper+40,faces);
      Store<uint32_t>(wrapper+68,6);Store<uint32_t>(wrapper+72,texture?0x1234:0);
      Store<uint16_t>(wrapper+52,157);Store<uint16_t>(wrapper+54,83);
      Store<uint32_t>(wrapper+24,0x4a000);Store<uint32_t>(wrapper+32,0x4a100);
      Store<uint32_t>(0x4a00c,0x4b000);Store<uint32_t>(0x4a10c,0x4b100);
      Store<uint32_t>(0x4b00c,29);Store<uint32_t>(0x4b010,17);
      Store<uint32_t>(0x4b10c,uint32_t(-7));Store<uint32_t>(0x4b110,13);
      Store<uint32_t>(0x82B0D790,19);Store<uint32_t>(kDeferredDeviceGlobal,0x60000);
      Store<uint32_t>(0x82000D48,std::bit_cast<uint32_t>(1.f));
      Store<uint32_t>(0x820BEF94,std::bit_cast<uint32_t>(1.f/255.f));
      Store<uint32_t>(0x82B0B494,inverted?0x1A220197u:0);
      Store<uint32_t>(clear,std::bit_cast<uint32_t>(0.375f));Store<uint32_t>(clear+8,0xC9317AE5);
      Store<uint32_t>(clear+12,33);Store<uint32_t>(clear+16,49);Store<uint8_t>(clear+20,2);Store<uint8_t>(clear+21,4);
      auto expected=Run(ReferenceTargetResolve,c,memory);
      auto pass=scene_target::Evaluate(nullptr,wrapper,c.r4.u32,c.r5.u32,c.r6.u32);
      Check(bool(pass)==!expected.calls.empty(),"render-target resolve presence");
      if(pass)Check(expected.calls.front().args==ResolveFields(pass->device,pass->flags,pass->extent,
        pass->texture,pass->point,0,pass->slice,pass->color,pass->depth,pass->stencil,pass->caller),
        "RAGE target wrapper resolve differs from PPC");
    }
}

void DispatchCases() {
  constexpr uint32_t phase=0x48000;
  for(bool allocate:{false,true}) for(bool active:{false,true}) {
    auto ctx=Reset(); ctx.r3.u64=phase; allocate_dc=allocate;
    Store<uint32_t>(phase+2344,active?6:UINT32_MAX);
    Store<uint32_t>(phase+2356,0x49a00); Store<uint32_t>(0x49a00+2344,123);
    Store<uint8_t>(phase+2352,active); Store<uint8_t>(phase+176,allocate);
    Store<uint32_t>(scene_phases::kCommandSerial,UINT32_MAX);
    Store<uint32_t>(0x5504,0xB3456789);
    Compare(ReferenceGBufferDispatch,scene_phases::SceneToGBuffer,ctx,"G-buffer scene dispatch");
    Compare(ReferenceDrawScenePrepare,scene_phases::PrepareDrawScene,ctx,"DrawScene visibility ownership");
  }
}

void FullscreenCases() {
  constexpr uint32_t owner=0x48000,target=0x48100,factory=0x48200,tls=0x48300,vertex=0x49000;
  for(bool offscreen:{false,true}) for(bool nested:{false,true}) for(bool allocate:{false,true})
    for(int32_t width:{0,-7,1920}) {
      auto ctx=Reset(); ctx.r3.u64=owner; ctx.r4.u64=offscreen?target:0;ctx.r5.u64=17;ctx.r6.u64=9;
      fullscreen_fixture=true;
      Store<uint32_t>(ctx.r13.u32,tls);Store<uint32_t>(tls+1708,nested);
      Store<uint32_t>(scene_fullscreen::kFactory,factory);Store<uint32_t>(factory,0x4a000);Store<uint32_t>(target,0x4a100);
      Store<uint32_t>(target+4,width);Store<uint32_t>(target+8,713);Store<uint32_t>(0x82B0B454,width);Store<uint32_t>(0x82B0B460,571);
      Store<uint32_t>(0x831C2D28,allocate?vertex:0);Store<uint32_t>(0x831C2D38,3);Store<uint32_t>(0x831C2D3C,21);
      Store<uint32_t>(owner+108,0x4b200);Store<uint32_t>(0x82000D48,std::bit_cast<uint32_t>(1.f));
      Store<uint32_t>(0x82000D74,std::bit_cast<uint32_t>(.5f));Store<uint32_t>(0x820BECF4,std::bit_cast<uint32_t>(-1.f));
      const auto initial=memory; const auto expected=Run(ReferenceFullscreen,ctx,initial);
      const auto actual=Run([](PPCContext& c,uint8_t* b) {
        scene_fullscreen::Render(c,b,[](PPCContext& c,uint8_t* b,uint32_t,uint32_t,uint32_t,uint32_t) { sub_828CD4B0(c,b); });
      },ctx,initial);
      Check(expected.calls==actual.calls,"fullscreen material and target callbacks");
      // The replaced three-corner vertex helper owns only its transient stack frame.
      for(const auto& [address,block]:expected.bytes) {
        if(address>=ctx.r1.u32-512 && address<ctx.r1.u32) continue;
        Check(actual.bytes.contains(address) && actual.bytes.at(address)==block,"fullscreen vertex or title-state bytes");
      }
      Check(actual.ctx.r3.u64==expected.ctx.r3.u64 && actual.ctx.lr==ctx.lr && actual.ctx.r1.u64==ctx.r1.u64 &&
            Preserved(actual.ctx)==Preserved(ctx) && actual.ctx.f31.u64==ctx.f31.u64 && actual.ctx.f30.u64==ctx.f30.u64,
            "fullscreen material ABI");
      fullscreen_fixture=false;
    }
}

void DeferredBeginCases() {
  constexpr uint32_t device = 0x18000;
  for (uint32_t control : {0u, 1u, 4u, 8u, 16u, 255u})
    for (bool depth_forward : {false, true})
      for (bool initial_clear : {false, true}) {
        auto ctx = Reset();
        Store<uint32_t>(kDeferredDeviceGlobal, device);
        Store<uint32_t>(kDeferredWidthGlobal, 1279); Store<uint32_t>(kDeferredHeightGlobal, 719);
        Store<uint32_t>(0x82000D48, std::bit_cast<uint32_t>(1.f));
        Store<uint8_t>(Load<uint32_t>(0x831C2200), depth_forward);
        Store<uint8_t>(device+10940, control); Store<uint8_t>(device+10943, initial_clear ? 0 : 32);
        Store<uint8_t>(device+12179, depth_forward);
        Store<uint32_t>(device+48,0x31000); Store<uint32_t>(device+56,0x32000);
        Store<uint32_t>(device+13360,0x34100); Store<uint32_t>(device+13364,0x35000);
        for (uint32_t i=0;i<5;++i) Store<uint32_t>(device+12432+i*4, (i || depth_forward) ? 10+i : 0);
        for (uint32_t i=0;i<11;++i) Store<uint32_t>(device+12640+i*4, i*3);
        Store<uint32_t>(device+13224,90);Store<uint32_t>(device+13228,UINT32_MAX);
        const auto initial=memory;
        auto expected=Run(ReferenceDeferredBegin,ctx,initial);
        const auto actual=Run(scene_deferred::Begin,ctx,initial);
        std::erase_if(expected.calls,[](const auto& event){return event.name=="matrix";});
        Check(expected.calls==actual.calls,"deferred clear, views and pass entry order");
        memory=expected.bytes;
        std::vector<uint32_t> expected_state;
        for(uint32_t offset=10272;offset<13232;offset+=4) expected_state.push_back(Load<uint32_t>(device+offset));
        memory=actual.bytes;
        for(size_t i=0;i<expected_state.size();++i)
          Check(Load<uint32_t>(device+10272+i*sizeof(uint32_t))==expected_state[i],"deferred logical device state");
        Check(actual.ctx.lr==ctx.lr && actual.ctx.r1.u64==ctx.r1.u64 &&
              actual.ctx.r3.u64==expected.ctx.r3.u64 && actual.ctx.f31.u64==ctx.f31.u64 &&
              Preserved(actual.ctx)==Preserved(ctx),"deferred caller ABI");
      }
}

}  // namespace

int main() {
  ScreenVertexCases(); ClearPassCases(); TargetResolveCases(); FullscreenCases(); DispatchCases(); DeferredBeginCases(); VisibilityCases(); PhaseCases(); SkinCases(); ScheduleCases(); ListCases(); EntityCases(); FilteredCases(); ModelCases(); DrawableCases(); PosedModelCases(); PosedDrawableCases();
  std::puts("scene model traversal matches authoritative generated PPC");
}
