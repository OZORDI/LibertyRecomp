// The production serialization and publication code runs against a temporary
// directory. Only the final rename is intercepted to control its completion.
#include "input/context_touch_settings.cpp"

#include <cassert>
#include <csignal>
#include <future>
#include <iostream>
#include <sys/resource.h>

using namespace gta4::input;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {
std::string Read(const fs::path& path) {
  std::ifstream file(path);
  return {std::istreambuf_iterator<char>(file), {}};
}
std::promise<void> at_replace, resume_replace;
void BlockedRename(const fs::path& from, const fs::path& to, std::error_code& ec) {
  at_replace.set_value();
  resume_replace.get_future().wait();
  fs::rename(from, to, ec);
}
void FailedRename(const fs::path& from, const fs::path&, std::error_code& ec) {
  assert(Read(from).starts_with("liberty-touch 1"));
  ec = std::make_error_code(std::errc::permission_denied);
}
}

int main(int argc, char** argv) {
  assert(argc == 2);
  const auto path = fs::path(argv[1]) / "settings-writer" / "touch-controls.ini";
  ConfigureContextTouchSettings(path);
  auto preferences = GetContextTouchPreferences();
  preferences.left_handed = false;
  SetContextTouchPreferences(preferences);
  assert(FlushContextTouchSettings());
  const auto original = Read(path);
  assert(original.starts_with("liberty-touch 1"));

  {
    std::lock_guard writer(g_write_mutex);
    preferences.left_handed = true;
    SetContextTouchPreferences(preferences);
    // Force a short write or close failure regardless of user privileges.
    struct rlimit original_limit{};
    assert(getrlimit(RLIMIT_FSIZE, &original_limit) == 0);
    auto small_limit = original_limit;
    small_limit.rlim_cur = 1;
    const auto old_handler = std::signal(SIGXFSZ, SIG_IGN);
    assert(setrlimit(RLIMIT_FSIZE, &small_limit) == 0);
    assert(!SavePendingSettings());
    assert(setrlimit(RLIMIT_FSIZE, &original_limit) == 0);
    std::signal(SIGXFSZ, old_handler);
    assert(Read(path) == original);
    assert(!SavePendingSettings(FailedRename));
    assert(Read(path) == original);
    for (const auto& file : fs::directory_iterator(path.parent_path())) assert(file.path() == path);
  }
  assert(FlushContextTouchSettings());
  assert(Read(path) != original);
  std::cout << "PASS write and rename failures keep committed bytes intact and dirty edits retry\n";

  auto writer = std::async(std::launch::async, [&] {
    std::lock_guard serial(g_write_mutex);
    auto edit = GetContextTouchPreferences();
    edit.floating_stick = false;
    SetContextTouchPreferences(edit);
    return SavePendingSettings(BlockedRename);
  });
  assert(at_replace.get_future().wait_for(5s) == std::future_status::ready);
  auto next_edit = std::async(std::launch::async, [] {
    auto edit = GetContextTouchPreferences();
    edit.invert_camera_y = true;
    SetContextTouchPreferences(edit);
  });
  assert(next_edit.wait_for(5s) == std::future_status::ready);
  next_edit.get();
  resume_replace.set_value();
  assert(writer.get());

  // No explicit flush, frame draw or lifecycle event drives this revision.
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (!Read(path).ends_with(" 1 0 1 1\n") && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(10ms);
  assert(Read(path).ends_with(" 1 0 1 1\n"));
  ConfigureContextTouchSettings(path.parent_path() / "other.ini");
  ConfigureContextTouchSettings(path);
  const auto saved = GetContextTouchPreferences();
  assert(saved.left_handed && !saved.floating_stick && saved.invert_camera_y);
  std::cout << "PASS blocked publication allows newer edits and autosaves the latest revision\n";
  // Reproduce a no-overwrite filesystem stopping between its two renames.
  ConfigureContextTouchSettings(path.parent_path() / "other.ini");
  fs::rename(path, PreviousSettingsPath(path));
  ConfigureContextTouchSettings(path);
  assert(GetContextTouchPreferences().invert_camera_y);
  SetContextTouchPreferences(preferences);
  assert(FlushContextTouchSettings() && fs::is_regular_file(path));
  std::cout << "PASS a complete configuration survives interruption between no-overwrite renames\n";
  {
    std::lock_guard writer(g_write_mutex);
    {
      std::lock_guard state(g_mutex);
      Placement item{.mode = ContextTouchMode::kOnFoot, .action = TouchAction::kJumpClimb,
                     .x = 0.5f, .y = 0.5f, .radius = 0.1f};
      g_placements.assign(kMaxPlacements, item);
      g_placements.back().x = 0.75f;
      MarkDirtyLocked();
    }
    assert(SavePendingSettings());
  }
  ConfigureContextTouchSettings(path.parent_path() / "other.ini");
  ConfigureContextTouchSettings(path);
  {
    std::lock_guard state(g_mutex);
    assert(g_placements.size() == kMaxPlacements && g_placements.back().x == 0.75f);
  }
  std::cout << "PASS a full settings file reloads its final placement\n";
}
