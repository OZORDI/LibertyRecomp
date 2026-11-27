#include "input/context_touch_settings.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>
#include <vector>

namespace gta4::input {
namespace {

struct Placement {
  ContextTouchMode mode{};
  TouchAction action{};
  bool portrait = false;
  bool left_handed = false;
  bool large_screen = false;
  float x = 0.0f;
  float y = 0.0f;
  float radius = 0.0f;
};

constexpr size_t kMaxPlacements = 1024;

std::mutex g_mutex;
ContextTouchPreferences g_preferences;
std::vector<Placement> g_placements;
std::filesystem::path g_path;
std::atomic<bool> g_editor{false};
bool g_dirty = false;
uint64_t g_revision = 0;
std::mutex g_write_mutex;
std::condition_variable g_save_requested;

class SettingsWriter {
 public:
  SettingsWriter() : thread_([this] { Run(); }) {}
  ~SettingsWriter() {
    {
      std::lock_guard lock(g_mutex);
      stopping_ = true;
    }
    g_save_requested.notify_one();
    thread_.join();
  }

 private:
  void Run() {
    std::unique_lock lock(g_mutex);
    while (!stopping_) {
      g_save_requested.wait(lock, [this] { return stopping_ || (g_dirty && !g_path.empty()); });
      if (stopping_) break;
      // Batch a burst of placement edits without postponing a save indefinitely.
      g_save_requested.wait_for(lock, std::chrono::milliseconds(100), [this] { return stopping_; });
      if (stopping_) break;
      lock.unlock();
      const bool saved = FlushContextTouchSettings();
      lock.lock();
      if (!saved)
        g_save_requested.wait_for(lock, std::chrono::seconds(1), [this] { return stopping_; });
    }
    lock.unlock();
    FlushContextTouchSettings();
  }

