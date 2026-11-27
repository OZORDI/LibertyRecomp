#include <cstdint>
#include <atomic>

#include <rex/chrono/clock.h>
#include <rex/audio/handoff_trace.h>
#include <rex/system/kernel_state.h>
#include <rex/memory.h>
#include <rex/diagnostics/gta4_transition.h>
#include <rex/thread.h>

#include "gta4_init.h"
#include "gta4_gpu_pass_context.h"
#include "gta4_scene_identity.h"
#include <rex/graphics/gta4_native/scene_context.h>
#include "gta4_scene_list.inc"

namespace {

constexpr uint32_t kLoadingActiveGlobal = 0x831D5335;
constexpr uint32_t kLoadingReadyGlobal = 0x831D5336;
constexpr uint32_t kLoadingCompleteGlobal = 0x831D5337;
constexpr uint32_t kLoadingScreenIndexGlobal = 0x831D5340;
constexpr uint32_t kLoadingAudioGateGlobal = 0x831D5348;
constexpr uint32_t kFrontendStoredStateGlobal = 0x82BFA13C;
// Python-derived from `lis r11,-32076; addi r11,r11,-29864` in the generated
// sub_821BB3D8 body. Selector and cursor are fields +20 and +28.
constexpr uint32_t kCommandArenaStateGlobal = 0x82B38B58;
constexpr uint32_t kCommandArenaSelectorOffset = 20;
constexpr uint32_t kCommandArenaCursorOffset = 28;

thread_local uint32_t g_world_activation_depth = 0;
std::atomic<uint64_t> g_command_arena_generation{0};

uint64_t ReadLoadingStateBits(uint8_t* base) {
  uint64_t bits = REX_LOAD_U8(kLoadingReadyGlobal);
  bits |= uint64_t{REX_LOAD_U8(kLoadingCompleteGlobal)} << 8;
  bits |= uint64_t{REX_LOAD_U8(kLoadingAudioGateGlobal)} << 16;
  return bits;
}

}  // namespace

extern "C" void sub_82144188(PPCContext& ctx, uint8_t* base) {
  rex::diagnostics::gta4_transition::NoteLoadingTick(
      0x82144188, static_cast<uint32_t>(ctx.lr),
      REX_LOAD_U8(kLoadingActiveGlobal) != 0,
      REX_LOAD_U32(kLoadingScreenIndexGlobal), ReadLoadingStateBits(base));
  rex::audio::handoff::Loading(0x82144188,uint32_t(ctx.lr),REX_LOAD_U8(kLoadingActiveGlobal)!=0,REX_LOAD_U32(kLoadingScreenIndexGlobal),ReadLoadingStateBits(base));
  __imp__sub_82144188(ctx, base);
  rex::audio::handoff::Loading(0x82144188,uint32_t(ctx.lr),REX_LOAD_U8(kLoadingActiveGlobal)!=0,REX_LOAD_U32(kLoadingScreenIndexGlobal),ReadLoadingStateBits(base));
  rex::diagnostics::gta4_transition::NoteLoadingTick(
      0x82144188, static_cast<uint32_t>(ctx.lr),
      REX_LOAD_U8(kLoadingActiveGlobal) != 0,
      REX_LOAD_U32(kLoadingScreenIndexGlobal), ReadLoadingStateBits(base));
}

extern "C" void sub_8214B640(PPCContext& ctx, uint8_t* base) {
  const uint32_t caller = static_cast<uint32_t>(ctx.lr);
  const uint32_t stored_state = REX_LOAD_U32(kFrontendStoredStateGlobal);
  rex::diagnostics::gta4_transition::NoteStateDispatch(
      true, 0x8214B640, caller, stored_state);
  __imp__sub_8214B640(ctx, base);
  rex::diagnostics::gta4_transition::NoteStateDispatch(
      false, 0x8214B640, caller, REX_LOAD_U32(kFrontendStoredStateGlobal),
      stored_state);
}

extern "C" void sub_82141F00(PPCContext& ctx, uint8_t* base) {
  rex::audio::handoff::Span handoff_world("world-activation",0x82141F00,ctx.lr,ctx.r3.u32);
  rex::audio::handoff::Record("world",0x82141F00,{ctx.lr,ctx.r3.u32},"begin");
  const uint32_t caller = static_cast<uint32_t>(ctx.lr);
  const uint64_t arguments = uint64_t{ctx.r3.u32} |
                             (uint64_t{ctx.r4.u32} << 32);
  rex::diagnostics::gta4_transition::NoteWorldActivationBegin(
      0x82141F00, caller, arguments);
  ++g_world_activation_depth;
  __imp__sub_82141F00(ctx, base);
  --g_world_activation_depth;
  rex::audio::handoff::Record("world",0x82141F00,{ctx.lr,ctx.r3.u32},"end");
  rex::diagnostics::gta4_transition::NoteWorldActivationEnd(
      0x82141F00, caller, ctx.r3.u64);
}

