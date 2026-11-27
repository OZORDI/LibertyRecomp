#pragma once

#include "xess_bootstrap.h"

#if defined(REX_HAS_XESS)
#include <string>

#include <xess/xess.h>
#include <xess/xess_vk.h>

namespace rex::graphics::gta4_native::temporal {

// Entry points resolved from the dynamically loaded runtime. decltype keeps
// every pointer bound to the pinned SDK header's exact signature without an
// import-library dependency.
struct XessApi {
  decltype(&xessVKGetRequiredInstanceExtensions) GetRequiredInstanceExtensions = nullptr;
  decltype(&xessVKGetRequiredDeviceExtensions) GetRequiredDeviceExtensions = nullptr;
  decltype(&xessVKGetRequiredDeviceFeatures) GetRequiredDeviceFeatures = nullptr;
  decltype(&xessVKCreateContext) CreateContext = nullptr;
  decltype(&xessVKInit) Init = nullptr;
  decltype(&xessVKExecute) Execute = nullptr;
  decltype(&xessDestroyContext) DestroyContext = nullptr;
  decltype(&xessGetOptimalInputResolution) GetOptimalInputResolution = nullptr;
  decltype(&xessGetVersion) GetVersion = nullptr;
  decltype(&xessIsOptimalDriver) IsOptimalDriver = nullptr;
  xess_version_t version{};
};

// Loads the runtime once per process. Returns nullptr and a reason when the
// runtime or any required entry point is unavailable. Caller holds XessSdkMutex.
const XessApi* LoadXessApi(std::string& reason);
std::string XessResultMessage(const char* operation, xess_result_t result);

}  // namespace rex::graphics::gta4_native::temporal
#endif