  bool stopping_ = false;
  std::thread thread_;
};

void MarkDirtyLocked() {
  ++g_revision;
  g_dirty = true;
  g_save_requested.notify_one();
}

float Bounded(float value, float low, float high, float fallback) {
  return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
}

ContextTouchPreferences Sanitize(ContextTouchPreferences p) {
  p.button_scale = Bounded(p.button_scale, 0.65f, 1.8f, 1.0f);
  p.opacity = Bounded(p.opacity, 0.2f, 1.0f, 0.65f);
  p.camera_sensitivity = Bounded(p.camera_sensitivity, 0.1f, 3.0f, 1.0f);
  p.aim_sensitivity = Bounded(p.aim_sensitivity, 0.05f, 1.5f, 0.35f);
  p.vehicle_sensitivity = Bounded(p.vehicle_sensitivity, 0.1f, 3.0f, 1.0f);
  p.flight_sensitivity = Bounded(p.flight_sensitivity, 0.1f, 3.0f, 1.0f);
  return p;
}

bool SameProfile(const Placement& p, const ContextTouchLayout& layout) {
  const bool portrait = layout.viewport.safe_height > layout.viewport.safe_width;
  const bool large = std::min(layout.viewport.safe_width, layout.viewport.safe_height) >= 600.0f;
  return p.mode == layout.mode && p.portrait == portrait && p.large_screen == large &&
         p.left_handed == g_preferences.left_handed;
}

bool ValidPlacement(const Placement& p) {
  return p.mode > ContextTouchMode::kDisabled && p.mode <= ContextTouchMode::kMap &&
         p.action > TouchAction::kNone && p.action < TouchAction::kCount &&
         p.action != TouchAction::kScript && std::isfinite(p.x) && std::isfinite(p.y) &&
         std::isfinite(p.radius) && p.x >= 0.0f && p.x <= 1.0f && p.y >= 0.0f && p.y <= 1.0f &&
         p.radius > 0.0f && p.radius <= 0.3f;
}

void Place(ContextTouchControl& c, const ContextTouchViewport& v, const Placement& p) {
  const float edge = std::min(v.safe_width, v.safe_height);
  const float maximum = edge * 0.25f;
  const float minimum = std::min(maximum, v.host_space ? 24.0f : edge * 0.04f);
  c.radius = std::clamp(p.radius * edge, minimum, maximum);
  c.center_x = std::clamp(v.safe_x + p.x * v.safe_width,
                         v.safe_x + c.radius, v.safe_x + v.safe_width - c.radius);
  c.center_y = std::clamp(v.safe_y + p.y * v.safe_height,
                         v.safe_y + c.radius, v.safe_y + v.safe_height - c.radius);
  c.minimum_x = c.center_x - c.radius;
  c.maximum_x = c.center_x + c.radius;
  c.minimum_y = c.center_y - c.radius;
  c.maximum_y = c.center_y + c.radius;
}

bool Overlaps(const ContextTouchControl& a, const ContextTouchControl& b) {
  if (!a.visible || !b.visible || a.kind == ContextTouchControlKind::kLookSurface ||
      b.kind == ContextTouchControlKind::kLookSurface) return false;
  const float dx = a.center_x - b.center_x;
  const float dy = a.center_y - b.center_y;
  const float sum = a.radius + b.radius;
  return dx * dx + dy * dy < sum * sum;
}

using ReplaceFile = void (*)(const std::filesystem::path&, const std::filesystem::path&,
                             std::error_code&);

std::filesystem::path PreviousSettingsPath(std::filesystem::path path) {
  path += ".previous";
  return path;
}

void PublishSettingsFile(const std::filesystem::path& temporary, const std::filesystem::path& path,
                         std::error_code& error) {
  std::filesystem::rename(temporary, path, error);
  if (error != std::errc::file_exists) return;

  // libnx filesystems can only rename to an unused name. Keep a complete
  // readable version through both renames, including interruption between them.
  std::error_code recovery;
  if (!std::filesystem::is_regular_file(path, recovery)) return;
  auto previous = PreviousSettingsPath(path);
  std::filesystem::remove(previous, recovery);
  if (recovery) return;
  std::filesystem::rename(path, previous, error);
  if (error) return;
  std::filesystem::rename(temporary, path, error);
  if (error) std::filesystem::rename(previous, path, recovery);
}

bool WriteSettings(const std::filesystem::path& path, const ContextTouchPreferences& p,
                   const std::vector<Placement>& placements, ReplaceFile replace) {
  std::error_code error;
  if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path(), error);
  if (error) return false;
  std::ostringstream file;
  file << std::setprecision(9) << "liberty-touch 1\npreferences " << p.button_scale << ' '
       << p.opacity << ' ' << p.camera_sensitivity << ' ' << p.aim_sensitivity << ' '
       << p.vehicle_sensitivity << ' ' << p.flight_sensitivity << ' ' << p.left_handed << ' '
       << p.floating_stick << ' ' << p.invert_camera_y << ' ' << p.haptics << '\n';
  for (const auto& item : placements) {
    file << "placement " << static_cast<unsigned>(item.mode) << ' '
         << static_cast<unsigned>(item.action) << ' ' << item.portrait << ' '
         << item.left_handed << ' ' << item.large_screen << ' ' << item.x << ' ' << item.y
         << ' ' << item.radius << '\n';
  }
  if (!file) return false;
  const std::string contents = file.str();
  // Exclusive creation also isolates concurrent app instances and leftover
  // files from interrupted saves. All candidates are on the destination volume.
  auto ticket = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
  std::filesystem::path temporary;
  std::FILE* output;
  do {
    temporary = path;
    temporary += ".tmp." + std::to_string(ticket++);
#ifdef _WIN32
    output = _wfopen(temporary.c_str(), L"wbx");
#else
    output = std::fopen(temporary.c_str(), "wbx");
#endif
  } while (!output && errno == EEXIST);
  if (!output) return false;
  const bool written = std::fwrite(contents.data(), 1, contents.size(), output) == contents.size();
  const bool closed = std::fclose(output) == 0;
  if (written && closed) {
    // Both names are on the same volume. A failed replacement leaves the
    // previously committed file available for the next launch.
    replace(temporary, path, error);
    if (!error) return true;
  }
  std::filesystem::remove(temporary, error);
  return false;
}

// g_write_mutex serializes publication, including a switch of configuration path.
bool SavePendingSettings(ReplaceFile replace = PublishSettingsFile) {
  std::unique_lock lock(g_mutex);
  if (!g_dirty) return true;
  if (g_path.empty()) return false;
  const auto revision = g_revision;
  const auto path = g_path;
  const auto preferences = g_preferences;
  const auto placements = g_placements;
  lock.unlock();
  if (!WriteSettings(path, preferences, placements, replace)) return false;
  lock.lock();
  if (revision == g_revision) g_dirty = false;
  return true;
}

}  // namespace

