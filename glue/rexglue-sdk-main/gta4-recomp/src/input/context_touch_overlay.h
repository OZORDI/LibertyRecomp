#pragma once

#include <rex/ui/imgui_dialog.h>
#include <rex/ui/immediate_drawer.h>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "input/context_touch_draw.h"
#include "input/context_touch_editor_mouse.h"

namespace gta4::input {

class ContextTouchOverlay final : public rex::ui::ImGuiDialog {
 public:
  // |icon_directories| are searched in order for <icon id>.png, so a user
  // override folder can precede the bundled set. |hud_font_atlas| is the
  // bundled FONT1 atlas; labels fall back to the ImGui font without it.
  explicit ContextTouchOverlay(rex::ui::ImGuiDrawer* drawer,
                               rex::ui::ImmediateDrawer* immediate = nullptr,
                               std::vector<std::filesystem::path> icon_directories = {},
                               std::filesystem::path hud_font_atlas = {},
                               rex::ui::Window* window = nullptr);
  void SetIconResolver(ContextTouchIconResolver resolver, void* context = nullptr) noexcept;
  bool WantsContinuousRepaint() const override { return repaint_needed_; }

 protected:
  void OnDraw(ImGuiIO& io) override;

 private:
  bool repaint_needed_ = false;
  static bool ResolveIcon(void* context, std::string_view id, ContextTouchIcon* icon);
  rex::ui::ImmediateTexture* LoadIcon(std::string_view id);
  const ContextTouchHudFont* LoadHudFont();
  rex::ui::ImmediateDrawer* immediate_ = nullptr;
  std::vector<std::filesystem::path> icon_directories_;
  std::unordered_map<std::string, std::unique_ptr<rex::ui::ImmediateTexture>> icons_;
  size_t decoded_icon_bytes_ = 0;
  std::filesystem::path hud_font_atlas_;
  std::unique_ptr<rex::ui::ImmediateTexture> hud_font_texture_;
  ContextTouchHudFont hud_font_;
  bool hud_font_attempted_ = false;
  ContextTouchIconResolver icon_resolver_ = nullptr;
  void* icon_context_ = nullptr;
  std::unique_ptr<ContextTouchEditorMouse> editor_mouse_;
};

}  // namespace gta4::input
