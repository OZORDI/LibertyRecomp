#include "gta4_scene_guest_frame.h"

namespace scene_list {
// The selector, cursor, stop flag and terminal header are mutable across DCs.
// Dispatch each executed occurrence at its retail position, including list
// control commands and callbacks which switch the active command page.
template <typename Dispatch>
void Execute(PPCContext& ctx, uint8_t* base, Dispatch&& dispatch) {
  scene_materials::GuestFrame frame(ctx, base, 144, 0x821BB2D8, __savegprlr_25, __restgprlr_25);
  constexpr uint32_t counter = 0x82B38B4C;
  ctx.r29.s64 = -2102132736;
  ctx.r26.s64 = -2102200352;
  ctx.r30.u64 = ctx.r3.u64;
  ctx.r31.u64 = ctx.r4.u64;
  ctx.r27.u64 = ctx.r5.u64;
  ctx.r28.u64 = ctx.r6.u64;
  ctx.r25.u64 = 0;
  ctx.r11.u64 = 1;
  REX_STORE_U32(counter, 1);
  ctx.r3.u64 = ctx.r26.u64;
  ctx.lr = 0x821BB30C;
  sub_822BCA90(ctx, base);

  const auto arena = ctx.r30.u32;
  REX_STORE_U32(arena + 24, ctx.r31.u32);
  REX_STORE_U32(arena + 32, ctx.r28.u32);
  for (;;) {
    const uint32_t selector = REX_LOAD_U32(arena + 16);
    ctx.r10.u64 = selector;
    ctx.r11.u64 = REX_LOAD_U8(arena + 8 + selector);
    ctx.cr6.compare<uint32_t>(ctx.r11.u32, 0, ctx.xer);
    if (!ctx.cr6.eq) break;
    const uint32_t page = REX_LOAD_U32(arena + uint32_t(selector * sizeof(uint32_t)));
    const uint32_t cursor = REX_LOAD_U32(arena + 24);
    ctx.r31.u64 = uint64_t(page) + cursor;
    const uint32_t command = ctx.r31.u32;
    const uint32_t header = REX_LOAD_U32(command + 4);
    ctx.r10.u64 = gta4::scene_identity::Registry::Size(header);
    REX_STORE_U32(arena + 24, cursor + ctx.r10.u32);
    REX_STORE_U32(counter, REX_LOAD_U32(counter) + 1);
    const uint32_t vtable = REX_LOAD_U32(command);
    ctx.r11.u64 = REX_LOAD_U32(vtable + 4);
    ctx.r3.u64 = ctx.r31.u64;
    ctx.ctr.u64 = ctx.r11.u64;
    ctx.lr = 0x821BB394;
    dispatch(arena, page, command, header, vtable);
    ctx.r11.u64 = gta4::scene_identity::Registry::Serial(REX_LOAD_U32(command + 4));
    ctx.cr6.compare<uint32_t>(ctx.r27.u32, ctx.r11.u32, ctx.xer);
    if (ctx.cr6.eq) ctx.r25.u64 = 1;
    ctx.r11.u64 = ctx.r25.u32 & 0xFF;
    ctx.cr6.compare<uint32_t>(ctx.r11.u32, 0, ctx.xer);
    if (!ctx.cr6.eq) break;
  }
  ctx.r3.u64 = ctx.r26.u64;
  ctx.lr = 0x821BB3BC;
  sub_822BCA90(ctx, base);
  const uint32_t stop = REX_LOAD_U8(arena + 8 + REX_LOAD_U32(arena + 16));
  ctx.r11.u64 = stop ? __builtin_clz(stop) : 32;
  ctx.r3.u64 = stop == 0;
}
}  // namespace scene_list