void ConfigureContextTouchSettings(const std::filesystem::path& path) noexcept {
  try {
    static SettingsWriter worker;
    std::lock_guard writer(g_write_mutex);
    std::unique_lock lock(g_mutex);
    if (g_path == path) return;
    while (g_dirty && !g_path.empty()) {
      lock.unlock();
      if (!SavePendingSettings()) return;
      lock.lock();
    }
    g_path = path;
    g_preferences = {};
    g_placements.clear();
    g_dirty = false;
    std::ifstream file(path);
    if (!file && !std::filesystem::exists(path)) file.open(PreviousSettingsPath(path));
    std::string magic;
    unsigned version = 0;
    if (!(file >> magic >> version) || magic != "liberty-touch" || version != 1) return;
    std::string line;
    std::getline(file, line);  // Remainder of the version header.
    size_t lines = 0;
    while (lines++ <= kMaxPlacements && std::getline(file, line)) {
      std::istringstream row(line);
      std::string kind;
      row >> kind;
      if (kind == "preferences") {
        ContextTouchPreferences p;
        if (row >> p.button_scale >> p.opacity >> p.camera_sensitivity >> p.aim_sensitivity >>
            p.vehicle_sensitivity >> p.flight_sensitivity >> p.left_handed >> p.floating_stick >>
            p.invert_camera_y >> p.haptics) g_preferences = Sanitize(p);
      } else if (kind == "placement") {
        Placement p;
        unsigned mode = 0, action = 0;
        if (!(row >> mode >> action >> p.portrait >> p.left_handed >> p.large_screen >>
              p.x >> p.y >> p.radius)) continue;
        if (mode > static_cast<unsigned>(ContextTouchMode::kMap) ||
            action >= static_cast<unsigned>(TouchAction::kCount)) continue;
        p.mode = static_cast<ContextTouchMode>(mode);
        p.action = static_cast<TouchAction>(action);
        if (ValidPlacement(p) && g_placements.size() < kMaxPlacements) g_placements.push_back(p);
      }
    }
  } catch (...) {
    // An unreadable user configuration leaves the complete built-in layout available.
  }
}

ContextTouchPreferences GetContextTouchPreferences() noexcept {
  std::lock_guard lock(g_mutex);
  return g_preferences;
}

void SetContextTouchPreferences(ContextTouchPreferences p) noexcept {
  std::lock_guard lock(g_mutex);
  g_preferences = Sanitize(p);
  MarkDirtyLocked();
}

bool FlushContextTouchSettings() noexcept {
  try {
    std::lock_guard writer(g_write_mutex);
    return SavePendingSettings();
  } catch (...) {
    return false;
  }
}

bool ContextTouchEditorOpen() noexcept { return g_editor.load(std::memory_order_acquire); }
void SetContextTouchEditorOpen(bool open) noexcept { g_editor.store(open, std::memory_order_release); }

void ApplyContextTouchSavedLayout(ContextTouchLayout& layout) noexcept {
  std::lock_guard lock(g_mutex);
  if (layout.viewport.safe_width <= 0.0f || layout.viewport.safe_height <= 0.0f) return;
  for (size_t index = 0; index < layout.control_count; ++index) {
    auto& control = layout.controls[index];
    if (control.kind == ContextTouchControlKind::kLookSurface ||
        control.kind == ContextTouchControlKind::kUtility) continue;
    for (const auto& placement : g_placements) {
      if (placement.action != control.action || !SameProfile(placement, layout)) continue;
      auto candidate = control;
      Place(candidate, layout.viewport, placement);
      bool overlaps = false;
      for (size_t other = 0; other < layout.control_count; ++other) {
        if (index != other && Overlaps(candidate, layout.controls[other])) overlaps = true;
      }
      if (!overlaps) control = candidate;
      break;
    }
  }
}

