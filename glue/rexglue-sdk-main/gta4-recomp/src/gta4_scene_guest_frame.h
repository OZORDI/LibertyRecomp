#pragma once
// Included by native scene implementations after the PPC ABI and guest-access
// macros. Keep the real guest stack/save slots while host locals replace loops.
namespace scene_materials {
class GuestFrame {
 public:
  GuestFrame(PPCContext& ctx, uint8_t* base, uint32_t size, uint32_t return_address,
             PPCFunc* save, PPCFunc* restore)
      : ctx_(ctx), base_(base), stack_(ctx.r1.u64), restore_(restore) {
    ctx.r12.u64 = ctx.lr;
    ctx.lr = return_address;
    save(ctx, base);
    const uint32_t next = ctx.r1.u32 - size;
    REX_STORE_U32(next, ctx.r1.u32);
    ctx.r1.u32 = next;
  }
  ~GuestFrame() { ctx_.r1.u64 = stack_; restore_(ctx_, base_); }
  GuestFrame(const GuestFrame&) = delete;
  GuestFrame& operator=(const GuestFrame&) = delete;
 private:
  PPCContext& ctx_;
  uint8_t* base_;
  uint64_t stack_;
  PPCFunc* restore_;
};
}  // namespace scene_materials
