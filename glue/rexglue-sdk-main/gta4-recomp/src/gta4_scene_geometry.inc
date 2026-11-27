// Native geometry relationship evaluation. Generated .66:sub_828E7000 and
// .65:sub_828BFC00 are the reference; the model/material/pose caller stays live.
// This consumes selected geometry wrappers, not previously emitted commands.
namespace scene_geometry {
constexpr uint32_t kBufferSelector = 0x831C6214;
constexpr uint32_t kDevice = 0x831C22A4;
constexpr uint32_t kCachedDeclaration = 0x831C22A8;
constexpr uint32_t kCachedStreamWrapper = 0x831C2414;
constexpr uint32_t kPrimitiveTable = 0x82B0B4F4;

struct Counters {
  std::atomic<uint64_t> geometry{0}, indexed{0}, auxiliary{0};
};
Counters counters;

// Callees retain their original guest stack depth and caller addresses. This
// matters to caller-sensitive hooks and transient stack state below this leaf.
class GeometryFrame {
 public:
  GeometryFrame(PPCContext& ctx, uint8_t* base) : ctx_(ctx), base_(base) {
    ctx.r12.u64 = ctx.lr;
    StoreU32(base, ctx.r1.u32 - 8, ctx.r12.u32);
    StoreU64(base, ctx.r1.u32 - 24, ctx.r30.u64);
    StoreU64(base, ctx.r1.u32 - 16, ctx.r31.u64);
    const uint32_t next = ctx.r1.u32 - 112;
    StoreU32(base, next, ctx.r1.u32);
    ctx.r1.u32 = next;
  }
  ~GeometryFrame() {
    ctx_.r1.s64 += 112;
    ctx_.r12.u64 = LoadU32(base_, ctx_.r1.u32 - 8);
    ctx_.lr = ctx_.r12.u64;
    ctx_.r30.u64 = LoadU64(base_, ctx_.r1.u32 - 24);
    ctx_.r31.u64 = LoadU64(base_, ctx_.r1.u32 - 16);
  }
 private:
  PPCContext& ctx_;
  uint8_t* base_;
};

class IndexedFrame {
 public:
  IndexedFrame(PPCContext& ctx, uint8_t* base) : ctx_(ctx), base_(base) {
    ctx.r12.u64 = ctx.lr;
    ctx.lr = 0x828BFC08;
    __savegprlr_26(ctx, base);
    const uint32_t next = ctx.r1.u32 - 144;
    StoreU32(base, next, ctx.r1.u32);
    ctx.r1.u32 = next;
  }
  ~IndexedFrame() {
    ctx_.r1.s64 += 144;
    __restgprlr_26(ctx_, base_);
  }
 private:
  PPCContext& ctx_;
  uint8_t* base_;
};

void PublishIndexedGeometry(uint8_t* base, uint32_t device, uint32_t declaration, uint32_t vertex,
                            uint32_t indices, uint32_t topology, uint32_t count);

void IndexedBody(PPCContext& ctx, uint8_t* base) {
  const uint32_t primitive = ctx.r3.u32, declaration = ctx.r4.u32;
  const uint32_t vertex = ctx.r5.u32, indices = ctx.r6.u32;
  uint32_t count = ctx.r7.u32;
  IndexedFrame frame(ctx, base);
  ++counters.indexed;
  if (!count || int32_t(count) > int32_t(LoadU32(base, indices + 4)))
    count = LoadU32(base, indices + 4);
  ctx.r26.u64 = primitive; ctx.r27.u64 = indices; ctx.r28.u64 = count;
  ctx.r29.s64 = int32_t(kCachedStreamWrapper); ctx.r30.u64 = vertex; ctx.r31.s64 = -2095316992;

  // List construction records commands for later selector-filtered replay.
  // Live model execution already owns these wrappers and the selected range.
  if (!g_active_native_capture.active && !PhoneCaptureActive() && !TvDetailActive()) {
    const auto device = LoadU32(base, kDevice);
    const auto topology = LoadU32(base, kPrimitiveTable + primitive * sizeof(uint32_t));
    PublishIndexedGeometry(base, device, declaration, vertex, indices, topology, count);
    ctx.r3.u64 = device;
    ctx.r4.u64 = topology;
    ctx.r5.u64 = 0;
    ctx.r6.u64 = 0;
    ctx.r7.u64 = count;
    ctx.r8.u64 = 1;
    return;
  }

  if (declaration && declaration != LoadU32(base, kCachedDeclaration)) {
    ctx.r3.u64 = LoadU32(base, kDevice);
    ctx.r4.u64 = LoadU32(base, declaration);
    StoreU32(base, kCachedDeclaration, declaration);
    ctx.lr = 0x828BFC68;
    sub_82A42930(ctx, base);
  }
  ctx.r3.u64 = LoadU32(base, kDevice);
  ctx.r4.u64 = LoadU32(base, indices + 12);
  ctx.lr = 0x828BFC74;
  sub_82A3B7B0(ctx, base);

  ctx.r3.u64 = LoadU32(base, kDevice);
  ctx.r4.u64 = 0;
  ctx.r5.u64 = LoadU32(base, vertex + 28);
  ctx.r6.u64 = 0;
  ctx.r7.u64 = LoadU32(base, vertex + 12);
  ctx.r8.u64 = 1;
  StoreU32(base, kCachedStreamWrapper, vertex);
  ctx.lr = 0x828BFC94;
  sub_82A3B690(ctx, base);

  ctx.r3.u64 = LoadU32(base, kDevice);
  ctx.r4.u64 = LoadU32(base, kPrimitiveTable + primitive * sizeof(uint32_t));
  ctx.r5.u64 = 0; ctx.r6.u64 = 0; ctx.r7.u64 = count;
  ctx.lr = 0x828BFCB8;
  sub_82A3E348(ctx, base);
}

void GeometryBody(PPCContext& ctx, uint8_t* base) {
  const uint32_t geometry = ctx.r3.u32;
  GeometryFrame frame(ctx, base);
  ++counters.geometry;
  uint32_t selector = 0;
  if (LoadU32(base, geometry + 72)) selector = LoadU32(base, kBufferSelector);
  ctx.r31.u64 = geometry; ctx.r30.u64 = selector;
  const uint32_t auxiliary = LoadU32(base, geometry + 68);
  if (auxiliary) {
    ++counters.auxiliary;
    ctx.r3.u64 = 1; ctx.r4.u64 = auxiliary; ctx.r5.u64 = 0;
    ctx.r6.u64 = LoadU32(base, auxiliary + 12);
    ctx.lr = 0x828E704C;
    sub_828BEA58(ctx, base);
  }
  // Reread after auxiliary binding, just as the generated leaf does.
  ctx.r3.u64 = LoadU16(base, geometry + 54);
  ctx.r4.u64 = LoadU32(base, geometry + (auxiliary ? 64 : 4));
  ctx.r5.u64 = LoadU32(base, geometry + (selector + 3) * sizeof(uint32_t));
  ctx.r6.u64 = LoadU32(base, geometry + (selector + 7) * sizeof(uint32_t));
  ctx.r7.u64 = LoadU32(base, geometry + 44);
  ctx.lr = auxiliary ? 0x828E7074 : 0x828E70A8;
  sub_828BFC00(ctx, base);
  if (auxiliary) {
    ctx.r3.u64 = 1;
    ctx.lr = 0x828E707C;
    sub_828BEAA8(ctx, base);
  }
}
}  // namespace scene_geometry
