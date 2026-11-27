// Resolve the geometry's bone remap while the animation pose is live.
// The title also observes the uploaded register window and its stack scratch.
namespace scene_skin {
void Draw(PPCContext& ctx, uint8_t* base) {
  scene_materials::GuestFrame frame(ctx, base, 144, 0x828E57B8, __savegprlr_25, __restgprlr_25);
  ctx.r31.u64 = ctx.r1.u64;
  ctx.r30.u64 = ctx.r3.u64;
  ctx.r26.u64 = ctx.r4.u64 + 32;
  constexpr uint32_t registers_per_bone = 3;
  constexpr uint32_t matrix_bytes = registers_per_bone * 4 * sizeof(float);
  const uint32_t geometry = ctx.r30.u32;
  ctx.r10.u64 = REX_LOAD_U16(geometry + 62);
  ctx.r11.s64 = -int64_t(ctx.r10.u32 * matrix_bytes);
  ctx.r12.u64 = ctx.r11.u32;
  ctx.lr = 0x828E57E4;
  sub_82A020D4(ctx, base);
  const uint32_t backchain = REX_LOAD_U32(ctx.r1.u32);
  ctx.r1.u32 += ctx.r12.u32;
  REX_STORE_U32(ctx.r1.u32, backchain);
  ctx.r25.u64 = ctx.r1.u64 + 80;
  ctx.r29.u64 = 0;
  if (ctx.r10.u32) {
    ctx.r27.u64 = ctx.r25.u64;
    ctx.r28.u64 = 0;
    do {
      const uint32_t remap = REX_LOAD_U32(geometry + 56);
      const uint32_t bone = REX_LOAD_U16(remap + ctx.r28.u32);
      ctx.r3.u64 = ctx.r27.u64;
      ctx.r4.u64 = ctx.r26.u64 + bone * matrix_bytes;
      ctx.r5.u64 = matrix_bytes;
      ctx.lr = 0x828E5828;
      rexcrt_memcpy(ctx, base);
      ++ctx.r29.u64;
      ctx.r28.u64 += sizeof(uint16_t);
      ctx.r27.u64 += matrix_bytes;
    } while (ctx.r29.u32 < REX_LOAD_U16(geometry + 62));
  }
  ctx.r3.u64 = 64;
  ctx.r4.u64 = ctx.r25.u64;
  ctx.r5.u64 = registers_per_bone * REX_LOAD_U16(geometry + 62);
  ctx.lr = 0x828E5858;
  sub_828BFE48(ctx, base);
  ctx.r3.u64 = ctx.r30.u64;
  ctx.r11.u64 = REX_LOAD_U32(REX_LOAD_U32(geometry) + 8);
  ctx.ctr.u64 = ctx.r11.u64;
  ctx.lr = 0x828E586C;
  if (ctx.ctr.u32 == 0x828E7000) sub_828E7000(ctx, base);
  else REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
}
}  // namespace scene_skin
