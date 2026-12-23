// Platforms without an OS microphone permission prompt (Linux). Capture access
// is governed by the audio server (PipeWire/PulseAudio), so report the
// permission as granted and let device opening decide availability.

#include "gta4_microphone_permission.h"

#include <utility>

namespace gta4::voice {

MicrophonePermissionStatus GetMicrophonePermissionStatus() noexcept {
  return MicrophonePermissionStatus::kAuthorized;
}

void RequestMicrophonePermission(std::function<void()> completion) {
  // Nothing to request; callers re-query the status after completion.
  if (completion) std::move(completion)();
}

}  // namespace gta4::voice
