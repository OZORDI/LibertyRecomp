// AA reactivity measures color instability, independently of geometry motion.
// Motion quality (when supplied) distinguishes exact object/environment motion
// from the AA-only camera estimate written by liberty_temporal_finalize_inputs.
// Transparent layers preserve the opaque motion/depth beneath them. Missing
// geometry uses our previous-depth sentinel and never means stationary.
bool liberty_coverage_finite(float value) {
  // Keep this classification valid even when the library enables fast math.
  return (as_type<uint>(value) & 0x7f800000u) != 0x7f800000u;
}
bool liberty_coverage_depth(float value) {
  return liberty_coverage_finite(value) && value >= 0 && value <= 1;
}
// result[0]: hard-failure flags (non-finite data). With a quality image,
// result[1] counts pixels without any correspondence and result[2] counts
// camera-only estimates; without one, invalid previous depth is a hard flag.
kernel void liberty_temporal_motion_coverage(
    texture2d<float, access::read> reactive [[texture(0)]],
    texture2d<float, access::read> motion [[texture(1)]],
    texture2d<float, access::read> depth [[texture(2)]],
    texture2d<float, access::read> previous_depth [[texture(3)]],
    texture2d<float, access::read> quality [[texture(4)]],
    device atomic_uint* result [[buffer(0)]],
    constant uint& check_quality [[buffer(1)]],
    uint2 pixel [[thread_position_in_grid]], uint lane [[thread_index_in_threadgroup]]) {
  threadgroup atomic_uint tile[3];
  if (lane < 3) atomic_store_explicit(&tile[lane], 0u, memory_order_relaxed);
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (pixel.x < motion.get_width() && pixel.y < motion.get_height()) {
    uint flags = 0;
    const float mask = reactive.read(pixel).r;
    const float2 velocity = motion.read(pixel).xy;
    if (!liberty_coverage_finite(mask)) flags |= 1u;
    if (!liberty_coverage_finite(velocity.x) || !liberty_coverage_finite(velocity.y))
      flags |= 2u;
    if (!liberty_coverage_depth(depth.read(pixel).r)) flags |= 4u;
    if (check_quality) {
      const float q = quality.read(pixel).r;
      if (!liberty_coverage_finite(q)) flags |= 16u;
      else if (q > 0.75f) atomic_fetch_add_explicit(&tile[1], 1u, memory_order_relaxed);
      else if (q > 0.25f) atomic_fetch_add_explicit(&tile[2], 1u, memory_order_relaxed);
    } else if (!liberty_coverage_depth(previous_depth.read(pixel).r)) {
      flags |= 8u;
    }
    if (flags) atomic_fetch_or_explicit(&tile[0], flags, memory_order_relaxed);
  }
  threadgroup_barrier(mem_flags::mem_threadgroup);
  if (lane == 0) {
    const uint flags = atomic_load_explicit(&tile[0], memory_order_relaxed);
    const uint invalid = atomic_load_explicit(&tile[1], memory_order_relaxed);
    const uint estimated = atomic_load_explicit(&tile[2], memory_order_relaxed);
    if (flags) atomic_fetch_or_explicit(&result[0], flags, memory_order_relaxed);
    if (invalid) atomic_fetch_add_explicit(&result[1], invalid, memory_order_relaxed);
    if (estimated) atomic_fetch_add_explicit(&result[2], estimated, memory_order_relaxed);
  }
}
