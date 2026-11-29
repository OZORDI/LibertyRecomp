#include "input/context_touch_draw.h"

#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <cstdint>

namespace gta4::input {
namespace {

// HUD palette from retail common/data/hudcolor.dat ([HD] block).
struct HudRgb {
  int r, g, b;
};
constexpr HudRgb kHudWhite{225, 225, 225};      // HUD_COLOUR_WHITE
constexpr HudRgb kHudPureWhite{255, 255, 255};  // HUD_COLOUR_PURE_WHITE
constexpr HudRgb kHudBlack{0, 0, 0};            // HUD_COLOUR_BLACK
constexpr HudRgb kHudBlue{74, 148, 160};        // HUD_COLOUR_BLUE
constexpr HudRgb kHudBlueLight{151, 201, 206};  // HUD_COLOUR_BLUELIGHT
constexpr HudRgb kHudBlueDark{51, 105, 114};    // HUD_COLOUR_BLUEDARK
constexpr HudRgb kHudBezel{40, 40, 40};         // HUD_COLOUR_MENU_BLUE_EXTRA_DARK

// hud.dat draws HUD_RADAR at alpha 150. Control fills sit just under that so
// the world stays readable through the larger controls.
constexpr float kFillAlpha = 125.0f;
constexpr float kPressedFillAlpha = 175.0f;

// FONT1 main range from retail common/data/fonts.dat (FONT_ID 0): the [MAP]
// cell of each printable ASCII character and its width, 32 - [PROP]. Cells
// the face leaves unmapped are -1.
struct HudGlyph {
  int16_t cell;
  uint8_t width;
};
constexpr std::array<HudGlyph, 95> kHudGlyphs = {{
    {-1,0}, {0,6}, {1,9}, {2,17}, {3,20}, {4,16}, {5,22}, {6,5}, {7,9}, {8,9}, {-1,0}, {9,19},
    {10,9}, {11,12}, {12,7}, {13,13}, {14,17}, {15,11}, {16,17}, {17,17}, {18,18}, {19,17}, {20,17}, {21,16},
    {22,18}, {23,18}, {24,7}, {25,6}, {26,19}, {27,20}, {28,19}, {29,15}, {30,23}, {31,21}, {32,20}, {33,19},
    {34,20}, {35,18}, {36,18}, {37,19}, {38,20}, {39,8}, {40,16}, {41,21}, {42,18}, {43,24}, {44,22}, {45,19},
    {46,20}, {47,21}, {48,20}, {49,18}, {50,19}, {51,20}, {52,20}, {53,29}, {54,19}, {55,18}, {56,18}, {-1,0},
    {57,13}, {-1,0}, {-1,0}, {-1,0}, {-1,0}, {58,16}, {59,17}, {60,16}, {61,17}, {62,17}, {63,11}, {64,17},
    {65,17}, {66,7}, {67,10}, {68,17}, {69,8}, {70,28}, {71,17}, {72,17}, {73,17}, {74,16}, {75,12}, {76,16},
    {77,11}, {78,18}, {79,17}, {80,26}, {81,17}, {82,17}, {83,15}, {-1,0}, {-1,0}, {-1,0}, {-1,0},
}};
constexpr float kHudCellWidth = 32.0f;
constexpr float kHudRowPitch = 40.0f;
constexpr float kHudAtlasExtent = 512.0f;
constexpr int kHudColumns = 16;
// sub_821F5028 samples rows 4.0 to 39.5 of each 40-pixel cell.
constexpr float kHudGlyphTop = 4.0f;
constexpr float kHudGlyphBottom = 39.5f;
constexpr float kHudSpaceWidth = 8.0f;  // [WHITESPACE]

const HudGlyph* FindHudGlyph(char character) noexcept {
  const auto code = static_cast<unsigned char>(character);
  if (code < 32 || code > 126) return nullptr;
  const auto& glyph = kHudGlyphs[code - 32];
  return glyph.cell >= 0 ? &glyph : nullptr;
}

class LabelPainter {
 public:
  LabelPainter(ImDrawList* draw, ImFont* font, float font_size, const ContextTouchHudFont* hud)
      : draw_(draw), font_(font), font_size_(font_size),
        hud_(hud && hud->texture ? hud : nullptr) {}

