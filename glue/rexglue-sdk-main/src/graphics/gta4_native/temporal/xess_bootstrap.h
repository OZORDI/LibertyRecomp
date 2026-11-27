#pragma once

#include <mutex>
#include <string>
#include <vector>

#include <rex/ui/vulkan/api.h>

namespace rex::graphics::gta4_native::temporal {

// Intel XeSS Super Resolution (Vulkan) is distributed as a Windows x64 runtime
// (libxess.dll) only. It is loaded dynamically from beside the executable, so a
// missing or old runtime makes XeSS unavailable instead of failing Vulkan
// instance or device creation. Frame generation is not offered by XeSS on Vulkan.
inline constexpr char kXessRuntimeName[] = "libxess.dll";

struct XessInstanceRequirements {
  bool available = false;
  std::vector<std::string> extensions;
  uint32_t minimum_api_version = 0;
  std::string reason;
};

struct XessDeviceRequirements {
  bool available = false;
  std::vector<std::string> extensions;
  // Vulkan 1.0 features XeSS asked for (all VkBool32 members).
  VkPhysicalDeviceFeatures features{};
  // VK_EXT_mutable_descriptor_type's mutableDescriptorType feature.
  bool mutable_descriptor_type = false;
  std::string reason;
};

// Called before vkCreateInstance / vkCreateDevice. Probe the selected device.
XessInstanceRequirements QueryXessInstanceRequirements();
XessDeviceRequirements QueryXessDeviceRequirements(VkInstance instance,
                                                   VkPhysicalDevice physical_device,
                                                   uint32_t vendor_id);

// Every XeSS entry point shares this mutex: the SDK is not thread-safe.
std::mutex& XessSdkMutex();

}  // namespace rex::graphics::gta4_native::temporal
