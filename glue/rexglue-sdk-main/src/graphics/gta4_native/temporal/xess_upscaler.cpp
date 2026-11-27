#include "xess_upscaler.h"

#include <cmath>
#include <vector>

#include <rex/assert.h>
#include <rex/logging.h>
#include <rex/ui/vulkan/device.h>

#include "xess_sdk.h"

namespace rex::graphics::gta4_native::temporal {
namespace {
// vkDeviceWaitIdle requires external synchronization of every queue.
bool WaitXessDeviceIdle(const ui::vulkan::VulkanDevice& device, bool* device_lost = nullptr) {
  std::vector<ui::vulkan::VulkanDevice::Queue::Acquisition> locks;
  for (const auto& family : device.queue_families()) {
    for (const auto& queue : family.queues) locks.emplace_back(queue->Acquire());
  }
  const auto result = device.functions().vkDeviceWaitIdle(device.device());
  if (device_lost) *device_lost = result == VK_ERROR_DEVICE_LOST;
  return result == VK_SUCCESS;
}

// XeSS samples inputs in SHADER_READ_ONLY_OPTIMAL and writes its output as a
// storage image in GENERAL, in the compute stage. Our contract hands every
// image over in GENERAL, so only inputs move, and they move back afterwards.
void Transition(const ui::vulkan::VulkanDevice& device, VkCommandBuffer command_buffer,
                const Image& image, VkImageLayout from, VkImageLayout to) {
  if (!image || from == to) return;
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  barrier.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  barrier.oldLayout = from;
  barrier.newLayout = to;
  barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image.image;
  barrier.subresourceRange = {image.aspect, 0, 1, 0, 1};
  device.functions().vkCmdPipelineBarrier(command_buffer, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
      VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

#if defined(REX_HAS_XESS)
xess_quality_settings_t XessQuality(Quality quality) {
  switch (quality) {
    case Quality::kNative: return XESS_QUALITY_SETTING_AA;
    case Quality::kQuality: return XESS_QUALITY_SETTING_QUALITY;
    case Quality::kBalanced: return XESS_QUALITY_SETTING_BALANCED;
    case Quality::kPerformance: return XESS_QUALITY_SETTING_PERFORMANCE;
    case Quality::kUltraPerformance: return XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;
  }
  return XESS_QUALITY_SETTING_QUALITY;
}

xess_vk_image_view_info XessImage(const Image& image) {
  xess_vk_image_view_info info{};
  info.imageView = image.view;
  info.image = image.image;
  info.subresourceRange = {image.aspect, 0, 1, 0, 1};
  info.format = image.format;
  info.width = image.extent.width;
  info.height = image.extent.height;
  return info;
}
#endif
}  // namespace

bool ValidXessSuperResolutionInput(const FrameInput& frame) {
  if (!ValidFrameInput(frame) || std::abs(frame.jitter_x) > 0.5f ||
      std::abs(frame.jitter_y) > 0.5f) return false;
  const auto hdr_color = [](VkFormat format) {
    return format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R32G32B32A32_SFLOAT ||
           format == VK_FORMAT_B10G11R11_UFLOAT_PACK32;
  };
  const bool depth = frame.depth.format == VK_FORMAT_R32_SFLOAT
      ? frame.depth.aspect == VK_IMAGE_ASPECT_COLOR_BIT
      : (frame.depth.format == VK_FORMAT_D32_SFLOAT || frame.depth.format == VK_FORMAT_D16_UNORM ||
         frame.depth.format == VK_FORMAT_D24_UNORM_S8_UINT ||
         frame.depth.format == VK_FORMAT_D32_SFLOAT_S8_UINT) &&
        frame.depth.aspect == VK_IMAGE_ASPECT_DEPTH_BIT;
  // XeSS writes its output as a storage image.
  return hdr_color(frame.color.format) && hdr_color(frame.output.format) && depth &&
         (frame.output.usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
         frame.color.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
         frame.output.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
         frame.motion.aspect == VK_IMAGE_ASPECT_COLOR_BIT &&
         (!frame.reactive || frame.reactive.aspect == VK_IMAGE_ASPECT_COLOR_BIT);
}

struct XessUpscaler::Impl {
  const ui::vulkan::VulkanDevice* device = nullptr;
  Configuration configuration{};
  std::string status = "XeSS has not been initialized";
  bool available = false;
  bool configured = false;
  bool failed_configuration = false;
  bool invalid_context = false;
  bool pending = false;
  bool history = false;
  uint64_t pending_sequence = 0;
  uint64_t pending_epoch = 0;
  uint64_t last_sequence = 0;
  uint64_t last_epoch = 0;
#if defined(REX_HAS_XESS)
  const XessApi* api = nullptr;
  xess_context_handle_t context = nullptr;

  void DestroyContext() {
    if (context && api) {
      const auto result = api->DestroyContext(context);
      if (result != XESS_RESULT_SUCCESS) REXLOG_WARN("{}", XessResultMessage("XeSS destroy", result));
    }
    context = nullptr;
    configured = false;
    history = false;
  }
  bool CreateContext() {
    const auto& vk = *device;
    const auto result = api->CreateContext(vk.vulkan_instance()->instance(), vk.physical_device(),
                                           vk.device(), &context);
    if (result != XESS_RESULT_SUCCESS || !context) {
      context = nullptr;
      status = XessResultMessage("XeSS context creation", result);
      return false;
    }
    return true;
  }
#endif
};

XessUpscaler::XessUpscaler() : impl_(std::make_unique<Impl>()) {}
XessUpscaler::~XessUpscaler() { Shutdown(); }
bool XessUpscaler::available() const { return impl_->available; }
const std::string& XessUpscaler::status() const { return impl_->status; }

bool XessUpscaler::Initialize(const ui::vulkan::VulkanDevice& device) {
  if (impl_->device == &device) return impl_->available;
  Shutdown();
  impl_->device = &device;
  if (!device.xess_extensions_enabled()) {
    impl_->status = device.xess_unavailable_reason();
    return false;
  }
#if defined(REX_HAS_XESS)
  std::lock_guard lock(XessSdkMutex());
  impl_->api = LoadXessApi(impl_->status);
  if (!impl_->api || !impl_->CreateContext()) return false;
  // An older driver is reported but is not fatal (the validation layer can
  // also trigger this warning).
  if (impl_->api->IsOptimalDriver(impl_->context) != XESS_RESULT_SUCCESS)
    REXLOG_WARN("XeSS reports a non-optimal graphics driver; update for best results");
  impl_->available = true;
  impl_->status = "XeSS Super Resolution ready (runtime " +
                  std::to_string(impl_->api->version.major) + "." +
                  std::to_string(impl_->api->version.minor) + "." +
                  std::to_string(impl_->api->version.patch) + ")";
  REXLOG_INFO("{}", impl_->status);
  return true;
#else
  impl_->status = "XeSS SDK is not included in this build";
  return false;
#endif
}

bool XessUpscaler::QueryOptimalSettings(Extent output, Quality quality,
                                        XessOptimalSettings& settings) {
  settings = {};
  if (!impl_->available || !output) return false;
#if defined(REX_HAS_XESS)
  std::lock_guard lock(XessSdkMutex());
  if (!impl_->context) return false;
  const xess_2d_t display{output.width, output.height};
  xess_2d_t optimal{}, minimum{}, maximum{};
  const auto result = impl_->api->GetOptimalInputResolution(impl_->context, &display,
      XessQuality(quality), &optimal, &minimum, &maximum);
  settings.render_extent = {optimal.x, optimal.y};
  settings.minimum_extent = {minimum.x, minimum.y};
  settings.maximum_extent = {maximum.x, maximum.y};
  if (result != XESS_RESULT_SUCCESS || !settings.render_extent || !settings.minimum_extent ||
      !settings.maximum_extent) {
    settings = {};
    impl_->status = XessResultMessage("XeSS optimal-input-resolution query", result);
    return false;
  }
  return true;
#else
  static_cast<void>(quality);
  return false;
#endif
}

bool XessUpscaler::Configure(const Configuration& configuration) {
  if (!impl_->available || !configuration.render_extent || !configuration.output_extent) return false;
  if (impl_->pending) {
    impl_->status = "XeSS cannot reconfigure while an encoded frame awaits submission";
    return false;
  }
  if (impl_->configuration == configuration) {
    if (impl_->failed_configuration) return false;
    if (impl_->configured && !impl_->invalid_context) return true;
  }
#if defined(REX_HAS_XESS)
  XessOptimalSettings settings;
  if (!QueryOptimalSettings(configuration.output_extent, configuration.quality, settings)) return false;
  const auto render = configuration.render_extent;
  if (render.width < settings.minimum_extent.width || render.height < settings.minimum_extent.height ||
      render.width > settings.maximum_extent.width || render.height > settings.maximum_extent.height) {
    impl_->status = "XeSS render extent is outside the SDK's supported range for this quality";
    return false;
  }
  impl_->configuration = configuration;
  impl_->failed_configuration = true;
  if (!WaitXessDeviceIdle(*impl_->device)) {
    impl_->status = "Vulkan device did not retire XeSS work before reconfiguration";
    return false;
  }
  std::lock_guard lock(XessSdkMutex());
  // A fresh context per configuration: XeSS history and internal resources
  // are sized by output resolution and quality.
  impl_->DestroyContext();
  impl_->invalid_context = false;
  if (!impl_->CreateContext()) return false;
  xess_vk_init_params_t init{};
  init.outputResolution = {configuration.output_extent.width, configuration.output_extent.height};
  init.qualitySetting = XessQuality(configuration.quality);
  // Scene color is linear HDR, the responsive mask is always supplied, and
  // motion is render-resolution and jitter-free (the defaults). Auto-exposure
  // stands in for the title adaptation value on this backend.
  init.initFlags = XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK | XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE;
  if (configuration.reversed_depth) init.initFlags |= XESS_INIT_FLAG_INVERTED_DEPTH;
  if (!configuration.hdr) init.initFlags |= XESS_INIT_FLAG_LDR_INPUT_COLOR;
  init.creationNodeMask = 1;
  init.visibleNodeMask = 1;
  init.tempBufferHeap = VK_NULL_HANDLE;
  init.bufferHeapOffset = 0;
  init.tempTextureHeap = VK_NULL_HANDLE;
  init.textureHeapOffset = 0;
  init.pipelineCache = VK_NULL_HANDLE;
  const auto result = impl_->api->Init(impl_->context, &init);
  if (result != XESS_RESULT_SUCCESS) {
    impl_->status = XessResultMessage("XeSS initialization", result);
    impl_->DestroyContext();
    return false;
  }
  impl_->configured = true;
  impl_->failed_configuration = false;
  impl_->status = "XeSS Super Resolution configured";
  REXLOG_INFO("XeSS: {}x{} -> {}x{} quality={}", render.width, render.height,
              configuration.output_extent.width, configuration.output_extent.height,
              uint32_t(configuration.quality));
  return true;
#else
  return false;
#endif
}

bool XessUpscaler::Encode(VkCommandBuffer command_buffer, const FrameInput& frame) {
  if (!impl_->available || !impl_->configured || !command_buffer) return false;
  if (impl_->pending) {
    impl_->status = "XeSS previous encoded frame has no submission result";
    return false;
  }
  if (impl_->invalid_context || impl_->failed_configuration) {
    impl_->status = "XeSS context requires reconfiguration after a discarded or failed dispatch";
    return false;
  }
  if (!ValidXessSuperResolutionInput(frame) ||
      frame.render_extent != impl_->configuration.render_extent ||
      frame.output_extent != impl_->configuration.output_extent) {
    impl_->history = false;
    impl_->status = "XeSS requires complete HDR scene color, depth, motion and a storage output";
    return false;
  }
  if (impl_->history && frame.epoch == impl_->last_epoch && frame.sequence <= impl_->last_sequence) {
    impl_->status = "XeSS cannot evaluate a repeated or out-of-order scene";
    return false;
  }
#if defined(REX_HAS_XESS)
  std::lock_guard lock(XessSdkMutex());
  const auto& device = *impl_->device;
  const Image inputs[] = {frame.color, frame.depth, frame.motion, frame.reactive};
  for (const auto& image : inputs)
    Transition(device, command_buffer, image, image.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
  Transition(device, command_buffer, frame.output, frame.output.layout, VK_IMAGE_LAYOUT_GENERAL);
  xess_vk_execute_params_t execute{};
  execute.colorTexture = XessImage(frame.color);
  execute.velocityTexture = XessImage(frame.motion);
  execute.depthTexture = XessImage(frame.depth);
  if (frame.reactive) execute.responsivePixelMaskTexture = XessImage(frame.reactive);
  execute.outputTexture = XessImage(frame.output);
  // Same convention as the guide: projection offset +2jx/w, -2jy/h; jitter in
  // render pixels. Motion is render-pixel, current-to-previous (scale 1).
  execute.jitterOffsetX = frame.jitter_x;
  execute.jitterOffsetY = frame.jitter_y;
  execute.exposureScale = 1.0f;
  execute.resetHistory = frame.reset || !impl_->history || frame.epoch != impl_->last_epoch ||
                         frame.sequence - impl_->last_sequence != 1;
  execute.inputWidth = frame.render_extent.width;
  execute.inputHeight = frame.render_extent.height;
  const auto result = impl_->api->Execute(impl_->context, command_buffer, &execute);
  for (const auto& image : inputs)
    Transition(device, command_buffer, image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, image.layout);
  if (result != XESS_RESULT_SUCCESS) {
    impl_->status = XessResultMessage("XeSS execution", result);
    impl_->history = false;
    impl_->failed_configuration = true;
    return false;
  }
  impl_->pending = true;
  impl_->pending_sequence = frame.sequence;
  impl_->pending_epoch = frame.epoch;
  impl_->status = "XeSS Super Resolution encoded";
  return true;
#else
  return false;
#endif
}

void XessUpscaler::OnSubmitted(uint64_t sequence) {
  if (!impl_->pending || sequence != impl_->pending_sequence) {
    impl_->history = false;
    impl_->invalid_context = true;
    impl_->status = "XeSS submission identity did not match its encoded scene";
    impl_->pending = false;
    return;
  }
  impl_->last_sequence = impl_->pending_sequence;
  impl_->last_epoch = impl_->pending_epoch;
  impl_->history = true;
  impl_->pending = false;
}

void XessUpscaler::OnDiscarded() {
  // XeSS advances its internal frame state at record time; an unsubmitted
  // dispatch therefore invalidates the context's history.
  impl_->invalid_context |= impl_->pending;
  impl_->history = false;
  impl_->pending = false;
}

void XessUpscaler::Shutdown() {
#if defined(REX_HAS_XESS)
  if (impl_->context) {
    bool device_lost = false;
    if (!WaitXessDeviceIdle(*impl_->device, &device_lost) && !device_lost) {
      rex::FatalError("XeSS shutdown cannot establish GPU completion; refusing unsafe context destruction");
    }
    std::lock_guard lock(XessSdkMutex());
    impl_->DestroyContext();
  }
#endif
  impl_ = std::make_unique<Impl>();
}

}  // namespace rex::graphics::gta4_native::temporal