bool SetContextTouchPlacement(const ContextTouchLayout& layout, TouchAction action,
                             float x, float y, float radius) noexcept {
  try {
    const auto& v = layout.viewport;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(radius) ||
        v.safe_width <= 0.0f || v.safe_height <= 0.0f) return false;
    std::lock_guard lock(g_mutex);
    Placement p{.mode = layout.mode, .action = action,
                .portrait = v.safe_height > v.safe_width,
                .left_handed = g_preferences.left_handed,
                .large_screen = std::min(v.safe_width, v.safe_height) >= 600.0f,
                .x = (x - v.safe_x) / v.safe_width, .y = (y - v.safe_y) / v.safe_height,
                .radius = radius / std::min(v.safe_width, v.safe_height)};
    if (!ValidPlacement(p)) return false;
    const ContextTouchControl* original = nullptr;
    for (size_t i = 0; i < layout.control_count; ++i) {
      if (layout.controls[i].action == action) original = &layout.controls[i];
    }
    if (!original || original->kind == ContextTouchControlKind::kLookSurface ||
        original->kind == ContextTouchControlKind::kUtility) return false;
    auto candidate = *original;
    Place(candidate, v, p);
    for (size_t i = 0; i < layout.control_count; ++i) {
      if (&layout.controls[i] != original && Overlaps(candidate, layout.controls[i])) return false;
    }
    for (auto& existing : g_placements) {
      if (existing.action == action && SameProfile(existing, layout)) {
        existing = p;
        MarkDirtyLocked();
        return true;
      }
    }
    if (g_placements.size() >= kMaxPlacements) return false;
    g_placements.push_back(p);
    MarkDirtyLocked();
    return true;
  } catch (...) {
    return false;
  }
}

void RestoreContextTouchLayout(const ContextTouchLayout& layout) noexcept {
  std::lock_guard lock(g_mutex);
  std::erase_if(g_placements, [&](const Placement& p) { return SameProfile(p, layout); });
  MarkDirtyLocked();
}

void HandleContextTouchEditorAction(TouchAction action, const ContextTouchLayout& layout) noexcept {
  if (action == TouchAction::kSettings) { SetContextTouchEditorOpen(true); return; }
  if (action == TouchAction::kEditDone) { SetContextTouchEditorOpen(false); return; }
  if (action == TouchAction::kEditReset) { RestoreContextTouchLayout(layout); return; }
  auto p = GetContextTouchPreferences();
  switch (action) {
    case TouchAction::kEditSmaller: p.button_scale -= 0.1f; break;
    case TouchAction::kEditLarger: p.button_scale += 0.1f; break;
    case TouchAction::kEditOpacity: p.opacity = p.opacity >= 0.95f ? 0.3f : p.opacity + 0.15f; break;
    case TouchAction::kEditHandedness: p.left_handed = !p.left_handed; break;
    case TouchAction::kEditFloating: p.floating_stick = !p.floating_stick; break;
    case TouchAction::kEditCameraSpeed:
      p.camera_sensitivity = p.camera_sensitivity >= 2.0f ? 0.5f : p.camera_sensitivity + 0.25f;
      break;
    case TouchAction::kEditAimSpeed: p.aim_sensitivity = p.aim_sensitivity >= 1.0f ? 0.15f : p.aim_sensitivity + 0.1f; break;
    case TouchAction::kEditVehicleSpeed:
      p.vehicle_sensitivity = p.vehicle_sensitivity >= 2.0f ? 0.5f : p.vehicle_sensitivity + 0.25f;
      break;
    case TouchAction::kEditFlightSpeed:
      p.flight_sensitivity = p.flight_sensitivity >= 2.0f ? 0.5f : p.flight_sensitivity + 0.25f;
      break;
    case TouchAction::kEditInvertY: p.invert_camera_y = !p.invert_camera_y; break;
    default: return;
  }
  SetContextTouchPreferences(p);
}

}  // namespace gta4::input