  // Largest label height (HUD glyph height, or ImGui font size) that fits.
  float Fit(std::string_view text, float max_width, float max_height) const {
    if (text.empty() || !(max_width > 0.0f) || !(max_height > 0.0f)) return 0.0f;
    if (hud_) {
      const float unit = MeasureContextTouchHudText(text, 1.0f);
      return unit > 0.0f ? std::min(max_height, max_width / unit) : 0.0f;
    }
    const float natural = Width(text, font_size_);
    return natural > 0.0f ? std::min(font_size_, font_size_ * max_width / natural) : font_size_;
  }

  float Width(std::string_view text, float height) const {
    if (hud_) return MeasureContextTouchHudText(text, height);
    return font_->CalcTextSizeA(height, FLT_MAX, 0.0f, text.data(), text.data() + text.size()).x;
  }

  // HUD text keeps the game's dark drop shadow for contrast over the world.
  void Paint(std::string_view text, ImVec2 center, float height, ImU32 color, ImU32 shadow) const {
    if (text.empty() || !std::isfinite(height) || height <= 0.0f) return;
    const float width = Width(text, height);
    const ImVec2 origin(center.x - width * 0.5f, center.y - height * 0.5f);
    const float offset = std::max(1.0f, height * 0.05f);
    PaintAt(text, ImVec2(origin.x + offset, origin.y + offset), height, shadow);
    PaintAt(text, origin, height, color);
  }

 private:
  void PaintAt(std::string_view text, ImVec2 origin, float height, ImU32 color) const {
    if (!hud_) {
      draw_->AddText(font_, height, origin, color, text.data(), text.data() + text.size());
      return;
    }
    const float scale = height / (kHudGlyphBottom - kHudGlyphTop);
    float x = origin.x;
    for (const char character : text) {
      if (character == ' ') {
        x += kHudSpaceWidth * scale;
        continue;
      }
      const auto* glyph = FindHudGlyph(character);
      if (!glyph) continue;
      const float column = float(glyph->cell % kHudColumns) * kHudCellWidth;
      const float row = float(glyph->cell / kHudColumns) * kHudRowPitch;
      const float advance = float(glyph->width) * scale;
      draw_->AddImage(hud_->texture, ImVec2(x, origin.y), ImVec2(x + advance, origin.y + height),
                      ImVec2(column / kHudAtlasExtent, (row + kHudGlyphTop) / kHudAtlasExtent),
                      ImVec2((column + glyph->width) / kHudAtlasExtent,
                             (row + kHudGlyphBottom) / kHudAtlasExtent),
                      color);
      x += advance;
    }
  }

