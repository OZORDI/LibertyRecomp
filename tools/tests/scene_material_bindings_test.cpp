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
  for (size_t i = 0; i < sizeof(T); ++i) {
    const auto it = memory.find(address + uint32_t(i));
    result = T((result << 8) | (it == memory.end() ? 0 : it->second));
  }
  return result;
}
template <typename T> void Store(uint32_t address, T value) {
  for (size_t i = 0; i < sizeof(T); ++i)
    memory[address + uint32_t(i)] = uint8_t(value >> ((sizeof(T) - i - 1) * 8));
}
uint32_t LoadU32(uint8_t*, uint32_t address) { return Load<uint32_t>(address); }
uint8_t LoadU8(uint8_t*, uint32_t address) { return Load<uint8_t>(address); }
constexpr uint32_t kPass=0x4000, kVertexTable=0x5000, kPixelTable=0x6000;
constexpr uint32_t kValues=0x7000, kDefinitions=0x8000;
constexpr uint32_t kSourceA=0x30000, kSourceB=0x38000;
constexpr uint32_t kOverridesA=0x40000, kOverridesB=0x48000;
constexpr uint32_t kDefinitionsA=0x50000, kDefinitionsB=0x58000;
constexpr uint32_t kMapA=0x60000, kMapB=0x61000, kPixelMap=0x62000;
constexpr uint32_t kStateA=0x70000, kStateB=0x71000;
enum Mutation : uint32_t {
  kStateList=1u<<0, kBindCount=1u<<1, kParameterMap=1u<<2,
  kParameterSources=1u<<3, kLoopCount=1u<<4, kPixelSelection=1u<<5
};
uint32_t mutation=0, selected_override=0;
size_t parameter_calls=0, state_calls=0, comparisons=0;
bool native_stages=false, reject_read=false;
gta4::scene_identity::Resolved origin;
struct Event {
  std::string name;
  std::vector<uint64_t> args;
  uint32_t stack=0, return_address=0;
  bool operator==(const Event&) const = default;
};
std::vector<Event> events;
void Check(bool value, const char* reason) {
  if (!value) { std::fprintf(stderr,"scene binding failure: %s\n",reason); std::abort(); }
}
void Record(const char* name, PPCContext& ctx, std::initializer_list<uint64_t> args) {
  events.push_back({name,args,ctx.r1.u32,uint32_t(ctx.lr)});
}
void ReferencePass(PPCContext&,uint8_t*);
void __savegprlr_27(PPCContext&,uint8_t*);
void __restgprlr_27(PPCContext&,uint8_t*);
void sub_82A44B78(PPCContext& ctx,uint8_t*) {
  Record("texture binding", ctx, {ctx.r3.u64,ctx.r4.u64,ctx.r5.u64,ctx.r6.u64});
  ctx.r3.u64 = 0xD003;
}
void TextureMethod(PPCContext& ctx,uint32_t method) {
  if (ctx.lr == 0x828E00B4) {
    Record("texture owner",ctx,{method,ctx.r3.u64});
    if (mutation) Store<uint32_t>(0x831C22A4,0x10100);
    ctx.r3.u64 = 0x12345678;
  } else {
    Record("sampler setting",ctx,{method,ctx.r3.u64,ctx.r4.u64,ctx.r5.u64});
    if (mutation) {
      Store<uint32_t>(0x831C22A4,0x10200);
      Store<uint32_t>(ctx.r1.u32 + 100, 27);
    }
    ctx.r3.u64 = 0xD007;
  }
}
void ReferenceVertex(PPCContext&,uint8_t*);
void ReferencePixel(PPCContext&,uint8_t*);
void __savegprlr_25(PPCContext&,uint8_t*);
void __restgprlr_25(PPCContext&,uint8_t*);
void __savegprlr_26(PPCContext&,uint8_t*);
void __restgprlr_26(PPCContext&,uint8_t*);
void sub_828C8DB0(PPCContext&,uint8_t*);
void sub_828C8E80(PPCContext&,uint8_t*);
void __imp__sub_828C8F38(PPCContext& ctx,uint8_t* base) { ReferencePass(ctx,base); }
void __imp__sub_828C8DB0(PPCContext& ctx,uint8_t* base) { ReferenceVertex(ctx,base); }
void __imp__sub_828C8E80(PPCContext& ctx,uint8_t* base) { ReferencePixel(ctx,base); }
void sub_828E02E8(PPCContext& ctx,uint8_t*) {
  Record("state",ctx,{ctx.r3.u64,ctx.r4.u64});
  Store<uint32_t>(0x90000+uint32_t(state_calls)*8,ctx.r3.u32);
  Store<uint32_t>(0x90004+uint32_t(state_calls)*8,ctx.r4.u32);
  if (!state_calls++ && (mutation&kStateList)) {
    Store<uint32_t>(kPass+24,kStateB); Store<uint16_t>(kPass+28,0);
    Store<uint32_t>(kPass,2);
  }
  ctx.r3.u64=0xE001; ctx.r4.u64=0xE004; ctx.r5.u64=0xE005;
}
void Select(PPCContext& ctx,bool pixel) {
  Record(pixel?"select-pixel":"select-vertex",ctx,{ctx.r3.u64});
  if (mutation&kBindCount) Store<uint16_t>(kPass+(pixel?12:0)+8,1);
  ctx.r3.u64=0xE100; ctx.r4.u64=0xE104; ctx.r5.u64=0xE105;
  ctx.r6.u64=0xE106; ctx.r7.u64=0xE107;
}
void sub_828DFF00(PPCContext& ctx,uint8_t*) { Select(ctx,false); }
void sub_828DFF28(PPCContext& ctx,uint8_t*) { Select(ctx,true); }
void Parameter(PPCContext& ctx,bool pixel,bool override_parameter) {
  if (override_parameter)
    Record(pixel?"pixel-override":"vertex-override",ctx,{ctx.r3.u64,ctx.r4.u64,ctx.r5.u64,ctx.r6.u64});
  else Record(pixel?"pixel-default":"vertex-default",ctx,
      {ctx.r3.u64,ctx.r4.u64,ctx.r5.u64,ctx.r6.u64,ctx.r7.u64});
  const uint32_t stage=kPass+(pixel?12:0);
  if (!parameter_calls++) {
    if (mutation&kParameterMap) Store<uint32_t>(stage+4,kMapB);
    if (mutation&kParameterSources) {
      Store<uint32_t>(kValues,kSourceB); Store<uint32_t>(kValues+16,kOverridesB);
      Store<uint32_t>(kDefinitions,kDefinitionsB);
    }
    if (mutation&kLoopCount) Store<uint16_t>(stage+8,0);
    if (mutation&kPixelSelection) {
      Store<uint32_t>(kPass+12,3); Store<uint32_t>(kPixelTable,0x28000);
    }
  }
  ctx.r3.u64=0xE200; ctx.r4.u64=0xE204; ctx.r5.u64=0xE205;
  ctx.r6.u64=0xE206; ctx.r7.u64=0xE207;
}
void sub_828E01B8(PPCContext& ctx,uint8_t*) { Parameter(ctx,false,false); }
void sub_828E02B0(PPCContext& ctx,uint8_t*) { Parameter(ctx,true,false); }
void sub_828E0348(PPCContext& ctx,uint8_t*) { Parameter(ctx,false,true); }
void sub_828E0360(PPCContext& ctx,uint8_t*) { Parameter(ctx,true,true); }
}  // namespace
namespace gta4::scene_identity { Resolved Current(uint8_t*) { return origin; } }
namespace scene_host {
bool Readable(uint8_t*,uint32_t address,size_t) { return address&&!reject_read; }
}
#define REX_CALL_INDIRECT_FUNC(method) TextureMethod(ctx, method)
#define REX_FUNC_PROLOGUE() ((void)0)
#define DEFINE_REX_FUNC(name) void name([[maybe_unused]] PPCContext& ctx, [[maybe_unused]] uint8_t* base)
#define REX_LOAD_U8(a) Load<uint8_t>(uint32_t(a))
#define REX_LOAD_U16(a) Load<uint16_t>(uint32_t(a))
#define REX_LOAD_U32(a) Load<uint32_t>(uint32_t(a))
#define REX_LOAD_U64(a) Load<uint64_t>(uint32_t(a))
#define REX_STORE_U32(a,v) Store<uint32_t>(uint32_t(a),uint32_t(v))
#define REX_STORE_U64(a,v) Store<uint64_t>(uint32_t(a),uint64_t(v))
#define REXLOG_INFO(...) ((void)0)
namespace {
#include "scene_material_bindings_ppc_reference.inc"
#include "gta4_scene_guest_frame.h"
#include "gta4_scene_material_bindings.inc"
void sub_828C8DB0(PPCContext& ctx,uint8_t* base) {
  if (native_stages) scene_materials::BindVertex(ctx,base); else ReferenceVertex(ctx,base);
}
void sub_828C8E80(PPCContext& ctx,uint8_t* base) {
  if (native_stages) scene_materials::BindPixel(ctx,base); else ReferencePixel(ctx,base);
}
std::array<uint64_t,18> Preserved(const PPCContext& ctx) {
  return {ctx.r14.u64,ctx.r15.u64,ctx.r16.u64,ctx.r17.u64,ctx.r18.u64,ctx.r19.u64,
      ctx.r20.u64,ctx.r21.u64,ctx.r22.u64,ctx.r23.u64,ctx.r24.u64,ctx.r25.u64,
      ctx.r26.u64,ctx.r27.u64,ctx.r28.u64,ctx.r29.u64,ctx.r30.u64,ctx.r31.u64};
}
struct Result { PPCContext ctx; Memory bytes; std::vector<Event> calls; };
Result Run(PPCFunc* function,PPCContext ctx,const Memory& initial,bool native) {
  memory=initial;events.clear();parameter_calls=state_calls=0;native_stages=native;
  function(ctx,nullptr);return {ctx,memory,events};
}
void Compare(PPCFunc* expected,PPCFunc* actual,PPCContext ctx,const char* name) {
  const Memory initial=memory;
  const auto left=Run(expected,ctx,initial,false),right=Run(actual,ctx,initial,true);
  if (left.calls!=right.calls) {
    std::fprintf(stderr,"case %s: callee trace differs (mutation=%u override=%u)\n",name,mutation,selected_override);
    for (const auto* result:{&left,&right}) {
      for (const auto& event:result->calls) {
        std::fprintf(stderr,"%s sp=%08x lr=%08x",event.name.c_str(),event.stack,event.return_address);
        for (auto arg:event.args) std::fprintf(stderr," %llx",(unsigned long long)arg);
        std::fprintf(stderr,"\n");
      }
      std::fprintf(stderr,"---\n");
    }
    std::abort();
  }
  if (left.bytes!=right.bytes) {
    std::fprintf(stderr,"case %s mutation=%u override=%u memory differences:\n",name,mutation,selected_override);
    size_t shown=0;
    for (const auto& [address,value]:left.bytes) {
      const auto it=right.bytes.find(address);
      if (it==right.bytes.end() || value!=it->second) {
        std::fprintf(stderr,"  %08x expected=%02x actual=%02x\n",address,value,it==right.bytes.end()?0:it->second);
        if (++shown==32) break;
      }
    }
  }
  Check(left.bytes==right.bytes,"guest memory and stack writes differ");
  Check(left.ctx.r3.u64==right.ctx.r3.u64,"return register differs");
  Check(left.ctx.r1.u64==right.ctx.r1.u64 && right.ctx.r1.u64==ctx.r1.u64,"stack differs");
  Check(left.ctx.lr==right.ctx.lr && right.ctx.lr==ctx.lr,"return address differs");
  Check(Preserved(left.ctx)==Preserved(right.ctx) && Preserved(right.ctx)==Preserved(ctx),"callee-saved registers differ");
  ++comparisons;
}
PPCContext Seed(uint16_t count,uint32_t override_count,uint32_t mutations) {
  memory.clear();events.clear();mutation=mutations;selected_override=override_count;reject_read=false;
  origin={};origin.command_generation=origin.execution=1;origin.producer.owner={0xA000,2};
  Store<uint32_t>(kPass,1);Store<uint32_t>(kPass+4,kMapA);Store<uint16_t>(kPass+8,count);
  Store<uint32_t>(kPass+12,2);Store<uint32_t>(kPass+16,kPixelMap);Store<uint16_t>(kPass+20,count);
  Store<uint32_t>(kPass+24,kStateA);Store<uint16_t>(kPass+28,count);
  Store<uint32_t>(kVertexTable,0x10000);Store<uint32_t>(kPixelTable,0x20000);
  Store<uint32_t>(kValues,kSourceA);Store<uint32_t>(kValues+16,kOverridesA);
  Store<uint32_t>(kDefinitions,kDefinitionsA);
  for (uint32_t parameter=0;parameter<256;++parameter) {
    Store<uint32_t>(kSourceA+parameter*4,0xA0000+parameter*16);
    Store<uint32_t>(kSourceB+parameter*4,0xB0000+parameter*16);
    Store<uint8_t>(kOverridesA+parameter,uint8_t(override_count));
    Store<uint8_t>(kOverridesB+parameter,uint8_t(parameter%2?255:0));
    Store<uint8_t>(kDefinitionsA+parameter*48+2,uint8_t(parameter));
    Store<uint32_t>(kDefinitionsA+parameter*48+24,parameter+7);
    Store<uint8_t>(kDefinitionsB+parameter*48+2,uint8_t(255-parameter));
    Store<uint32_t>(kDefinitionsB+parameter*48+24,parameter+19);
  }
  const std::array<uint8_t,4> parameters{2,255,1,0};
  for (uint32_t i=0;i<8;++i) {
    Store<uint8_t>(kMapA+i*2,parameters[i%parameters.size()]);Store<uint8_t>(kMapA+i*2+1,uint8_t(i+4));
    Store<uint8_t>(kMapB+i*2,parameters[(i+1)%parameters.size()]);Store<uint8_t>(kMapB+i*2+1,uint8_t(i+20));
    Store<uint8_t>(kPixelMap+i*2,parameters[(i+2)%parameters.size()]);Store<uint8_t>(kPixelMap+i*2+1,uint8_t(i+32));
    Store<uint32_t>(kStateA+i*8,i+1);Store<uint32_t>(kStateA+i*8+4,i+101);
    Store<uint32_t>(kStateB+i*8,i+11);Store<uint32_t>(kStateB+i*8+4,i+201);
  }
  PPCContext ctx{};ctx.r1.u64=0x900000;ctx.lr=0xCAFEBABE;
  ctx.r3.u64=kPass;ctx.r4.u64=kVertexTable;ctx.r5.u64=kPixelTable;
  ctx.r6.u64=kValues;ctx.r7.u64=kDefinitions;
  ctx.r25.u64=25;ctx.r26.u64=26;ctx.r27.u64=27;ctx.r28.u64=28;ctx.r29.u64=29;ctx.r30.u64=30;ctx.r31.u64=31;
  return ctx;
}
void Cases() {
  constexpr auto all=kStateList|kBindCount|kParameterMap|kParameterSources|kLoopCount|kPixelSelection;
  for (uint16_t count:{0,1,3}) for (uint32_t override_count:{0u,1u,255u})
    for (uint32_t mutations:{0u,uint32_t(kStateList),uint32_t(kBindCount),uint32_t(kParameterMap),
        uint32_t(kParameterSources),uint32_t(kLoopCount),uint32_t(kPixelSelection),uint32_t(all)}) {
      auto ctx=Seed(count,override_count,mutations);
      Compare(ReferencePass,scene_materials::ApplyPassBody,ctx,"whole pass with native stages");
      for (bool pixel:{false,true}) {
        ctx=Seed(count,override_count,mutations);
        ctx.r3.u64=kPass+(pixel?12:0);ctx.r4.u64=pixel?0x20000:0x10000;
        ctx.r5.u64=kValues;ctx.r6.u64=kDefinitions;
        Compare(pixel?ReferencePixel:ReferenceVertex,
            pixel?scene_materials::BindStageBody<true>:scene_materials::BindStageBody<false>,ctx,
            pixel?"pixel count captured before selection":"vertex count captured after selection");
      }
    }
  auto ctx=Seed(3,0,all);
  Compare(ReferencePass,scene_materials::ApplyPass,ctx,"native admission");
  ctx=Seed(3,1,all);origin={};
  Compare(ReferencePass,scene_materials::ApplyPass,ctx,"unattributed pass execution");
  ctx=Seed(3,255,all);reject_read=true;
  Compare(ReferencePass,scene_materials::ApplyPass,ctx,"header validation fallback");
  Check(scene_materials::binding_counters.passes.load()!=0,"native pass never ran");
  Check(scene_materials::binding_counters.vertex_stages.load()!=0,"native vertex stage never ran");
  Check(scene_materials::binding_counters.pixel_stages.load()!=0,"native pixel stage never ran");
}
}  // namespace
int main() {
  for (bool owner : {false,true}) for (uint32_t stage : {0u,1u,15u,16u,25u,32u})
    for (bool change : {false,true}) for (bool cached : {false,true}) {
      memory.clear(); mutation=change;
      PPCContext ctx{}; ctx.r1.u64=0x19000; ctx.lr=0xC221;
      ctx.r3.u64=stage; ctx.r4.u64=owner?0x5000:0; ctx.r5.u64=3; ctx.r6.u64=0x6000;
      Store<uint32_t>(0x831C22A4,0x10000); Store<uint32_t>(0x5000,0x5400);
      Store<uint32_t>(0x5400+60,0x82200000);
      for (uint32_t i=0;i<13;++i) {
        Store<uint32_t>(0x82B0D24C+i*4, i+1);
        Store<uint32_t>(0x82B0D8C0+i*4, i*4);
        Store<uint32_t>(0x831C5890+stage*52+i*4, cached?i+1:0);
        for (auto device : {0x10000,0x10100,0x10200}) Store<uint32_t>(device+468+i*4,device+i*4);
      }
      Store<uint32_t>(0x6000,4); Store<uint32_t>(0x6004,0xFF);
      Store<uint32_t>(0x6008,4); Store<uint32_t>(0x600C,5);
      Store<uint32_t>(0x6010,12); Store<uint32_t>(0x6014,0xD0);
      Compare(ReferenceTextureOwner,scene_materials::BindTextureOwner,ctx,"texture owner and sampler overrides");
    }
Cases();
  std::printf("native material binding matches generated PPC: comparisons=%zu mutable state/map/parameter tables, stage-count timing, stack, returns and fallback passed\n",comparisons);
}
