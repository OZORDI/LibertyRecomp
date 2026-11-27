#include <rex/graphics/gta4_native/scene_context.h>

// CPU contract tests exercise the active scene backend without a Runtime.
// The application implementation queries its actual graphics-system instance.
namespace rex::graphics::gta4_native::scene {
bool UsesSceneBackend() noexcept { return true; }
}
