#pragma once

#include <string_view>
#include <imgui.h>

#include "input/context_touch_controls.h"

namespace gta4::input {

struct ContextTouchIcon {
  ImTextureID texture{};
  ImVec2 uv_min{0.0f, 0.0f};
  ImVec2 uv_max{1.0f, 1.0f};
  float aspect = 1.0f;
};

using ContextTouchIconResolver = bool (*)(void* context, std::string_view id,
                                        ContextTouchIcon* icon);

// GTA IV FONT1 (the standard HUD face) laid out the way the game addresses
// it: 16 columns of 32x40 source-pixel cells in a 512-unit square atlas.
// Any square downsample of the bundled atlas keeps the same UVs.
struct ContextTouchHudFont {
  ImTextureID texture{};
};

// Width of |text| in the HUD face when each glyph is |glyph_height| tall.
// Characters the face does not map are skipped.
float MeasureContextTouchHudText(std::string_view text, float glyph_height) noexcept;

// No global ImGui state, frame ownership, guest memory, or input access.
// Without |hud_font|, labels fall back to |font|.
void DrawContextTouchOverlay(ImDrawList* draw, ImFont* font, float font_size,
                             const ContextTouchOverlaySnapshot& snapshot,
                             float logical_width, float logical_height,
                             ContextTouchIconResolver resolver = nullptr,
                             void* icon_context = nullptr,
                             const ContextTouchHudFont* hud_font = nullptr);

}  // namespace gta4::input
