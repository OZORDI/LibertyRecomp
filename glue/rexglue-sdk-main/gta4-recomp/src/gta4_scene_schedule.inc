// Generated references: sub_821FC870 selects the ordered scene buckets;
// sub_821DC030 opens a bucket and selects its visibility/fade evaluator.
namespace scene_schedule {
void Bucket(PPCContext& ctx, uint8_t* base) {
  scene_materials::GuestFrame frame(ctx, base, 144, 0x821DC038, __savegprlr_26, __restgprlr_26);
  ctx.r28.u64 = ctx.r3.u64;
  ctx.r27.u64 = ctx.r4.u64;
  ctx.r30.u64 = ctx.r5.u64;
  ctx.r29.u64 = ctx.r6.u64;
  ctx.r26.u64 = ctx.r7.u64;
  ctx.r3.u64 = 12; ctx.r4.u64 = 0;
  ctx.lr = 0x821DC05C; sub_821BB3D8(ctx, base);
  ctx.r31.u64 = ctx.r3.u64;
  if (ctx.r31.u32) {
    ctx.r3.u64 = REX_LOAD_U32(0x82FEFDE4);
    ctx.r11.u64 = REX_LOAD_U32(REX_LOAD_U32(ctx.r3.u32) + 40);
    ctx.ctr.u64 = ctx.r11.u64;
    ctx.lr = 0x821DC080; REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
    ctx.r4.u64 = ctx.r3.u64; ctx.r3.u64 = ctx.r31.u64;
    ctx.lr = 0x821DC08C; sub_821BCCB0(ctx, base);
  } else {
    ctx.r3.u64 = 0;
  }
  ctx.lr = 0x821DC098; sub_82146790(ctx, base);
  ctx.r3.u64 = ctx.r28.u64; ctx.r4.u64 = ctx.r27.u64;
  ctx.r5.u64 = ctx.r30.u64; ctx.r6.u64 = ctx.r29.u64;
  if (ctx.r29.u32 == 8) {
    ctx.r6.u64 = 8;
    ctx.lr = 0x821DC0B4; sub_821DAC40(ctx, base);
  } else {
    ctx.r7.u64 = (ctx.r30.u32 == 4 || ctx.r30.u32 == 5) && ctx.r26.u32 ? ctx.r26.u64 : 0;
    ctx.lr = 0x821DC0F4; sub_821DB3C0(ctx, base);
  }
}

void Schedule(PPCContext& ctx, uint8_t* base) {
  scene_materials::GuestFrame frame(ctx, base, 176, 0x821FC878, __savegprlr_21, __restgprlr_21);
  const uint64_t scene = ctx.r3.u64;
  const uint32_t flags = ctx.r4.u32, mode = ctx.r5.u32;
  const bool bucket4 = flags & 8, category23 = !(flags & 0x1000);
  const bool bucket7 = !(flags & 0x200), extended = flags & 0x800;
  const uint32_t filter_pass = extended ? 16 : 4;
  ctx.r31.u64 = scene; ctx.r22.u64 = ctx.r5.u64;
  ctx.r23.u64 = category23; ctx.r24.u64 = extended; ctx.r25.u64 = flags & 0xFF;
  ctx.r28.u64 = !(flags & 0x100); ctx.r30.u64 = bucket7;
  ctx.lr = 0x821FC8AC; sub_822B4548(ctx, base);
  ctx.r21.s64 = -2101936128;
  const auto emit = [&](uint32_t caller, uint32_t bucket, uint32_t category,
                        uint32_t pass, uint32_t filter = 0) {
    ctx.r3.u64 = scene; ctx.r4.u64 = bucket; ctx.r5.u64 = category;
    ctx.r6.u64 = pass; ctx.r7.u64 = filter;
    ctx.lr = caller; sub_821DC030(ctx, base);
  };
  if (flags & 1) {
    switch (mode) {
      case 2:
        emit(0x821FC8DC, 0, 0, 4);
        emit(0x821FC8F4, 1, 0, 4);
        if (category23) emit(0x821FC918, 2, 3, 4);
        if (bucket4) {
          emit(0x821FC950, 4, 0, filter_pass);
          if (category23) emit(0x821FCC8C, 4, 3, filter_pass);
        }
        break;
      case 8:
        if (!(flags & 16)) {
          emit(0x821FC98C, 0, 0, 32);
          emit(0x821FC9A4, 1, 0, 32);
          if (category23) emit(0x821FC9C8, 2, 3, 32);
        }
        if (bucket4) {
          emit(0x821FC9EC, 4, 0, 32);
          if (category23) emit(0x821FCC8C, 4, 3, 32);
        }
        break;
      case 4:
        emit(0x821FCA20, 0, 0, 8);
        if (bucket7) { emit(0x821FCA44, 7, 0, 8); emit(0x821FCA64, 7, 3, 8); }
        emit(0x821FCA7C, 1, 0, 8);
        emit(0x821FCA94, 5, 4, 8);
        if (category23) emit(0x821FCAB8, 2, 3, 8);
        if (bucket4) {
          emit(0x821FCADC, 4, 0, 8);
          if (category23) emit(0x821FCAFC, 4, 3, 8);
          emit(0x821FCB14, 4, 4, 8);
        }
        if (category23) {
          emit(0x821FCB38, 3, 2, 8);
          if (bucket4) emit(0x821FCB60, 4, 2, 8);
        }
        if (REX_LOAD_U8(0x82B7430A) == 1) {
          if (bucket4) emit(0x821FCB8C, 4, 1, 8);
          emit(0x821FCBA4, 6, 1, 8);
        }
        if (!(flags & 0x100)) {
          ctx.r3.s64 = -2107620888;
          ctx.lr = 0x821FCBBC; sub_821FC640(ctx, base);
        }
        break;
      default:
        emit(0x821FCBC8, 0, 0, 0);
        emit(0x821FCBE0, 1, 0, 0);
        if (bucket7) { emit(0x821FCC04, 7, 0, 8); emit(0x821FCC24, 7, 3, 8); }
        if (category23) emit(0x821FCC48, 2, 3, 0);
        if (bucket4) {
          emit(0x821FCC6C, 4, 0, 0);
          if (category23) emit(0x821FCC8C, 4, 3, 0);
        }
    }
  }
  if (flags & 4) {
    if (mode == 8) {
      if (!(flags & 16)) { emit(0x821FCCC4, 5, 4, 32); emit(0x821FCCDC, 5, 5, 32); }
      if (bucket4) { emit(0x821FCD00, 4, 4, 32); emit(0x821FCD18, 4, 5, 32); }
    } else {
      for (uint32_t filter : {4u, 2u, 1u}) {
        emit(0x821FCD70, 5, 4, filter_pass, filter);
        emit(0x821FCD88, 5, 5, filter_pass, filter);
        if (bucket4) {
          emit(0x821FCDAC, 4, 4, filter_pass, filter);
          emit(0x821FCDC4, 4, 5, filter_pass, filter);
        }
      }
    }
  }
  if (!(flags & 2)) return;
  if (mode == 4) {
    // Earlier bucket callbacks can change either live selection byte.
    if (bucket4) {
      if (!REX_LOAD_U8(0x82B7430A)) emit(0x821FCF48, 4, 1, 0);
      if (REX_LOAD_U8(0x82A93198) == 1 && !REX_LOAD_U8(0x82B7430A))
        emit(0x821FCF7C, 4, 0, 0);
    }
    if (!REX_LOAD_U8(0x82B7430A)) emit(0x821FD00C, 6, 1, 0);
  } else if (mode == 8) {
    const uint32_t pass = extended ? 32 : 4;
    if (bucket4) {
      if (category23) emit(0x821FCEC0, 4, 2, pass);
      emit(0x821FCEE8, 4, 1, pass);
    }
    if (category23) emit(0x821FCF0C, 3, 2, 32);
    emit(0x821FD00C, 6, 1, 32);
  } else if (mode == 2) {
    if (bucket4) {
      if (category23) emit(0x821FCE28, 4, 2, filter_pass);
      emit(0x821FCE50, 4, 1, filter_pass);
    }
    if (category23) emit(0x821FCE74, 3, 2, 4);
    emit(0x821FD00C, 6, 1, 4);
  } else {
    if (bucket4) {
      if (category23) emit(0x821FCFB8, 4, 2, 0);
      emit(0x821FCFD0, 4, 1, 0);
    }
    if (category23) emit(0x821FCFF4, 3, 2, 0);
    emit(0x821FD00C, 6, 1, 0);
  }
}
}  // namespace scene_schedule