extern "C" void sub_82145770(PPCContext& ctx, uint8_t* base) {
  const uint32_t caller = static_cast<uint32_t>(ctx.lr);
  const uint64_t argument = ctx.r3.u64;
  const bool is_world_entry_teardown =
      g_world_activation_depth != 0 && (ctx.r3.u32 & 0xFF) == 0;
  if (is_world_entry_teardown) {
    rex::diagnostics::gta4_transition::NoteLoadingTeardown(
        true, 0x82145770, caller, argument);
  }
  rex::audio::handoff::Span handoff_teardown("loading-teardown",0x82145770,caller,argument);
  __imp__sub_82145770(ctx, base);
  if (is_world_entry_teardown) {
    rex::diagnostics::gta4_transition::NoteLoadingTeardown(
        false, 0x82145770, caller, argument);
  }
}

extern "C" void sub_821BB3D8(PPCContext& ctx, uint8_t* base) {
  const uint32_t requested_size = ctx.r3.u32;
  const uint32_t caller = static_cast<uint32_t>(ctx.lr);
  const uint32_t selector_before =
      REX_LOAD_U32(kCommandArenaStateGlobal + kCommandArenaSelectorOffset);
  const uint32_t cursor_before =
      REX_LOAD_U32(kCommandArenaStateGlobal + kCommandArenaCursorOffset);
  const uint32_t base_before = selector_before < 2
                                   ? REX_LOAD_U32(kCommandArenaStateGlobal +
                                                  selector_before * sizeof(uint32_t))
                                   : 0;
  const uint64_t begin_tick = rex::chrono::Clock::QueryHostTickCount();
  rex::diagnostics::gta4_transition::Record(
      rex::diagnostics::gta4_transition::EventSource::kGuest,
      rex::diagnostics::gta4_transition::EventType::kCommandArenaAllocateBegin,
      0x821BB3D8, caller, 0,
      rex::diagnostics::gta4_transition::kFlagBefore,
      (uint64_t{selector_before} << 32) | requested_size,
      (uint64_t{base_before} << 32) | cursor_before,
      g_command_arena_generation.load(std::memory_order_relaxed));

  __imp__sub_821BB3D8(ctx, base);

  const uint32_t returned_pointer = ctx.r3.u32;
  const uint32_t selector_after =
      REX_LOAD_U32(kCommandArenaStateGlobal + kCommandArenaSelectorOffset);
  const uint32_t cursor_after =
      REX_LOAD_U32(kCommandArenaStateGlobal + kCommandArenaCursorOffset);
  const bool wrapped = selector_after != selector_before || cursor_after < cursor_before;
  gta4::scene_identity::ObserveAllocation(base, returned_pointer, requested_size, wrapped);
  const uint64_t generation =
      wrapped ? g_command_arena_generation.fetch_add(1, std::memory_order_relaxed) + 1
              : g_command_arena_generation.load(std::memory_order_relaxed);
  const uint64_t elapsed =
      rex::chrono::Clock::QueryHostTickCount() - begin_tick;
  rex::diagnostics::gta4_transition::Record(
      rex::diagnostics::gta4_transition::EventSource::kGuest,
      rex::diagnostics::gta4_transition::EventType::kCommandArenaAllocateEnd,
      0x821BB3D8, caller, 0,
      wrapped ? rex::diagnostics::gta4_transition::kFlagStateChanged
              : rex::diagnostics::gta4_transition::kFlagAfter,
      (uint64_t{selector_after} << 32) | returned_pointer,
      (uint64_t{cursor_before} << 32) | cursor_after,
      (generation << 32) | uint32_t(elapsed));
}

