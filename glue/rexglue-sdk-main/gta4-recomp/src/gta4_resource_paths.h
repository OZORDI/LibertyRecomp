#pragma once

#include <filesystem>

#include <rex/filesystem.h>

namespace gta4 {

// Directory holding the files the build copies beside the app: button_prompts/,
// font_atlases/, touch_icons/ and aes_key.bin.
//   macOS: <bundle>/Contents/Resources (the executable is in Contents/MacOS).
//   Linux: <executable folder>/resources, next to the GPU plugins and shaders/.
inline std::filesystem::path BundledResourceRoot() {
#if defined(__APPLE__)
  return rex::filesystem::GetExecutableFolder().parent_path() / "Resources";
#else
  return rex::filesystem::GetExecutableFolder() / "resources";
#endif
}

}  // namespace gta4
