#pragma once

#include <memory>
#include <string>

#include "frame_input.h"

namespace rex::ui::vulkan {
class VulkanDevice;
}

namespace rex::graphics::gta4_native::temporal {

struct XessOptimalSettings {
  Extent render_extent;
  Extent minimum_extent;
  Extent maximum_extent;
};

bool ValidXessSuperResolutionInput(const FrameInput& frame);

// Intel XeSS Super Resolution on Vulkan (Windows x64 runtime). Same contract
// as the DLSS adapter: inputs arrive in GENERAL and leave in GENERAL; the
// adapter transitions them to the layouts XeSS documents around its dispatch.
// Motion is render-pixel, current-to-previous, without jitter; the reactive
// mask is passed as XeSS's responsive-pixel mask. Exposure uses XeSS's
// auto-exposure until the Vulkan path exposes the title's adaptation value.
class XessUpscaler {
 public:
  XessUpscaler();
  ~XessUpscaler();
  XessUpscaler(const XessUpscaler&) = delete;
  XessUpscaler& operator=(const XessUpscaler&) = delete;

  bool Initialize(const ui::vulkan::VulkanDevice& device);
  bool QueryOptimalSettings(Extent output, Quality quality, XessOptimalSettings& settings);

  // Initializes (or reinitializes after the device retires prior work) the
  // XeSS context for this configuration before returning.
  bool Configure(const Configuration& configuration);
  bool Encode(VkCommandBuffer command_buffer, const FrameInput& frame);

  // Exactly one notification follows an encoded frame, as for DLSS.
  void OnSubmitted(uint64_t sequence);
  void OnDiscarded();
  void Shutdown();

  bool available() const;
  const std::string& status() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace rex::graphics::gta4_native::temporal
