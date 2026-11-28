#pragma once
#include <atomic>

namespace rex::graphics::gta4_metal {
// rex::cvar::Query takes a process-wide mutex and allocates strings on every call.
// Draw, SetTexture, Clear and Resolve are per-command paths, so their flags are
// mirrored here and refreshed once per batch by Renderer::State::Begin().
// Defaults match the REXCVAR_DEFINE defaults so commands seen before the first Begin() behave.
struct HotCvars {
  std::atomic<bool> prepare_textures{true};
  std::atomic<bool> fold_full_clears{true};
  std::atomic<bool> defer_unrelated_clears{true};
  std::atomic<bool> exchange_resolve_clear{true};
};
inline HotCvars g_hot_cvars;
// gta4_shadow_softness, refreshed with the other hot cvars (renderer.mm).
extern std::atomic<float> g_shadow_softness;
void RefreshHotCvars();  // Defined in renderer.mm next to the cvar definitions.
}  // namespace rex::graphics::gta4_metal
