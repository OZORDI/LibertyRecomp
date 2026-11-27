#pragma once
#include <string_view>

namespace gta4::renderer {
// One default is shared by startup and the frontend's automatic selection.
#if REX_PLATFORM_MAC && !REX_PLATFORM_IOS
inline constexpr std::string_view kDefaultPlugin = "gta4-metal";
#else
inline constexpr std::string_view kDefaultPlugin = "gta4-native";
#endif
}  // namespace gta4::renderer
