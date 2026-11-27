#pragma once
#include <rex/ppc/context.h>
#include <array>
#include <cstddef>
#include <bit>
#include <cstdint>
#include <span>

namespace gta4::scene_producer {
// RAGE uses position.xyz, normal.xyz, packed color and uv for these strips.
// The shader translator consumes big-endian title vertex data on every host.
template <size_t N = 4> struct ScreenVertices {
  using Vertex = std::array<uint32_t, 9>;
  std::array<Vertex, N> vertices{};

  void Set(std::size_t index, PPCContext& ctx) {
    ctx.fpscr.disableFlushMode();
    Vertex words{Float(ctx.f1.f64), Float(ctx.f2.f64), Float(ctx.f3.f64),
                 Float(ctx.f4.f64), Float(ctx.f5.f64), Float(ctx.f6.f64),
                 ctx.r9.u32, Float(ctx.f7.f64), Float(ctx.f8.f64)};
    if constexpr (std::endian::native == std::endian::little)
      for (auto& word : words) word = std::byteswap(word);
    vertices[index] = words;
  }
  std::span<const uint8_t> Bytes() const {
    return {reinterpret_cast<const uint8_t*>(vertices.data()), sizeof(vertices)};
  }
 private:
  static uint32_t Float(double value) { return std::bit_cast<uint32_t>(float(value)); }
};
}  // namespace gta4::scene_producer
