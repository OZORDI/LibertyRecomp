// Platforms without a native achievement service (Linux). Unlocks are still
// tracked by the runtime (kernel_state) and uploaded to the community service
// when it is enabled (gta4_app.cpp); only the macOS Game Center mirror
// (achievement_bridge_gc.mm) is absent.

#include "achievement_bridge_gc.h"

namespace gta4::game_center {

void Initialize() {}

void SubmitAchievement(uint32_t /*xbox_id*/) {}

}  // namespace gta4::game_center
