#include "xess_sdk.h"

#include <cstring>

#include <rex/logging.h>

#if defined(REX_HAS_XESS) && defined(_WIN32)
#include <filesystem>
#include <windows.h>
#endif

namespace rex::graphics::gta4_native::temporal {

std::mutex& XessSdkMutex() {
  static std::mutex mutex;
  return mutex;
}

#if defined(REX_HAS_XESS) && defined(_WIN32)
namespace {
struct LoadedXess {
  HMODULE module = nullptr;
  XessApi api;
  std::string reason;
  bool attempted = false;
};

LoadedXess& Loaded() {
  static LoadedXess loaded;
  return loaded;
}

template <typename Function>
bool Resolve(HMODULE module, const char* name, Function& function, std::string& reason) {
  function = reinterpret_cast<Function>(GetProcAddress(module, name));
  if (!function) reason = std::string("XeSS runtime lacks entry point ") + name;
  return function != nullptr;
}
}  // namespace

const XessApi* LoadXessApi(std::string& reason) {
  auto& loaded = Loaded();
  if (loaded.attempted) {
    reason = loaded.reason;
    return loaded.module ? &loaded.api : nullptr;
  }
  loaded.attempted = true;
  // Only the copy shipped beside the executable is trusted; never search PATH.
  std::wstring executable(MAX_PATH, L'\0');
  const DWORD length = GetModuleFileNameW(nullptr, executable.data(), DWORD(executable.size()));
  if (!length || length >= executable.size()) {
    loaded.reason = reason = "XeSS runtime path could not be resolved";
    return nullptr;
  }
  executable.resize(length);
  const auto runtime = std::filesystem::path(executable).parent_path() / kXessRuntimeName;
  HMODULE module = LoadLibraryExW(runtime.c_str(), nullptr,
                                  LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!module) {
    loaded.reason = reason = std::string(kXessRuntimeName) + " is not installed beside the game";
    return nullptr;
  }
  auto& api = loaded.api;
  std::string missing;
  const bool resolved =
      Resolve(module, "xessVKGetRequiredInstanceExtensions", api.GetRequiredInstanceExtensions, missing) &&
      Resolve(module, "xessVKGetRequiredDeviceExtensions", api.GetRequiredDeviceExtensions, missing) &&
      Resolve(module, "xessVKGetRequiredDeviceFeatures", api.GetRequiredDeviceFeatures, missing) &&
      Resolve(module, "xessVKCreateContext", api.CreateContext, missing) &&
      Resolve(module, "xessVKInit", api.Init, missing) &&
      Resolve(module, "xessVKExecute", api.Execute, missing) &&
      Resolve(module, "xessDestroyContext", api.DestroyContext, missing) &&
      Resolve(module, "xessGetOptimalInputResolution", api.GetOptimalInputResolution, missing) &&
      Resolve(module, "xessGetVersion", api.GetVersion, missing) &&
      Resolve(module, "xessIsOptimalDriver", api.IsOptimalDriver, missing);
  if (!resolved) {
    FreeLibrary(module);
    api = {};
    loaded.reason = reason = missing;
    return nullptr;
  }
  if (api.GetVersion(&api.version) != XESS_RESULT_SUCCESS) {
    FreeLibrary(module);
    api = {};
    loaded.reason = reason = "XeSS runtime version query failed";
    return nullptr;
  }
  // Super Resolution's Vulkan API is stable since 1.3; 2.x+ is the pinned target.
  if (api.version.major < 2) {
    FreeLibrary(module);
    api = {};
    loaded.reason = reason = "XeSS runtime " + std::to_string(api.version.major) + "." +
                             std::to_string(api.version.minor) + " is older than 2.0";
    return nullptr;
  }
  loaded.module = module;
  loaded.reason.clear();
  REXLOG_INFO("XeSS runtime {}.{}.{} loaded from {}", api.version.major, api.version.minor,
              api.version.patch, runtime.string());
  return &api;
}

std::string XessResultMessage(const char* operation, xess_result_t result) {
  return std::string(operation) + " failed with XeSS result " + std::to_string(int(result));
}
#elif defined(REX_HAS_XESS)
const XessApi* LoadXessApi(std::string& reason) {
  reason = "XeSS Vulkan runtime is distributed for Windows x64 only";
  return nullptr;
}
std::string XessResultMessage(const char* operation, xess_result_t result) {
  return std::string(operation) + " failed with XeSS result " + std::to_string(int(result));
}
#endif

XessInstanceRequirements QueryXessInstanceRequirements() {
  XessInstanceRequirements requirements;
#if defined(REX_HAS_XESS)
  std::lock_guard lock(XessSdkMutex());
  const auto* api = LoadXessApi(requirements.reason);
  if (!api) return requirements;
  uint32_t count = 0;
  const char* const* names = nullptr;
  uint32_t minimum_api = 0;
  const auto result = api->GetRequiredInstanceExtensions(&count, &names, &minimum_api);
  if (result != XESS_RESULT_SUCCESS || (count && !names)) {
    requirements.reason = XessResultMessage("XeSS instance-extension query", result);
    return requirements;
  }
  for (uint32_t i = 0; i < count; ++i) requirements.extensions.emplace_back(names[i]);
  requirements.minimum_api_version = minimum_api;
  requirements.available = true;
#else
  requirements.reason = "XeSS SDK is not included in this build";
#endif
  return requirements;
}

XessDeviceRequirements QueryXessDeviceRequirements(VkInstance instance,
                                                   VkPhysicalDevice physical_device,
                                                   uint32_t vendor_id) {
  XessDeviceRequirements requirements;
  static_cast<void>(vendor_id);  // XeSS runs on any vendor with the required features.
#if defined(REX_HAS_XESS)
  if (!instance || !physical_device) {
    requirements.reason = "XeSS requires a Vulkan instance and physical device";
    return requirements;
  }
  std::lock_guard lock(XessSdkMutex());
  const auto* api = LoadXessApi(requirements.reason);
  if (!api) return requirements;
  uint32_t count = 0;
  const char* const* names = nullptr;
  auto result = api->GetRequiredDeviceExtensions(instance, physical_device, &count, &names);
  if (result != XESS_RESULT_SUCCESS || (count && !names)) {
    requirements.reason = XessResultMessage("XeSS device-extension query", result);
    return requirements;
  }
  for (uint32_t i = 0; i < count; ++i) requirements.extensions.emplace_back(names[i]);
  // XeSS patches a VkPhysicalDeviceFeatures2 chain. Let it patch a scratch
  // chain, then translate every request into the renderer's own structures.
  // An unrecognized structure is a requirement we cannot honor: fail closed.
  VkPhysicalDeviceFeatures2 scratch{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
  void* chain = &scratch;
  result = api->GetRequiredDeviceFeatures(instance, physical_device, &chain);
  if (result != XESS_RESULT_SUCCESS || !chain) {
    requirements.reason = XessResultMessage("XeSS device-feature query", result);
    return requirements;
  }
  for (auto* node = static_cast<const VkBaseInStructure*>(chain); node; node = node->pNext) {
    switch (node->sType) {
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2: {
        const auto* features = reinterpret_cast<const VkPhysicalDeviceFeatures2*>(node);
        const auto* requested = reinterpret_cast<const VkBool32*>(&features->features);
        auto* merged = reinterpret_cast<VkBool32*>(&requirements.features);
        for (size_t i = 0; i < sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32); ++i)
          merged[i] = merged[i] || requested[i];
        break;
      }
      case VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT: {
        const auto* features =
            reinterpret_cast<const VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT*>(node);
        requirements.mutable_descriptor_type |= features->mutableDescriptorType != VK_FALSE;
        break;
      }
      default:
        requirements.reason = "XeSS requested an unsupported device-feature structure (sType " +
                              std::to_string(uint32_t(node->sType)) + ")";
        requirements.extensions.clear();
        return requirements;
    }
  }
  requirements.available = true;
#else
  static_cast<void>(instance);
  static_cast<void>(physical_device);
  requirements.reason = "XeSS SDK is not included in this build";
#endif
  return requirements;
}

}  // namespace rex::graphics::gta4_native::temporal
