#pragma once
#include <rex/graphics/gta4_native/title_commands.h>

namespace rex::graphics::gta4_native {
// The three draw-free reductions in generated sub_822CFC00 bind a 4-sample
// view with integer-divided dimensions. Each sample is an adjacent texel of
// the previous single-sample producer. An odd trailing row/column is excluded;
// it is not stretched into the smaller image. Native placeholder placement
// addresses do not describe that relationship.
inline bool IsPostFxDownsampleView(const SurfaceDescriptor& content,
                                  const SurfaceDescriptor& requested) noexcept {
  return content.handle && requested.handle && content.handle != requested.handle &&
      content.sample_type == 0 && requested.sample_type == 2 &&
      content.width && content.height && content.width <= 16384 && content.height <= 16384 &&
      requested.width && requested.height && content.format == requested.format &&
      content.width / 2 == requested.width && content.height / 2 == requested.height;
}
}  // namespace rex::graphics::gta4_native
