// RAGE's post-processing material dispatcher. Offscreen passes query their
// wrapper twice. The composite queries the display mode independently for
// each axis. Either callback may replace the effect or the target factory.
namespace scene_fullscreen {
constexpr uint32_t kFactory = 0x831C2DA8;
float Scalar(uint8_t* base, uint32_t address) { return std::bit_cast<float>(REX_LOAD_U32(address)); }
void Virtual(PPCContext& ctx, uint8_t* base, uint32_t slot, uint32_t lr) {
  ctx.r11.u64 = REX_LOAD_U32(REX_LOAD_U32(ctx.r3.u32) + slot);
  ctx.ctr.u64 = ctx.r11.u64; ctx.lr = lr;
  REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
}

// The layout is the nine-word RAGE immediate vertex. Keep the cursor and
// count visible to an enclosing batch when the material is nested.
void Append(uint8_t* base, uint32_t color_pointer, float u, float v) {
  constexpr uint32_t vertices = 0x831C2D28, count = 0x831C2D38, cursor = 0x831C2D3C;
  const auto positive = Scalar(base, 0x82000D48), negative = Scalar(base, 0x820BECF4);
  const auto depth = Scalar(base, 0x82019678), zero = Scalar(base, 0x82000A34);
  auto corner = [&](float x, float y, float s, float t) {
    const auto color = REX_LOAD_U32(color_pointer);
    const uint32_t at = REX_LOAD_U32(vertices);
    if (at || !REX_LOAD_U32(count)) {
      const std::array<uint32_t,9> words{
        std::bit_cast<uint32_t>(x),std::bit_cast<uint32_t>(y),std::bit_cast<uint32_t>(depth),
        std::bit_cast<uint32_t>(zero),std::bit_cast<uint32_t>(zero),std::bit_cast<uint32_t>(zero),
        color,std::bit_cast<uint32_t>(s),std::bit_cast<uint32_t>(t)};
      for (size_t i=0;i<words.size();++i) REX_STORE_U32(at+i*sizeof(uint32_t),words[i]);
      REX_STORE_U32(vertices, at + sizeof(words));
    }
    REX_STORE_U32(cursor, REX_LOAD_U32(cursor) + 1u);
  };
  corner(negative, positive, u, v);
  corner(positive, positive, u + positive, v);
  corner(negative, negative, u, v + positive);
}

template <class Finish>
void Render(PPCContext& ctx, uint8_t* base, Finish&& finish) {
  const uint32_t caller = ctx.r1.u32;
  REX_STORE_U64(caller-80,ctx.f30.u64); REX_STORE_U64(caller-72,ctx.f31.u64);
  scene_materials::GuestFrame frame(ctx,base,208,0x822CF308,__savegprlr_25,__restgprlr_25);
  const uint32_t postfx=ctx.r3.u32, target=ctx.r4.u32, technique=ctx.r5.u32, pass=ctx.r6.u32;
  const uint32_t stack=ctx.r1.u32;
  ctx.r25.s64=int32_t(0x831C0000u); ctx.r26.u64=pass; ctx.r27.u64=technique;
  ctx.r28.u64=target; ctx.r29.u64=postfx;
  REX_STORE_U32(stack+96,UINT32_MAX);
  int32_t width,height;
  if (target) {
    ctx.r3.u64=target; Virtual(ctx,base,24,0x822CF34C);
    width=ctx.r3.s32; ctx.r30.u64=ctx.r3.u64;
    ctx.r3.u64=target; Virtual(ctx,base,28,0x822CF364);
    height=ctx.r3.s32; ctx.r31.u64=ctx.r3.u64;
    ctx.r3.u64=REX_LOAD_U32(kFactory); ctx.r4.u64=0; ctx.r5.u64=target;
    ctx.r6.u64=ctx.r7.u64=0; ctx.r8.u64=1; ctx.r9.s64=-1;
    Virtual(ctx,base,60,0x822CF394);
  } else {
    ctx.lr=0x822CF4AC; sub_828BF810(ctx,base);
    ctx.r30.u64=REX_LOAD_U32(ctx.r3.u8 ? 0x82B0B454u : 0x82B0B45Cu); width=ctx.r30.s32;
    ctx.lr=0x822CF4D0; sub_828BF810(ctx,base);
    ctx.r31.u64=REX_LOAD_U32(ctx.r3.u8 ? 0x82B0B458u : 0x82B0B460u); height=ctx.r31.s32;
  }
  REX_STORE_U64(stack+104,uint64_t(int64_t(width))); REX_STORE_U64(stack+112,uint64_t(int64_t(height)));
  const auto half=Scalar(base,0x82000D74);
  const float u=float(double(half)/float(width)), v=float(double(half)/float(height));
  ctx.f31.f64=u; ctx.f30.f64=v;
  ctx.r3.u64=REX_LOAD_U32(postfx+108); ctx.r4.u64=2; ctx.r5.u64=1; ctx.r6.u64=technique;
  ctx.lr=0x822CF3E0; sub_828C6568(ctx,base);
  ctx.r3.u64=REX_LOAD_U32(postfx+108); ctx.r4.u64=pass;
  ctx.lr=0x822CF3EC; sub_828C64C8(ctx,base);
  ctx.r30.u64=REX_LOAD_U32(ctx.r13.u32); ctx.r31.u64=1708;
  const uint32_t nesting=ctx.r30.u32+ctx.r31.u32;
  const uint32_t entered=REX_LOAD_U32(nesting)+1u;
  REX_STORE_U32(nesting,entered);
  if (entered==1) { ctx.r3.u64=1; ctx.lr=0x822CF410; sub_828CD498(ctx,base); }
  REX_STORE_U32(stack+92, stack+96);
  Append(base,stack+96,u,v);
  const auto remaining=REX_LOAD_U32(nesting)-1u;
  REX_STORE_U32(nesting,remaining);
  if (!remaining) { ctx.lr=0x822CF460; finish(ctx,base,postfx,target,technique,pass); }
  ctx.r3.u64=REX_LOAD_U32(postfx+108); ctx.lr=0x822CF468; sub_828C6500(ctx,base);
  ctx.r3.u64=REX_LOAD_U32(postfx+108); ctx.lr=0x822CF470; sub_828C60A0(ctx,base);
  if (target) {
    ctx.r3.u64=REX_LOAD_U32(kFactory); ctx.r4.u64=ctx.r5.u64=0; ctx.r6.s64=-1;
    Virtual(ctx,base,64,0x822CF498);
  }
  ctx.f30.u64=REX_LOAD_U64(caller-80); ctx.f31.u64=REX_LOAD_U64(caller-72);
}
}  // namespace scene_fullscreen