  ImDrawList* draw_;
  ImFont* font_;
  float font_size_;
  const ContextTouchHudFont* hud_;
};

void DrawIcon(ImDrawList* draw, const ContextTouchIcon& icon, ImVec2 center, float bound,
              ImU32 tint) {
  const float half_width = icon.aspect >= 1.0f ? bound : bound * icon.aspect;
  const float half_height = icon.aspect >= 1.0f ? bound / icon.aspect : bound;
  draw->AddImage(icon.texture, ImVec2(center.x - half_width, center.y - half_height),
                 ImVec2(center.x + half_width, center.y + half_height), icon.uv_min, icon.uv_max,
                 tint);
}

void DrawContextTouchLayer(ImDrawList* draw, ImFont* font, float font_size,
                             const ContextTouchLayout& layout, const ContextTouchOverlaySnapshot* input, float fade_alpha,
                             float logical_width, float logical_height,
                             ContextTouchIconResolver resolver, void* icon_context,
                             const ContextTouchHudFont* hud_font) {
  if (!draw || !font || !std::isfinite(font_size) || font_size <= 0.0f ||
      layout.mode == ContextTouchMode::kFrontend ||
      layout.mode == ContextTouchMode::kMap) return;
  const auto transform = BuildContextTouchOverlayTransform(layout.viewport,
                                                          logical_width, logical_height);
  if (!transform.valid) return;
  const float radius_scale = std::min(transform.scale_x, transform.scale_y);
  const float opacity = std::clamp(layout.opacity, 0.2f, 1.0f) *
                        std::clamp(fade_alpha, 0.0f, 1.0f);
  if (!std::isfinite(opacity) || opacity <= 0.0f) return;
  const auto color = [opacity](HudRgb rgb, float alpha) {
    return IM_COL32(rgb.r, rgb.g, rgb.b,
                    static_cast<int>(std::clamp(alpha * opacity, 0.0f, 255.0f)));
  };
  const auto point = [&](float x, float y) {
    return ImVec2(transform.offset_x + x * transform.scale_x,
                  transform.offset_y + y * transform.scale_y);
  };
  const LabelPainter labels(draw, font, font_size, hud_font);
  const ImU32 label_shadow = color(kHudBlack, 200.0f);

  // GTA IV radar construction: translucent dark face, a dark bezel ring with
  // a black keyline outside and a thin light line inside. Pressed controls
  // take the HUD blue used by the armour bar.
  const auto disc = [&](ImVec2 center, float radius, bool active) {
    const float bezel = std::max(2.0f, radius * 0.085f);
    const float line = std::max(1.0f, radius * 0.02f);
    draw->AddCircleFilled(center, radius, active ? color(kHudBlueDark, kPressedFillAlpha)
                                                 : color(kHudBlack, kFillAlpha), 0);
    draw->AddCircle(center, radius - bezel * 0.5f,
                    active ? color(kHudBlue, 235.0f) : color(kHudBezel, 215.0f), 0, bezel);
    draw->AddCircle(center, radius - bezel, active ? color(kHudBlueLight, 220.0f)
                                                   : color(kHudWhite, 110.0f), 0, line);
    draw->AddCircle(center, radius - line * 0.5f, color(kHudBlack, 230.0f), 0, line);
  };

  for (size_t i = 0; i < layout.control_count; ++i) {
    const auto& control = layout.controls[i];
    if (!control.visible || control.native_hud || control.kind == ContextTouchControlKind::kLookSurface) continue;
    const ImVec2 center = control.kind == ContextTouchControlKind::kMovementStick && (input && input->movement_owned)
        ? point((input ? input->movement_origin_x : 0.0f), (input ? input->movement_origin_y : 0.0f))
        : point(control.center_x, control.center_y);
    const float radius = control.radius * radius_scale;
    if (!std::isfinite(radius) || radius <= 0.0f) continue;
    const bool active = (input ? input->active[i] : 0) != 0;
    const std::string_view label(control.label.data());
    if (control.kind == ContextTouchControlKind::kActivitySurface) {
      const auto lo = point(control.minimum_x, control.minimum_y);
      const auto hi = point(control.maximum_x, control.maximum_y);
      const float rounding = radius * 0.18f;
      const float bezel = std::max(2.0f, radius * 0.05f);
      const float line = std::max(1.0f, radius * 0.012f);
      draw->AddRectFilled(lo, hi, active ? color(kHudBlueDark, 150.0f)
                                         : color(kHudBlack, 95.0f), rounding);
      draw->AddRect(ImVec2(lo.x + bezel * 0.5f, lo.y + bezel * 0.5f),
                    ImVec2(hi.x - bezel * 0.5f, hi.y - bezel * 0.5f),
                    active ? color(kHudBlue, 235.0f) : color(kHudBezel, 200.0f), rounding, 0, bezel);
      draw->AddRect(ImVec2(lo.x + bezel, lo.y + bezel), ImVec2(hi.x - bezel, hi.y - bezel),
                    active ? color(kHudBlueLight, 220.0f) : color(kHudWhite, 95.0f), rounding, 0, line);
      const float label_height = labels.Fit(label, (hi.x - lo.x) * 0.85f, radius * 0.24f);
      labels.Paint(label, ImVec2(center.x, lo.y + rounding + label_height * 0.5f), label_height,
                   color(kHudWhite, 245.0f), label_shadow);
      using G = TouchActivityGesture;
      const auto gesture = control.activity_gesture;
      const bool circular = gesture == G::kCircleRight;
      const bool horizontal = gesture == G::kAlternatingHorizontal || gesture == G::kHorizontalLeft;
      const bool vertical = gesture == G::kStrokeRight || gesture == G::kAlternatingVertical;
      const float length = radius * 0.55f, tip = radius * 0.15f;
      const ImU32 guide = color(kHudWhite, 170.0f);
      const ImU32 arrow = color(kHudWhite, 210.0f);
      if (circular) {
        draw->AddCircle(center, length, guide, 32, 2.0f);
        draw->AddTriangleFilled(ImVec2(center.x + length, center.y + tip),
            ImVec2(center.x + length - tip, center.y - tip),
            ImVec2(center.x + length + tip, center.y - tip), arrow);
      } else if (horizontal || vertical) {
        const ImVec2 a(center.x - (horizontal ? length : 0.0f), center.y - (vertical ? length : 0.0f));
        const ImVec2 b(center.x + (horizontal ? length : 0.0f), center.y + (vertical ? length : 0.0f));
        draw->AddLine(a, b, guide, 2.0f);
        if (horizontal) {
          draw->AddTriangleFilled(a, ImVec2(a.x+tip,a.y-tip), ImVec2(a.x+tip,a.y+tip), arrow);
          draw->AddTriangleFilled(b, ImVec2(b.x-tip,b.y-tip), ImVec2(b.x-tip,b.y+tip), arrow);
        } else {
          draw->AddTriangleFilled(a, ImVec2(a.x-tip,a.y+tip), ImVec2(a.x+tip,a.y+tip), arrow);
          draw->AddTriangleFilled(b, ImVec2(b.x-tip,b.y-tip), ImVec2(b.x+tip,b.y-tip), arrow);
        }
      } else {
        draw->AddCircle(center, length, color(kHudWhite, 130.0f), 24, 1.0f);
        draw->AddCircleFilled(center, tip, arrow, 16);
      }
      continue;
    }

    ContextTouchIcon icon;
    bool has_icon = false;
    if (resolver && control.icon_id[0]) {
      has_icon = resolver(icon_context, control.icon_id.data(), &icon) && icon.texture &&
                 std::isfinite(icon.aspect) && icon.aspect > 0.0f;
    }
    disc(center, radius, active);
    if (control.kind == ContextTouchControlKind::kMovementStick || control.kind == ContextTouchControlKind::kRightStick) {
      const bool right = control.kind == ContextTouchControlKind::kRightStick;
      // The movement stick ships without art; the base and thumb read on
      // their own, so no text label is drawn in place of a missing icon.
      if (has_icon) {
        DrawIcon(draw, icon, center, radius * 0.6f, color(kHudWhite, active ? 150.0f : 115.0f));
      }
      const float x = std::clamp(right ? (input ? input->right_x : 0.0f) : (input ? input->movement_x : 0.0f), -255.0f, 255.0f) / 255.0f;
      const float y = std::clamp(right ? (input ? input->right_y : 0.0f) : (input ? input->movement_y : 0.0f), -255.0f, 255.0f) / 255.0f;
      const ImVec2 thumb(center.x + x * radius * 0.55f, center.y + y * radius * 0.55f);
      const float thumb_radius = radius * 0.36f;
      const float ring = std::max(1.5f, radius * 0.035f);
      draw->AddCircleFilled(thumb, thumb_radius, color(kHudBlack, 150.0f), 0);
      draw->AddCircle(thumb, thumb_radius - ring * 0.5f,
                      active ? color(kHudBlueLight, 240.0f) : color(kHudWhite, 215.0f), 0, ring);
      continue;
    }
    if (has_icon) {
      DrawIcon(draw, icon, center, radius * 0.56f,
               active ? color(kHudPureWhite, 255.0f) : color(kHudWhite, 245.0f));
    } else if (!label.empty()) {
      const float height = labels.Fit(label, radius * 1.45f, radius * 0.42f);
      labels.Paint(label, center, height,
                   active ? color(kHudPureWhite, 255.0f) : color(kHudWhite, 245.0f), label_shadow);
    }
  }
}

}  // namespace

float MeasureContextTouchHudText(std::string_view text, float glyph_height) noexcept {
  if (!std::isfinite(glyph_height) || glyph_height <= 0.0f) return 0.0f;
  float width = 0.0f;
  for (const char character : text) {
    if (character == ' ') {
      width += kHudSpaceWidth;
    } else if (const auto* glyph = FindHudGlyph(character)) {
      width += glyph->width;
    }
  }
  return width * glyph_height / (kHudGlyphBottom - kHudGlyphTop);
}

void DrawContextTouchOverlay(ImDrawList* draw, ImFont* font, float font_size,
                             const ContextTouchOverlaySnapshot& snapshot,
                             float logical_width, float logical_height,
                             ContextTouchIconResolver resolver, void* icon_context,
                             const ContextTouchHudFont* hud_font) {
  if (!snapshot.visible) return;
  if (snapshot.outgoing_layout && snapshot.outgoing_alpha > 0.0f)
    DrawContextTouchLayer(draw, font, font_size, *snapshot.outgoing_layout, nullptr,
        snapshot.fade_alpha * snapshot.outgoing_alpha, logical_width, logical_height, resolver, icon_context,
        hud_font);
  DrawContextTouchLayer(draw, font, font_size, snapshot.layout, &snapshot,
      snapshot.fade_alpha * snapshot.layout_alpha, logical_width, logical_height, resolver, icon_context,
      hud_font);
}
}  // namespace gta4::input
