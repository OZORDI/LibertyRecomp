#include "scene_native_pass.h"
#include "sun_lighting.h"
#include <rex/logging.h>
#include "../../ui/metal/context.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <utility>

namespace rex::graphics::gta4_metal {
namespace {
// Shader constant registers of deferred_lighting_ps0 (float4 each).
constexpr uint32_t kViewInverseRegister = 12;      // gViewInverse c12-c15
constexpr uint32_t kDirectionalLightRegister = 17; // gDirectionalLight
constexpr uint32_t kShadowParamsRegister = 57;     // gShadowParam0123
constexpr uint32_t kShadowMatrixRegister = 60;     // gShadowMatrix c60-c63
constexpr uint32_t kProjectionRegister = 208;      // gDeferredProjParams
constexpr float kContactShadowLength = 0.3f;

bool LoadRegister(std::span<const uint8_t> bank, bool host, uint32_t reg, float* out) {
  const size_t offset = size_t(reg) * 16;
  if (offset + 16 > bank.size()) return false;
  for (size_t i = 0; i < 4; ++i) {
    uint32_t word = 0;
    std::memcpy(&word, bank.data() + offset + i * 4, 4);
    if (!host) word = __builtin_bswap32(word);
    out[i] = std::bit_cast<float>(word);
    if (!std::isfinite(out[i])) return false;
  }
  return true;
}

id<MTLRenderPipelineState> MakePipeline(const std::shared_ptr<ui::metal::MetalContext>& context,
    id<MTLLibrary> library, NSString* fragment, MTLPixelFormat format, std::string& error) {
  auto descriptor = [MTLRenderPipelineDescriptor new];
  descriptor.label = fragment;
  descriptor.vertexFunction = [context->ui_library newFunctionWithName:@"liberty_present_vertex"];
  descriptor.fragmentFunction = [library newFunctionWithName:fragment];
  descriptor.colorAttachments[0].pixelFormat = format;
  if (!descriptor.vertexFunction || !descriptor.fragmentFunction) {
    error = "Sun lighting shaders unavailable"; return nil;
  }
  NSError* native_error = nil;
  auto pipeline = [context->device newRenderPipelineStateWithDescriptor:descriptor error:&native_error];
  if (!pipeline) error = ui::metal::MetalError(native_error, "Sun lighting pipeline failed");
  return pipeline;
}
}  // namespace

id<MTLTexture> SunLighting::Record(const std::shared_ptr<ui::metal::MetalContext>& context,
    id<MTLLibrary> native_library, id<MTLCommandBuffer> commands, id<MTLTexture> depth, id<MTLTexture> shadow,
    std::span<const uint8_t> pixel_constants, bool host_constants, const SunLightingSettings& settings,
    uint64_t inputs_key, std::string& error) {
  error.clear();
  if (!settings.enabled) return nil;
  const auto sampled = [](id<MTLTexture> image) {
    return image && image.textureType == MTLTextureType2D && image.sampleCount == 1;
  };
  if (!context || !native_library || !commands || !sampled(depth) || !sampled(shadow)) {
    error = "Sun lighting inputs unavailable"; return nil;
  }
  // The deferred sun pass can be split across several draws.
  if (const View* current = Find(inputs_key, depth, shadow)) return current->mask;
  const uintptr_t depth_id = uintptr_t((__bridge void*)depth), shadow_id = uintptr_t((__bridge void*)shadow);

  SunLightingConstants c{};
  if (!LoadRegister(pixel_constants, host_constants, kProjectionRegister, c.projection.data()) ||
      !LoadRegister(pixel_constants, host_constants, kShadowParamsRegister, c.shadow_params.data()) ||
      !LoadRegister(pixel_constants, host_constants, kDirectionalLightRegister, c.light_direction.data())) {
    error = "Sun lighting constants unavailable"; return nil;
  }
  for (uint32_t row = 0; row < 4; ++row) {
    if (!LoadRegister(pixel_constants, host_constants, kViewInverseRegister + row, c.view_inverse.data() + row * 4) ||
        !LoadRegister(pixel_constants, host_constants, kShadowMatrixRegister + row, c.shadow_matrix.data() + row * 4)) {
      error = "Sun lighting matrices unavailable"; return nil;
    }
  }
  if (c.shadow_params[2] <= 0.0f || c.shadow_params[3] == 0.0f || c.projection[0] == 0.0f || c.projection[1] == 0.0f) {
    error = "Sun lighting constants are degenerate"; return nil;
  }
  const NSUInteger width = depth.width, height = depth.height;
  if (width < 2 || height < 2 || width > 16384 || height > 16384) {
    error = "Sun lighting extent exceeds bounds"; return nil;
  }
  c.screen_size[0] = float(width); c.screen_size[1] = float(height);
  c.shadow_size[0] = float(shadow.width); c.shadow_size[1] = float(shadow.height);
  c.shadow_anisotropy = settings.anisotropy;
  c.contact_length = settings.contact_shadows ? kContactShadowLength : 0.0f;
  c.ao_radius = settings.gtao ? std::clamp(settings.ao_radius, 0.1f, 8.0f) : 0.0f;
  c.ao_strength = std::clamp(settings.ao_strength, 0.0f, 4.0f);
  c.fade_end = std::clamp(settings.draw_distance, 50.0f, 50000.0f);
  c.fade_start = c.fade_end * 0.8f;
  c.frame = ++sequence_;
  if (c.frame == 1) {
    REXLOG_INFO("gta4-metal: deferred sun samples {}x{} shadow texture ({} Metal allocation bytes)",
                shadow.width, shadow.height, shadow.allocatedSize);
  }
  // Points in front of the camera lie along +/-gViewInverse[2]; mid-range
  // depth is far from the projection's pole for either convention.
  if (0.5f * c.projection[2] + c.projection[3] < 0.0f) c.flags |= 1u;

  const struct { __strong id<MTLRenderPipelineState>* pipeline; NSString* name; MTLPixelFormat format; } pipelines[] = {
      {&gtao_pipeline_, @"liberty_sun_gtao", MTLPixelFormatR16Float},
      {&visibility_pipeline_, @"liberty_sun_visibility", MTLPixelFormatRGBA16Float},
      {&resolve_pipeline_, @"liberty_sun_resolve", MTLPixelFormatRG16Float}};
  for (const auto& entry : pipelines) {
    if (!*entry.pipeline) *entry.pipeline = MakePipeline(context, native_library, entry.name, entry.format, error);
    if (!*entry.pipeline) return nil;
  }

  const auto make_image = [&](MTLPixelFormat format, NSUInteger w, NSUInteger h, NSString* label) {
    auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:NO];
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.hazardTrackingMode = MTLHazardTrackingModeTracked;
    descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> image = [context->device newTextureWithDescriptor:descriptor];
    image.label = label;
    return image;
  };
  View* view = nullptr;
  for (auto& candidate : views_) {
    if (candidate.mask && candidate.mask.width == width && candidate.mask.height == height) { view = &candidate; break; }
  }
  if (!view) {
    // Replace the least recently used extent. Submitted command buffers
    // retain the previous images.
    view = &*std::min_element(views_.begin(), views_.end(),
        [](const View& a, const View& b) { return a.last_use < b.last_use; });
    *view = {};
    view->mask = make_image(MTLPixelFormatRG16Float, width, height, @"Liberty sun lighting mask");
    view->visibility = make_image(MTLPixelFormatRGBA16Float, width, height, @"Liberty sun visibility");
    view->ao = make_image(MTLPixelFormatR16Float, width, height, @"Liberty GTAO");
    if (!view->mask || !view->visibility || !view->ao) {
      *view = {}; error = "Sun lighting image allocation failed"; return nil;
    }
  }
  view->valid = false;
  view->last_use = ++uses_;
  id<MTLTexture> mask_ = view->mask, visibility_ = view->visibility, ao_ = view->ao;
  const auto encode = [&](id<MTLRenderPipelineState> pipeline, id<MTLTexture> target, NSString* label,
                          std::initializer_list<std::pair<id<MTLTexture>, NSUInteger>> textures) {
    auto descriptor = [MTLRenderPassDescriptor renderPassDescriptor];
    descriptor.colorAttachments[0].texture = target;
    descriptor.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    descriptor.colorAttachments[0].storeAction = MTLStoreActionStore;
    NativeRenderPass work(descriptor, SceneWorkKind::kPostProcess);
    work.label = label;
    work.pipeline = pipeline;
    work.viewport = MTLViewport{0, 0, double(target.width), double(target.height), 0, 1};
    work.fragment.BytesAt(&c, sizeof(c), 0);
    for (const auto& [image, slot] : textures) work.fragment.TextureAt(image, slot);
    work.primitive = MTLPrimitiveTypeTriangle; work.first = 0; work.count = 3;
    return work.Submit(commands, error);
  };
  const bool ok =
      encode(gtao_pipeline_, ao_, @"Liberty GTAO", {{depth, 0}}) &&
      encode(visibility_pipeline_, visibility_, @"Liberty sun visibility", {{depth, 0}, {shadow, 1}}) &&
      encode(resolve_pipeline_, mask_, @"Liberty sun lighting resolve", {{depth, 0}, {visibility_, 1}, {ao_, 2}});
  if (!ok) return nil;
  view->inputs_key = inputs_key; view->depth = depth_id; view->shadow = shadow_id; view->valid = true;
  return mask_;
}
}  // namespace rex::graphics::gta4_metal