extern "C" void sub_821BB2D0(PPCContext& ctx, uint8_t* base) {
  // This is the real deferred-DC execution boundary. The producer's phase
  // scope may have ended long before this list runs on the consuming thread.
  const gta4::gpu_pass::ScopedExecutedList gpu_pass_scope(
      ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r13.u32,
      [base](uint32_t address)->std::optional<uint32_t> {
        auto* kernel=REX_KERNEL_STATE();auto* memory=kernel?kernel->memory():nullptr;
        auto* heap=memory?memory->LookupHeap(address):nullptr;
        if(!base||!heap||address>UINT32_MAX-3||heap!=memory->LookupHeap(address+3))return {};
        const auto access=heap->QueryRangeAccess(address,address+3);
        using rex::memory::PageAccess;
        if(access!=PageAccess::kReadOnly&&access!=PageAccess::kReadWrite&&
           access!=PageAccess::kExecuteReadOnly&&access!=PageAccess::kExecuteReadWrite)return {};
        return REX_LOAD_U32(address);
      });
  gta4::scene_identity::ExecutedListScope scene_list_scope(
      base,ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,ctx.r6.u32,ctx.r13.u32);
  const uint32_t caller = static_cast<uint32_t>(ctx.lr);
  const uint32_t argument3 = ctx.r3.u32;
  const uint32_t argument4 = ctx.r4.u32;
  const uint32_t argument5 = ctx.r5.u32;
  const uint32_t argument6 = ctx.r6.u32;
  const uint64_t generation =
      g_command_arena_generation.load(std::memory_order_acquire);
  const uint64_t begin_tick = rex::chrono::Clock::QueryHostTickCount();
  rex::diagnostics::gta4_transition::Record(
      rex::diagnostics::gta4_transition::EventSource::kGuest,
      rex::diagnostics::gta4_transition::EventType::kCommandArenaConsumeBegin,
      0x821BB2D0, caller, 0,
      rex::diagnostics::gta4_transition::kFlagBefore,
      (uint64_t{argument3} << 32) | argument4,
      (uint64_t{argument5} << 32) | argument6,
      (generation << 32) | rex::thread::current_thread_system_id());

  namespace scene = rex::graphics::gta4_native::scene;
  if (scene::UsesSceneBackend()) {
    scene_list::Execute(ctx, base, [&](uint32_t arena, uint32_t page, uint32_t command,
                                       uint32_t header, uint32_t vtable) {
      const scene::DeferredCommandScope scope(arena, page, command, header, vtable, ctx.ctr.u32);
      if (ctx.ctr.u32 == 0x821BB6D8) sub_821BB6D8(ctx, base);
      else REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
    });
  } else {
    __imp__sub_821BB2D0(ctx, base);
  }
  if (const auto completed = scene_list_scope.Complete((ctx.r3.u32 & 0xFFu) != 0))
    gta4::scene_identity::PublishCompletedTask(*completed);

  const uint64_t elapsed =
      rex::chrono::Clock::QueryHostTickCount() - begin_tick;
  rex::diagnostics::gta4_transition::Record(
      rex::diagnostics::gta4_transition::EventSource::kGuest,
      rex::diagnostics::gta4_transition::EventType::kCommandArenaConsumeEnd,
      0x821BB2D0, caller, 0,
      rex::diagnostics::gta4_transition::kFlagAfter, ctx.r3.u32, elapsed,
      (g_command_arena_generation.load(std::memory_order_acquire) << 32) |
          rex::thread::current_thread_system_id());
}

namespace {
std::array<char,80> HandoffGuestName(uint8_t* base,uint32_t address) {
  std::array<char,80> text{};
  auto* kernel=REX_KERNEL_STATE();auto* memory=kernel?kernel->memory():nullptr;
  auto* heap=memory?memory->LookupHeap(address):nullptr;
  if(!base||!heap||address>UINT32_MAX-79||heap!=memory->LookupHeap(address+79))return text;
  const auto access=heap->QueryRangeAccess(address,address+79);
  using rex::memory::PageAccess;
  if(access!=PageAccess::kReadOnly&&access!=PageAccess::kReadWrite&&access!=PageAccess::kExecuteReadOnly&&access!=PageAccess::kExecuteReadWrite)return text;
  for(size_t i=0;i+1<text.size();++i) {
    const auto ch=REX_LOAD_U8(address+uint32_t(i));if(!ch)break;
    if(ch<32||ch>=127)break;text[i]=char(ch);
  }
  return text;
}
}
extern "C" void sub_82526268(PPCContext& ctx,uint8_t* base) {
  if(!rex::audio::handoff::Enabled()){__imp__sub_82526268(ctx,base);return;}
  const auto caller=uint32_t(ctx.lr),object=ctx.r3.u32,nameptr=ctx.r4.u32,arg=ctx.r5.u32;
  const auto name=HandoffGuestName(base,nameptr);
  rex::audio::handoff::Span span("cutscene-prepare",0x82526268,caller,object);
  rex::audio::handoff::Record("cutscene",0x82526268,{caller,object,nameptr,arg,0},name.data());
  __imp__sub_82526268(ctx,base);
  rex::audio::handoff::Record("cutscene",0x82526268,{caller,object,nameptr,arg,1,ctx.r3.u32},name.data());
}
extern "C" void sub_82526578(PPCContext& ctx,uint8_t* base) {
  rex::audio::handoff::Span span("cutscene-blocking-prepare",0x82526578,ctx.lr,ctx.r4.u32);
  __imp__sub_82526578(ctx,base);
}
extern "C" void sub_82526058(PPCContext& ctx,uint8_t* base) {
  rex::audio::handoff::Span span("cutscene-stop",0x82526058,ctx.r3.u32,ctx.r4.u32);
  __imp__sub_82526058(ctx,base);
}
