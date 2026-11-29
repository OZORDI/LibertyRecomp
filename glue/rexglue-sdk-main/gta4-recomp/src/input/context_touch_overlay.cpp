#include "input/context_touch_overlay.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <vector>
#include <rex/input/absolute_pointer.h>
#include <rex/logging.h>
#include <rex/ui/image_decode.h>


namespace gta4::input {
namespace {

constexpr size_t kMaxIconFileBytes = 4194304;
constexpr size_t kMaxDecodedIconBytes = 33554432;
constexpr int kMaxIconExtent = 1024;
// The bundled FONT1 atlas is 2048 square. The UI textures have no mipmaps,
// so it is box-filtered once to 1024, close to the on-screen label scale.
constexpr int kHudFontSourceExtent = 2048;
constexpr int kHudFontExtent = 1024;
constexpr size_t kMaxHudFontFileBytes = 16777216;

std::vector<uint8_t> ReadFileBytes(const std::filesystem::path& path, size_t max_bytes) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) return {};
  const auto length = file.tellg();
  if (length <= 0 || static_cast<uint64_t>(length) > max_bytes) return {};
  std::vector<uint8_t> bytes(static_cast<size_t>(length));
  file.seekg(0);
  if (!file.read(reinterpret_cast<char*>(bytes.data()), length)) return {};
  return bytes;
}

// "weapon_<type>" names a per-weapon icon an override folder may supply.
bool IsWeaponTypeIcon(std::string_view id) {
  constexpr std::string_view prefix = "weapon_";
  return id.size() > prefix.size() && id.starts_with(prefix) &&
         std::all_of(id.begin() + prefix.size(), id.end(),
                     [](unsigned char c) { return std::isdigit(c); });
}

}  // namespace

ContextTouchOverlay::ContextTouchOverlay(rex::ui::ImGuiDrawer* drawer,
                                         rex::ui::ImmediateDrawer* immediate,
                                         std::vector<std::filesystem::path> icon_directories,
                                         std::filesystem::path hud_font_atlas,
                                         rex::ui::Window* window)
    : ImGuiDialog(drawer), immediate_(immediate),
      icon_directories_(std::move(icon_directories)), hud_font_atlas_(std::move(hud_font_atlas)) {
  std::erase_if(icon_directories_, [](const auto& path) { return path.empty(); });
  if (window) editor_mouse_ = std::make_unique<ContextTouchEditorMouse>(window);
}

void ContextTouchOverlay::SetIconResolver(ContextTouchIconResolver resolver, void* context) noexcept {
  icon_resolver_ = resolver;
  icon_context_ = context;
}

rex::ui::ImmediateTexture* ContextTouchOverlay::LoadIcon(std::string_view id) {
  const std::string key(id);
  auto found = icons_.find(key);
  if (found == icons_.end()) {
    if (icons_.size() >= 256) return nullptr;
    std::unique_ptr<rex::ui::ImmediateTexture> texture;
    for (const auto& directory : icon_directories_) {
      const auto bytes = ReadFileBytes(directory / (key + ".png"), kMaxIconFileBytes);
      if (bytes.empty()) continue;
      int width = 0, height = 0;
      const auto rgba = rex::ui::DecodeImageRGBA(bytes.data(), bytes.size(), width, height,
                                                 kMaxIconExtent, kMaxIconExtent);
      if (rgba.empty() || width <= 0 || height <= 0 ||
          rgba.size() > kMaxDecodedIconBytes - decoded_icon_bytes_) continue;
      texture = immediate_->CreateTexture(static_cast<uint32_t>(width), static_cast<uint32_t>(height),
                                          rex::ui::ImmediateTextureFilter::kLinear, false, rgba.data());
      if (texture) {
        decoded_icon_bytes_ += rgba.size();
        break;
      }
    }
    found = icons_.emplace(key, std::move(texture)).first;
  }
  return found->second.get();
}

bool ContextTouchOverlay::ResolveIcon(void* context, std::string_view id, ContextTouchIcon* icon) {
  auto& self = *static_cast<ContextTouchOverlay*>(context);
  if (!icon || !self.immediate_ || self.icon_directories_.empty() || id.empty() ||
      !std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '_'; })) return false;
  auto* texture = self.LoadIcon(id);
  // No per-weapon art is bundled; the selector shows the weapon wheel.
  if (!texture && IsWeaponTypeIcon(id)) texture = self.LoadIcon("weapon_wheel");
  if (!texture) return false;
  icon->texture = static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(texture));
  icon->aspect = float(texture->width) / float(texture->height);
  return true;
}

const ContextTouchHudFont* ContextTouchOverlay::LoadHudFont() {
  if (!hud_font_attempted_) {
    hud_font_attempted_ = true;
    if (immediate_ && !hud_font_atlas_.empty()) {
      const auto bytes = ReadFileBytes(hud_font_atlas_, kMaxHudFontFileBytes);
      int width = 0, height = 0;
      const auto rgba = bytes.empty() ? std::vector<uint8_t>{}
          : rex::ui::DecodeImageRGBA(bytes.data(), bytes.size(), width, height,
                                     kHudFontSourceExtent, kHudFontSourceExtent);
      if (width == kHudFontSourceExtent && height == kHudFontSourceExtent &&
          rgba.size() == size_t(width) * size_t(height) * 4) {
        std::vector<uint8_t> reduced(size_t(kHudFontExtent) * kHudFontExtent * 4);
        for (int y = 0; y < kHudFontExtent; ++y) {
          for (int x = 0; x < kHudFontExtent; ++x) {
            const size_t top = (size_t(y) * 2 * width + size_t(x) * 2) * 4;
            const size_t bottom = top + size_t(width) * 4;
            for (int channel = 0; channel < 4; ++channel) {
              reduced[(size_t(y) * kHudFontExtent + x) * 4 + channel] = static_cast<uint8_t>(
                  (rgba[top + channel] + rgba[top + 4 + channel] + rgba[bottom + channel] +
                   rgba[bottom + 4 + channel] + 2) / 4);
            }
          }
        }
        hud_font_texture_ = immediate_->CreateTexture(kHudFontExtent, kHudFontExtent,
            rex::ui::ImmediateTextureFilter::kLinear, false, reduced.data());
      }
      if (hud_font_texture_) {
        hud_font_.texture =
            static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(hud_font_texture_.get()));
      } else {
        REXLOG_WARN("gta4-touch: HUD font atlas unavailable at {}; labels use the UI font",
                    hud_font_atlas_.string());
      }
    }
  }
  return hud_font_.texture ? &hud_font_ : nullptr;
}

void ContextTouchOverlay::OnDraw(ImGuiIO& io) {
  const auto snapshot = GetContextTouchDrawableOverlaySnapshot();
  repaint_needed_ = snapshot.visible && snapshot.layout.mode != ContextTouchMode::kFrontend &&
                    snapshot.layout.mode != ContextTouchMode::kMap;
  if (!repaint_needed_ && !snapshot.outgoing_layout) return;
  DrawContextTouchOverlay(ImGui::GetForegroundDrawList(), ImGui::GetFont(), ImGui::GetFontSize(),
                          snapshot, io.DisplaySize.x, io.DisplaySize.y,
                          icon_resolver_ ? icon_resolver_ : ResolveIcon,
                          icon_resolver_ ? icon_context_ : this, LoadHudFont());
}

}  // namespace gta4::input
