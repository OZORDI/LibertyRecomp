#pragma once

#include <cstddef>
#include <cstring>
#include <rex/graphics/gta4_native/title_commands.h>

namespace rex::graphics::gta4_native::scene {
// Only effective draws consume model/material/pose and bound-allocation
// evidence. State updates retain their existing ordered title semantics and
// execution provenance, but do not rescan every bound asset. Unknown transports
// keep the full capture contract, including nested diagnostic/replay envelopes.
inline bool RequiresDrawContext(uint32_t abi, const void* command, size_t size) noexcept {
  if (abi != kTitleCommandAbi || !command || size < sizeof(CommandHeader)) return true;
  CommandHeader header;
  std::memcpy(&header, command, sizeof(header));
  if (header.size != size || uint32_t(header.type) > uint32_t(CommandType::kQueryTemporalUpscaler))
    return true;
  return header.type == CommandType::kDrawPrimitive ||
         header.type == CommandType::kDrawPrimitiveUp ||
         header.type == CommandType::kDrawIndexedPrimitive;
}
}  // namespace rex::graphics::gta4_native::scene
