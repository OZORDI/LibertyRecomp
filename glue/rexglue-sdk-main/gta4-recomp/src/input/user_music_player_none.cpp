// User music on platforms without a player backend yet (Linux). The macOS
// implementation (user_music_player.mm) plays files from "User Music" through
// AVFoundation. Here no tracks are ever discovered, so every request returns
// false and the input bridge never mutes the title's own vehicle radio.
// A future backend could use SDL3 audio with the bundled FFmpeg decoders
// (docs/port_plan/linux.md, step 3).

#include "user_music_player.h"

#include <mutex>
#include <utility>

#include <rex/logging.h>

namespace gta4::input {
namespace {

std::mutex g_user_music_player_mutex;
UserMusicPlayer* g_user_music_player = nullptr;

}  // namespace

struct UserMusicPlayer::Impl {};

UserMusicPlayer::UserMusicPlayer(std::filesystem::path music_root)
    : impl_(std::make_unique<Impl>()) {
  REXLOG_INFO("User music: playback is not implemented on this platform; ignoring {}",
              music_root.string());
}

UserMusicPlayer::~UserMusicPlayer() = default;

bool UserMusicPlayer::Next() { return false; }

bool UserMusicPlayer::Previous() { return false; }

bool UserMusicPlayer::Stop() { return false; }

bool UserMusicPlayer::HasTracks() const { return false; }

// The publication and request functions match user_music_player.mm.
void PublishUserMusicPlayer(UserMusicPlayer* player) {
  std::lock_guard lock(g_user_music_player_mutex);
  g_user_music_player = player;
}

bool IsUserMusicAvailable() {
  std::lock_guard lock(g_user_music_player_mutex);
  return g_user_music_player && g_user_music_player->HasTracks();
}

bool RequestUserMusicNext() {
  std::lock_guard lock(g_user_music_player_mutex);
  return g_user_music_player && g_user_music_player->Next();
}

bool RequestUserMusicPrevious() {
  std::lock_guard lock(g_user_music_player_mutex);
  return g_user_music_player && g_user_music_player->Previous();
}

bool RequestUserMusicStop() {
  std::lock_guard lock(g_user_music_player_mutex);
  return g_user_music_player && g_user_music_player->Stop();
}

}  // namespace gta4::input
