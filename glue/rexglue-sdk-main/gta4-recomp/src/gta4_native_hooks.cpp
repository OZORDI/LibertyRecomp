#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <fmt/format.h>
#if defined(__APPLE__)
#include <os/clock.h>
#include <os/os_sync_wait_on_address.h>
#elif defined(__linux__)
#include <climits>
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#include <xxhash.h>

#include <rex/cvar.h>
#include <rex/diagnostics/policy.h>
#include <rex/graphics/gta4_native/anti_aliasing_policy.h>
#include <rex/graphics/gta4_native/supersampling_policy.h>
#include <rex/graphics/gta4_native/upscaling_policy.h>
#include <rex/graphics/video_mode_util.h>
#include <rex/graphics/gta4_native/light_trace_context.h>
#include "rex/graphics/gta4_native/phone_trace.h"
#include <rex/graphics/gta4_native/tv_trace.h>
#include <rex/graphics/gta4_native/fire_escape_trace.h>
#include <rex/graphics/gta4_native/shadow_distance_util.h>
#include <rex/graphics/gta4_native/surface_view.h>
#include <rex/graphics/gta4_native/postfx_resolve.h>
#include <rex/graphics/gta4_native/title_commands.h>
#include <rex/graphics/gta4_native/temporal_commands.h>
#include <rex/graphics/gta4_native/scene_publication.h>
#include "../../src/graphics/gta4_metal/temporal/projection.h"
#include "../../src/graphics/gta4_metal/temporal/history.h"
#include <rex/graphics/gta4_native/fusion_timecycle.h>
#include <rex/logging.h>
#include <rex/memory.h>
#include <rex/runtime.h>
#include <rex/ui/flags.h>
#include <rex/ui/window.h>

#include "gta4_init.h"
#include "gta4_gpu_pass_context.h"
#include "gta4_scene_identity.h"
#include "gta4_scene_resources.h"
#include "gta4_scene_producer.h"
#include "../../src/graphics/gta4_native/core/geometry.h"
#include "gta4_draw_snapshot.h"
#include "gta4_aspect_hooks.h"
#include "gta4_aspect_resolution.h"
#include "gta4_help_trace.h"
#include "gta4_font_selection_trace.h"
#include "gta4_draw_distance_policy.h"

namespace rex::graphics::gta4_native::scene {
bool UsesSceneBackend() noexcept {
  const auto* runtime = rex::Runtime::instance();
  const auto* graphics = runtime ? runtime->graphics_system() : nullptr;
  return graphics && graphics->GetTitleSceneAbi(kTitleId) == kPublicationAbi;
}
}  // namespace rex::graphics::gta4_native::scene

REXCVAR_DECLARE(uint32_t, gta4_shadow_map_base_size);
REXCVAR_DECLARE(double, gta4_shadow_distance_scale);
REXCVAR_DECLARE(std::string, gta4_reflection_resolution);
REXCVAR_DECLARE(std::string, gta4_reflection_resolution_cap);
REXCVAR_DECLARE(std::string, gta4_mirror_reflection_resolution);
REXCVAR_DECLARE(std::string, gta4_water_reflection_resolution);
REXCVAR_DECLARE(std::string, gta4_environment_reflection_resolution);
REXCVAR_DECLARE(std::string, gta4_reflection_aa);
REXCVAR_DECLARE(std::string, gta4_reflection_capture_distance);
REXCVAR_DECLARE(std::string, gta4_native_upscaler);
REXCVAR_DECLARE(std::string, gta4_fsr1_quality);
REXCVAR_DECLARE(std::string, gta4_aspect_ratio);
REXCVAR_DECLARE(bool, gta4_force_highest_lod);
REXCVAR_DECLARE(double, gta4_draw_distance_scale);
REXCVAR_DECLARE(bool, gta4_modern_shaders);
REXCVAR_DECLARE(uint32_t, gta4_drawable_reference_limit);
REXCVAR_DEFINE_BOOL(gta4_native_pixel_snap_fonts, true, "GTA IV/Graphics/Text",
                    "Snap GTA IV font quads to native framebuffer pixels");
REXCVAR_DEFINE_BOOL(
    gta4_native_light_clear_x890_filler_flag, false, "GTA IV/Diagnostics",
    "Diagnostic-only removal of the authored filler-light flag from apartment bulb x890")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace {

using namespace rex::graphics::gta4_native;
using namespace gta4::native_replay;
using GuestFunction = void (*)(PPCContext&, uint8_t*);

constexpr uint32_t kOutOfMemory = 0x8007000E;
constexpr uint32_t kAlignedAllocationFreeFlags = 0x24800000;
constexpr uint32_t kFallbackAllocationFreeFlags = 0xB1800000;
constexpr uint32_t kVdGlobalDeviceImport = 0x8200078C;
constexpr uint32_t kStreamBufferBase = 12452;
constexpr uint32_t kStreamSizeBase = 1916;
constexpr uint32_t kStreamFetchBase = 1912;
constexpr uint32_t kIndexBufferOffset = 12428;
constexpr uint32_t kDepthStencilOffset = 12448;
constexpr uint32_t kRenderTargetBase = 3108;
constexpr uint32_t kTextureHandleBase = 12536;
constexpr uint32_t kTextureFetchBase = 1152;
constexpr uint32_t kResourceFenceOffset = 8;
constexpr uint32_t kResourceSizeMask = 0x0FFFFFFF;
constexpr uint32_t kLiveResourceFenceOffset = 10908;
constexpr uint32_t kPendingResourceMaskOffset = 10912;
constexpr uint32_t kCommandScratchSize = 4800;
constexpr uint32_t kCommandScratchHeadOffset = 13504;
constexpr uint32_t kCommandScratchWriteOffset = 13508;
constexpr uint32_t kCommandScratchEndOffset = 13512;
constexpr uint32_t kVertexDeclarationOffset = 11812;
constexpr uint32_t kLegacyVertexDeclarationOffset = 10456;
constexpr uint32_t kVertexDeclarationElementCountOffset = 0x18;
constexpr uint32_t kVertexDeclarationMaximumStreamOffset = 0x1C;
constexpr uint32_t kVertexDeclarationElementsOffset = 0x34;
constexpr uint32_t kVertexDeclarationMagic = 0x00100005;
constexpr size_t kVertexDeclarationDiagnosticLimit = 256;
constexpr uint32_t kUpCommandWriteOffset = 13428;
constexpr uint32_t kUpVertexDataOffset = 13432;
constexpr uint32_t kUpVertexWordCountOffset = 13440;
constexpr uint32_t kSubmittedFrameOffset = 16544;
// Derived from generated retail code and /tmp/calc_tv_trace_addresses.py.
// sub_82A467D8 copies the incoming 52-byte display descriptor into the device
// slot; sub_82A4F0E0 later presents that persisted slot from its worker path.
constexpr uint32_t kPersistedPresentTextureOffset = 14828;
constexpr uint32_t kPresentDescriptorSize = 52;
constexpr uint32_t kPresentFlag10941Offset = 10941;
constexpr uint32_t kPresentFlag10942Offset = 10942;
constexpr uint32_t kMainPresentCaller = 0x828BF4B0;
constexpr uint32_t kWorkerPresentCaller = 0x82A4F178;
constexpr uint32_t kTvMuteGlobal = 0x82CB27E5;
constexpr uint32_t kTvTracePresentBudget = 480;
// Four bounded game-side join records per traced Present. The budget was
// calculated by /tmp/calc_tv_trace_event_budget.py.
constexpr uint32_t kTvTraceEventBudget = 1920;
constexpr uint32_t kScriptRtResolveCaller = 0x828DA8E0;
constexpr uint32_t kDrawParameterVertexRangeOffset = 36;
constexpr uint32_t kDrawParameterStreamFlagsOffset = 40;
constexpr uint32_t kDrawParameterTileFlagsOffset = 48;
constexpr uint64_t kNativeDirtyMask16 = 0x000013A0001809E8;
constexpr uint64_t kNativeDirtyMask24 = 0x0040000880000000;
constexpr uint64_t kNativeDirtyMask32 = 0x0000000800080000;
constexpr uint32_t kDeferredWidthGlobal = 0x83016B1C;
constexpr uint32_t kDeferredHeightGlobal = 0x83016B20;
constexpr uint32_t kDeferredOutputsGlobal = 0x83016B24;
constexpr uint32_t kDeferredAliasGlobal = 0x83016B44;
constexpr uint32_t kDeferredDeviceGlobal = 0x831C22A4;
// Created by sub_828BF280 and bound by sub_828BF8A8 for the forward path.
constexpr uint32_t kPrimaryDepthSurfaceGlobal = 0x831C23B0;
constexpr uint32_t kDeferredPhaseMarkerEndGlobal = 0x82AA858C;
constexpr uint32_t kDeferredPhaseMarkerBeginGlobal = 0x82AA8588;
constexpr uint32_t kDeferredPhaseTailGlobal = 0x82D475D0;
constexpr uint32_t kDeferredPhaseBeginReturnAddress = 0x824F51C0;
constexpr uint32_t kEaaParameterUploadReturnAddress = 0x822D07E0;
constexpr uint32_t kDeferredResolutionSetupReturnAddress = 0x824F8028;
constexpr uint32_t kVideoGlobalsReadyReturnAddress = 0x828C0C70;
constexpr uint32_t kPrimaryVideoWidthGlobal = 0x82B0B454;
constexpr uint32_t kPrimaryVideoHeightGlobal = 0x82B0B458;
constexpr uint32_t kSecondaryVideoWidthGlobal = 0x82B0B45C;
constexpr uint32_t kSecondaryVideoHeightGlobal = 0x82B0B460;
constexpr uint32_t kHighestLodDrawableOffset = 0x40;
constexpr uint32_t kDefaultLodBlendGlobal = 0x82000A34;
constexpr uint32_t kDistanceScaleOutputGlobal = 0x82A931B4;
constexpr uint32_t kDistanceScaleInputGlobal = 0x82A931BC;
constexpr uint32_t kGuestTimeStepGlobal = 0x82B06FF8;
constexpr uint32_t kCurrentViewportGlobal = 0x831C2200;
constexpr uint32_t kPostFxTimecycleIndexGlobal = 0x82B307A4;
constexpr uint32_t kPostFxTimecycleStride = 0xF0;
constexpr uint32_t kPostFxDirectionalMotionBlurLengthOffset = 0x168;
// Verified in the generated sub_8266F7D8 and sub_821B5B20 implementations.
// The worker flips the index after a submitted command batch, and the cloud
// callback reads the selected 528-byte slot at the offsets below.
constexpr uint32_t kCloudDoubleBufferIndexGlobal = 0x82B307A4;
constexpr uint32_t kCloudDoubleBufferProducerIndexGlobal = 0x82B307A0;
constexpr uint32_t kCloudDoubleBufferBase = 0x82D41C40;
constexpr uint32_t kCloudDoubleBufferStride = 528;
// sub_8266F7D8 loads the global sky pointer from 0x830BB03C. The embedded
// procedural-cloud object starts at sky+0x240 and holds its SkyhatPerlinNoise
// backing pointer at +0x44 (constructed by sub_827D4268).
constexpr uint32_t kCloudSkyObjectGlobal = 0x830BB03C;
constexpr uint32_t kCloudProceduralObjectOffset = 0x240;
constexpr uint32_t kCloudProceduralBackingPointerOffset = 0x44;
constexpr uint32_t kCloudProceduralBackingVtable = 0x8207B630;
constexpr std::array<uint32_t, 8> kCloudSkyProceduralFieldOffsets = {0x40,  0x50,  0x54,  0xB4,
                                                                     0x194, 0x1E4, 0x268, 0x26C};
constexpr std::array<uint32_t, 2> kCloudProceduralFieldOffsets = {0x28, 0x2C};
constexpr std::array<uint32_t, 7> kCloudProceduralBackingFieldOffsets = {0x10, 0x14, 0x18, 0x1C,
                                                                         0x20, 0x24, 0x28};
// Xbox generated code proves these float reads. FusionFix's named PC layout
// cross-reference identifies them as SkyLightMultiplier, CloudWarp,
// DetailNoiseOffset, unknown_200, and SkyBrightness respectively.
constexpr std::array<uint32_t, 5> kCloudConsumedFieldOffsets = {36, 356, 436, 512, 516};
constexpr std::array<uint32_t, 6> kCloudClockGlobals = {0x82DF3918, 0x82DF391C, 0x82DF3924,
                                                        0x82DF3928, 0x82DF392C, 0x82DF3930};
constexpr uint32_t kMaximumEnvironmentalContextIndex = 8;
constexpr uint32_t kViewportCameraPositionOffset = 0x70;
constexpr uint32_t kViewportViewProjectionOffset = 0x100;
constexpr uint32_t kViewportViewInverseOffset = 0x140;
constexpr uint32_t kViewportViewOffset = 0x180;
constexpr uint32_t kViewportProjectionOffset = 0x1C0;
// sub_82670840 uploads the sky shader's SunDirection handle (constructed by
// sub_8266FD88 at shader-parameter object +0x14) from sky state +0x90, and its
// SunColor handle (+0x24) from sky state +0x1C0.
constexpr uint32_t kSkySunDirectionOffset = 0x90;
constexpr uint32_t kSkySunColorOffset = 0x1C0;
constexpr uint32_t kOriginalShadowMapBaseSize = 256;
constexpr uint32_t kOriginalDrawableReferenceLimit = 13000;
constexpr uint32_t kPointShadowCacheBaseMultiplier = 8;
constexpr uint32_t kShadowQualityTable = 0x82C595C0;
constexpr uint32_t kShadowQualityContextStride = 0x100;
constexpr uint32_t kShadowQualityRangeOffset = 0x14;
// Native rendering consumes the resource descriptors, not their Xbox GPU
// backing allocation. Keep the guest allocation at the API-valid minimum and
// patch only the descriptor extents after the trusted D3D constructor returns.
// This prevents host-resolution display resources from exhausting the guest
// physical heap without introducing an EDRAM buffer or tile emulation.
constexpr uint32_t kNativeBackingWidth = 1;
constexpr uint32_t kNativeBackingHeight = 1;
constexpr uint32_t kOriginalRenderTargetWidth = 1280;
constexpr uint32_t kOriginalRenderTargetHeight = 720;
constexpr uint32_t kResourcePackedDimensionsOffset = 0x24;
constexpr uint32_t kResourceNonDimensionMask = 0x00000007;
constexpr uint32_t kTextureDimensionFieldMask = 0x00001FFF;
constexpr uint32_t kTextureNonDimensionMask = 0xFC000000;
constexpr uint32_t kDeferredWrapperPhysicalWidthOffset = 44;
constexpr uint32_t kDeferredWrapperPhysicalHeightOffset = 46;
constexpr uint32_t kDeferredWrapperLogicalWidthOffset = 52;
constexpr uint32_t kDeferredWrapperLogicalHeightOffset = 54;
constexpr uint32_t kDeferredWrapperSurfaceOffset = 64;
constexpr uint32_t kDeferredWrapperTextureOffset = 72;
constexpr std::array<uint32_t, 9> kDeferredFullSizeWrapperGlobals = {
    0x83016B24, 0x83016B28, 0x83016B2C, 0x83016B30, 0x83016B34,
    0x83016B38, 0x83016B3C, 0x83016B40, 0x83016B48,
};
// The deferred phase renders depth into the title-owned multisampled
// gbuffer-z-aa wrapper. outputs[3] is its resolved sampled-depth wrapper, not
// the attachment that carries the current depth state.
constexpr uint32_t kDeferredDepthAaWrapperGlobal = 0x83016B40;
constexpr uint32_t kDeferredHizRestoreWrapperGlobal = 0x83016B4C;
// sub_824F4730 constructs these with sub_828D9620 / sub_828D9768.
// They use the packed-depth alias layout, not the render-target layout above.
constexpr uint32_t kDeferredGbufferZWrapperGlobal = 0x83016B30;
constexpr std::array<uint32_t, 2> kDeferredPackedDepthAliasGlobals = {0x83016B50,
                                                                   0x83016B54};
constexpr uint32_t kDeferredPackedDepthAliasVtable = 0x8209612C;
constexpr uint32_t kDeferredPackedDepthAliasTextureOffset = 24;
constexpr uint32_t kDeferredPackedDepthAliasWidthOffset = 28;
constexpr uint32_t kDeferredPackedDepthAliasHeightOffset = 30;
constexpr uint64_t kDeferredPackedDepthAliasTraceSetupLimit = 16;
constexpr uint32_t kDeferredOriginalRectangleCount = 3;
constexpr uint32_t kDeferredNativeRectangleCount = 1;
constexpr uint32_t kDeferredPhaseMarkerLimit = 128;
constexpr uint32_t kExteriorReflectionProjectionReturnAddress = 0x82522644;

struct PendingDrawPrimitiveUp {
  bool rage_inline = false;
  uint32_t device = 0;
  uint32_t primitive_type = 0;
  uint32_t vertex_count = 0;
  uint32_t stride = 0;
  uint32_t vertex_data = 0;
  uint32_t vertex_data_size = 0;
  NativeDirtyState dirty_state{};
};

struct CapturedSunPayload {
  std::array<float, 4> direction{};
  std::array<float, 4> color{};
  std::array<float, 4> azimuth_color_height{};
  std::array<float, 4> azimuth_east_strength{};
  std::array<float, 4> sky_color_exposure{};
  bool sky_valid = false;
  bool direction_valid = false;
  bool color_valid = false;
};

thread_local CapturedSunPayload g_captured_sun_payload;

// Extended values follow the same per-view modifier calls and publication slots
// as the retail 528-byte timecycle records. Never extend guest allocations.
struct FusionCycleCapture {
  uint32_t destination = 0;
  FusionTimecycle values{};
  bool valid = false;
  std::unordered_map<uint32_t, FusionTimecycle> temporary_modifiers;
};
thread_local FusionCycleCapture* g_fusion_cycle_capture = nullptr;
struct PublishedFusionCycle { FusionTimecycle values{}; bool valid = false; };
std::mutex g_fusion_cycle_mutex;
std::array<PublishedFusionCycle, 2> g_fusion_cycles{};


thread_local PendingDrawPrimitiveUp g_pending_draw_primitive_up;
thread_local uint32_t g_native_deferred_target_width = 0;
thread_local uint32_t g_native_deferred_target_height = 0;
struct NativePublishedResolution {
  uint32_t render_width = kOriginalRenderTargetWidth;
  uint32_t render_height = kOriginalRenderTargetHeight;
  uint32_t display_width = kOriginalRenderTargetWidth;
  uint32_t display_height = kOriginalRenderTargetHeight;
};

// Video graph setup and presentation may execute on different guest threads.
// Publish their shared resolution as one coherent record rather than keeping
// independent thread-local copies that leave the presentation thread at the
// original 1280x720 defaults.
std::mutex g_native_resolution_mutex;
NativePublishedResolution g_native_resolution;
std::atomic<uint32_t> g_native_supersampling_effective_factor{1u};
thread_local uint32_t g_last_title_depth_wrapper = std::numeric_limits<uint32_t>::max();
thread_local uint32_t g_last_title_depth_surface = std::numeric_limits<uint32_t>::max();
thread_local uint32_t g_vector_font_id = 0;
thread_local uint32_t g_vector_font_owner = 0;
thread_local uint32_t g_vector_font_outer_stage = 0;
std::atomic<uint32_t> g_last_present_frontbuffer{0};
std::atomic<uint64_t> g_indexed_draw_invocation_id{0};
std::atomic<uint64_t> g_vector_font_owner_trace_count{0};
std::atomic<uint64_t> g_vector_font_texture_trace_count{0};
std::atomic<uint64_t> g_vector_font_rectangle_trace_count{0};
std::atomic<bool> g_tv_watching{false};
std::atomic<uint64_t> g_tv_session_id{0};
std::atomic<uint64_t> g_tv_present_id{0};
std::atomic<uint32_t> g_tv_trace_present_remaining{0};
std::atomic<uint32_t> g_tv_trace_event_remaining{0};
std::atomic<uint64_t> g_tv_script_event_sequence{0};
std::atomic<uint64_t> g_tv_last_movie_sequence{0};
std::atomic<uint64_t> g_tv_last_rect_sequence{0};
std::atomic<uint64_t> g_tv_last_bink_sequence{0};
std::atomic<uint32_t> g_tv_last_bink_result{0};
thread_local bool g_tv_final_path_active = false;
thread_local uint32_t g_tv_final_resolve_count = 0;
thread_local uint64_t g_tv_final_sequence = 0;

bool ConsumeTvPresentTraceBudget() {
  uint32_t remaining = g_tv_trace_present_remaining.load(std::memory_order_relaxed);
  while (remaining &&
         !g_tv_trace_present_remaining.compare_exchange_weak(
             remaining, remaining - 1, std::memory_order_relaxed, std::memory_order_relaxed)) {}
  return remaining != 0;
}

bool ConsumeTvEventTraceBudget() {
  uint32_t remaining = g_tv_trace_event_remaining.load(std::memory_order_relaxed);
  while (remaining &&
         !g_tv_trace_event_remaining.compare_exchange_weak(
             remaining, remaining - 1, std::memory_order_relaxed, std::memory_order_relaxed)) {}
  return remaining != 0;
}

const char* TvPresentOriginName(uint32_t origin) {
  switch (origin) {
    case 1:
      return "main";
    case 2:
      return "worker";
    default:
      return "other";
  }
}



struct VectorFontOwnerBinding {
  uint32_t owner_slot;
  uint32_t logical_font_id;
};

// sub_821F6098 initializes these owners in the retail order font1, font3,
// then the conditionally loaded font2. The owner is not itself the D3D texture
// handle: sub_828E0048 obtains that handle through the owner's virtual method.
constexpr std::array<VectorFontOwnerBinding, 3> kVectorFontOwnerBindings = {{
    {0x82B99B9C, 1},
    {0x82B99D90, 3},
    {0x82B99F84, 2},
}};

uint32_t LoadU32(uint8_t* base, uint32_t address);

uint32_t IdentifyVectorFontOwner(uint8_t* base, uint32_t owner) {
  if (!owner) {
    return 0;
  }
  for (const auto& binding : kVectorFontOwnerBindings) {
    if (LoadU32(base, binding.owner_slot) == owner) {
      return binding.logical_font_id;
    }
  }
  return 0;
}

class ScopedVectorFontBinding final {
 public:
  ScopedVectorFontBinding(uint32_t logical_font_id, uint32_t owner, uint32_t outer_stage)
      : previous_id_(g_vector_font_id),
        previous_owner_(g_vector_font_owner),
        previous_outer_stage_(g_vector_font_outer_stage) {
    g_vector_font_id = logical_font_id;
    g_vector_font_owner = owner;
    g_vector_font_outer_stage = outer_stage;
  }

  ~ScopedVectorFontBinding() {
    g_vector_font_id = previous_id_;
    g_vector_font_owner = previous_owner_;
    g_vector_font_outer_stage = previous_outer_stage_;
  }

 private:
  uint32_t previous_id_;
  uint32_t previous_owner_;
  uint32_t previous_outer_stage_;
};

struct CapturedNativeCommand {
  std::shared_ptr<FireTraceContext> fire_capture;
  CommandType type = CommandType::kPresent;
  uint32_t selector_mask = 0;
  std::vector<uint8_t> bytes;
  std::vector<uint8_t> payload;
  CapturedDrawSnapshot draw_snapshot;
  std::shared_ptr<const gta4::scene_producer::CompiledPrimitive> compiled;
  std::shared_ptr<PhoneTraceContext> phone_capture;
  bool draw_diagnostic_valid = false;
  uint32_t capture_frame = 0;
  uint32_t capture_device = 0;
  uint32_t capture_build_object = 0;
  uint32_t capture_command_ordinal = 0;
  uint32_t capture_vertex_shader = 0;
  uint32_t capture_pixel_shader = 0;
  uint32_t capture_vertex_declaration = 0;
  uint32_t capture_index_buffer = 0;
  uint64_t capture_constants_hash = 0;
  uint64_t capture_transform_hash = 0;
  std::array<uint32_t, 16> capture_transform{};
};

struct CachedNativeCommandList {
  std::vector<CapturedNativeCommand> commands;
};

struct ActiveNativeCommandCapture {
  bool active = false;
  uint8_t* base = nullptr;
  uint32_t build_object = 0;
  uint32_t selector_mask = 0;
  std::vector<CapturedNativeCommand> commands;
};

thread_local ActiveNativeCommandCapture g_active_native_capture;
std::mutex g_cached_native_command_lists_mutex;
std::unordered_map<uint32_t, std::shared_ptr<const CachedNativeCommandList>>
    g_cached_native_command_lists;
std::mutex g_vertex_declaration_diagnostic_mutex;
std::unordered_map<uint32_t, bool> g_logged_vertex_declarations;

struct NativeShaderBindingDiagnosticState {
  uint32_t vertex_shader = 0;
  uint32_t pixel_shader = 0;
};

std::mutex g_shader_binding_diagnostic_mutex;
std::unordered_map<uint32_t, NativeShaderBindingDiagnosticState> g_shader_bindings_by_device;

uint8_t* GuestPointer(uint8_t* base, uint32_t address) {
  return base + address + REX_PHYS_HOST_OFFSET(address);
}

void TrackNativeShaderBinding(uint32_t device, ShaderStage stage, uint32_t shader) {
  if (!rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace)) {
    return;
  }
  std::lock_guard lock(g_shader_binding_diagnostic_mutex);
  NativeShaderBindingDiagnosticState& state = g_shader_bindings_by_device[device];
  if (stage == ShaderStage::kVertex) {
    state.vertex_shader = shader;
  } else {
    state.pixel_shader = shader;
  }
}

NativeShaderBindingDiagnosticState CaptureNativeShaderBindings(uint32_t device) {
  std::lock_guard lock(g_shader_binding_diagnostic_mutex);
  const auto found = g_shader_bindings_by_device.find(device);
  return found != g_shader_bindings_by_device.end() ? found->second
                                                    : NativeShaderBindingDiagnosticState{};
}

void CaptureDrawState(uint8_t* base, uint32_t device, CapturedDrawSnapshot& snapshot) {
  if (base && device) CaptureDrawSnapshot(GuestPointer(base, device), snapshot);
}

uint8_t LoadU8(uint8_t* base, uint32_t address) {
  return *reinterpret_cast<volatile uint8_t*>(GuestPointer(base, address));
}

uint16_t LoadU16(uint8_t* base, uint32_t address) {
  return __builtin_bswap16(*reinterpret_cast<volatile uint16_t*>(GuestPointer(base, address)));
}

uint32_t LoadU32(uint8_t* base, uint32_t address) {
  return __builtin_bswap32(*reinterpret_cast<volatile uint32_t*>(GuestPointer(base, address)));
}

float LoadF32(uint8_t* base, uint32_t address) {
  return std::bit_cast<float>(LoadU32(base, address));
}

struct NativeTitleLightSetupSnapshot {
  uint32_t technique = 0;
  uint32_t flags = 0;
  uint32_t radius_bits = 0;
  uint32_t intensity_bits = 0;
  uint32_t auxiliary_bits = 0;

  bool operator==(const NativeTitleLightSetupSnapshot& other) const {
    return technique == other.technique && flags == other.flags;
  }
};

struct NativeTitleLightDrawSnapshot {
  uint32_t setup = 0;
  uint32_t technique = 0;
  std::array<uint32_t, 4> data{};

  bool operator==(const NativeTitleLightDrawSnapshot& other) const {
    return setup == other.setup && technique == other.technique;
  }
};

template <typename Snapshot>
struct NativeTitleLightTraceState {
  Snapshot snapshot{};
  uint64_t observations = 0;
};

std::mutex g_native_title_light_trace_mutex;
std::unordered_map<uint32_t, NativeTitleLightTraceState<NativeTitleLightSetupSnapshot>>
    g_native_title_light_setup_states;
std::unordered_map<uint32_t, NativeTitleLightTraceState<NativeTitleLightDrawSnapshot>>
    g_native_title_light_draw_states;
std::atomic<uint64_t> g_native_title_light_event_sequence{0};

void TraceNativeTitleLightSetup(uint8_t* base, uint32_t object, uint32_t caller, uint32_t device) {
  if (!IsNativeLightLoopTraceEnabled() || !object) {
    return;
  }
  const uint32_t instance = object;
  const NativeTitleLightSetupSnapshot snapshot{
      LoadU32(base, object + 80), LoadU32(base, object + 96), LoadU32(base, object + 84),
      LoadU32(base, object + 88), LoadU32(base, object + 92)};
  bool first = false;
  bool changed = false;
  uint64_t observations = 0;
  {
    std::lock_guard lock(g_native_title_light_trace_mutex);
    auto [entry, inserted] = g_native_title_light_setup_states.try_emplace(instance);
    first = inserted;
    changed = inserted || !(entry->second.snapshot == snapshot);
    observations = ++entry->second.observations;
    if (changed) {
      entry->second.snapshot = snapshot;
    }
  }
  if (!changed) {
    return;
  }
  const uint64_t sequence =
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
  REXLOG_INFO(
      "gta4-native-light-event: layer=title point=setup event={} sequence={} observation={} "
      "instance={:08X} object={:08X} caller={:08X} device={:08X} technique={:08X} "
      "flags={:08X} radius-bits={:08X} intensity-bits={:08X} auxiliary-bits={:08X}",
      first ? "first" : "changed", sequence, observations, instance, object, caller, device,
      snapshot.technique, snapshot.flags, snapshot.radius_bits, snapshot.intensity_bits,
      snapshot.auxiliary_bits);
}

void TraceNativeTitleLightDraw(uint8_t* base, uint32_t object, uint32_t caller, uint32_t device) {
  if (!IsNativeLightLoopTraceEnabled() || !object) {
    return;
  }
  const uint32_t instance = object;
  NativeTitleLightDrawSnapshot snapshot{};
  snapshot.setup = LoadU32(base, object + 24);
  snapshot.technique = LoadU32(base, object + 28);
  snapshot.data = {LoadU32(base, object + 8), LoadU32(base, object + 12),
                   LoadU32(base, object + 16), LoadU32(base, object + 20)};
  bool first = false;
  bool changed = false;
  uint64_t observations = 0;
  {
    std::lock_guard lock(g_native_title_light_trace_mutex);
    auto [entry, inserted] = g_native_title_light_draw_states.try_emplace(instance);
    first = inserted;
    changed = inserted || !(entry->second.snapshot == snapshot);
    observations = ++entry->second.observations;
    if (changed) {
      entry->second.snapshot = snapshot;
    }
  }
  if (!changed) {
    return;
  }
  const uint64_t sequence =
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
  REXLOG_INFO(
      "gta4-native-light-event: layer=title point=draw event={} sequence={} observation={} "
      "instance={:08X} object={:08X} caller={:08X} device={:08X} setup={:08X} "
      "technique={:08X} data={:08X},{:08X},{:08X},{:08X}",
      first ? "first" : "changed", sequence, observations, instance, object, caller, device,
      snapshot.setup, snapshot.technique, snapshot.data[0], snapshot.data[1], snapshot.data[2],
      snapshot.data[3]);
}

constexpr std::array<uint32_t, 4> kDeferredLocalLightSelectorCallers = {
    0x822B13A4,  // Stencil volume, camera inside.
    0x822B13C0,  // Stencil volume, camera outside.
    0x822B142C,  // Accumulation, camera inside.
    0x822B1448,  // Accumulation, camera outside.
};

bool IsDeferredLocalLightSelectorCaller(uint32_t caller) {
  return std::find(kDeferredLocalLightSelectorCallers.begin(),
                   kDeferredLocalLightSelectorCallers.end(),
                   caller) != kDeferredLocalLightSelectorCallers.end();
}

const char* DeferredLightTechniqueName(uint32_t technique) {
  switch (technique) {
    case 0:
      return "lightNoDirectional";
    case 1:
      return "lightShadowDirectional";
    case 2:
      return "default-technique-fallback";
    case 3:
      return "stencilVolumePoint";
    case 4:
    case 5:
    case 6:
    case 7:
      return "lightVolumePoint";
    case 8:
      return "lightVolumeShadowPoint";
    case 9:
      return "fillerVolumeShadowPoint";
    case 10:
    case 11:
    case 12:
      return "fillerVolumePoint";
    case 13:
      return "lightShafts";
    case 14:
      return "corona";
    case 15:
      return "paraboloid_corona";
    case 16:
      return "brightlight";
    case 17:
      return "smokeBoard";
    case 18:
      return "ambientScaleVolume";
    case 19:
      return "lightVolumeTexPoint";
    case 20:
      return "lightVolumeShadowTexPoint";
    case 21:
    case 22:
      return "gbufferDepthCopy";
    case 23:
      return "refMipBlur";
    case 24:
      return "waterFx";
    default:
      return "out-of-range";
  }
}

struct NativeLocalLightSelectionSnapshot {
  uint32_t technique = 0;
  uint32_t variant = 0;
  uint32_t caller = 0;
  uint32_t type = 0;
  uint32_t flags = 0;
  uint32_t radius_bits = 0;
  uint32_t parameter0_bits = 0;
  uint32_t parameter1_bits = 0;
  uint32_t texture0 = 0;
  uint32_t texture1 = 0;

  bool operator==(const NativeLocalLightSelectionSnapshot&) const = default;
};

struct NativeLocalLightSelectionState {
  NativeLocalLightSelectionSnapshot snapshot{};
  uint64_t observations = 0;
};

struct ActiveNativeLocalLightSelection {
  uint32_t light = 0;
  uint32_t previous_context = 0;
  uint32_t technique = 0;
  uint32_t variant = 0;
  uint32_t caller = 0;
};

std::mutex g_native_local_light_selection_mutex;
std::unordered_map<uint32_t, NativeLocalLightSelectionState> g_native_local_light_selection_states;
thread_local ActiveNativeLocalLightSelection g_active_native_local_light_selection;
std::atomic<uint64_t> g_native_local_light_selection_sequence{0};

bool BeginNativeLocalLightSelection(PPCContext& ctx, uint8_t* base) {
  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t light = ctx.r30.u32;
  if (!IsNativeLightLoopTraceEnabled() || !IsDeferredLocalLightSelectorCaller(caller) ||
      light < 80) {
    return false;
  }

  if (g_active_native_local_light_selection.light) {
    REXLOG_WARN(
        "gta4-native-local-light: event=replaced light={:08X} technique={} variant={} "
        "caller={:08X} next-light={:08X}",
        g_active_native_local_light_selection.light,
        g_active_native_local_light_selection.technique,
        g_active_native_local_light_selection.variant, g_active_native_local_light_selection.caller,
        light);
    SetNativeLightTraceContext(g_active_native_local_light_selection.previous_context);
    g_active_native_local_light_selection = {};
  }

  const uint32_t technique = ctx.r3.u32;
  const uint32_t variant = ctx.r4.u32;
  const NativeLocalLightSelectionSnapshot snapshot{
      technique,
      variant,
      caller,
      LoadU32(base, light - 12),
      LoadU32(base, light - 8),
      LoadU32(base, light + 4),
      LoadU32(base, light + 8),
      LoadU32(base, light + 12),
      LoadU32(base, light + 16),
      LoadU32(base, light + 20),
  };

  bool first = false;
  bool changed = false;
  uint64_t observations = 0;
  {
    std::lock_guard lock(g_native_local_light_selection_mutex);
    auto [entry, inserted] = g_native_local_light_selection_states.try_emplace(light);
    first = inserted;
    changed = inserted || !(entry->second.snapshot == snapshot);
    observations = ++entry->second.observations;
    if (changed) {
      entry->second.snapshot = snapshot;
    }
  }

  const uint32_t previous_context = GetNativeLightTraceContext();
  g_active_native_local_light_selection = {light, previous_context, technique, variant, caller};
  SetNativeLightTraceContext(light);

  if (changed) {
    const uint64_t sequence =
        g_native_local_light_selection_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    REXLOG_INFO(
        "gta4-native-local-light: event={} sequence={} observation={} light={:08X} "
        "record={:08X} technique={}:{} variant={} caller={:08X} type={} flags={:08X} "
        "radius-bits={:08X} parameter-bits={:08X},{:08X} textures={:08X},{:08X}",
        first ? "first" : "changed", sequence, observations, light, light - 80, technique,
        DeferredLightTechniqueName(technique), variant, caller, snapshot.type, snapshot.flags,
        snapshot.radius_bits, snapshot.parameter0_bits, snapshot.parameter1_bits, snapshot.texture0,
        snapshot.texture1);
  }
  return true;
}

void EndNativeLocalLightSelection() {
  if (!g_active_native_local_light_selection.light) {
    return;
  }
  SetNativeLightTraceContext(g_active_native_local_light_selection.previous_context);
  g_active_native_local_light_selection = {};
}

bool IsNativeMode();

constexpr uint32_t kPrimaryDeferredLightListPointerGlobal = 0x82A99784;
constexpr uint32_t kSecondaryDeferredLightListPointerGlobal = 0x82A9978C;
constexpr uint32_t kPrimaryDeferredLightCountGlobal = 0x82CF2604;
constexpr uint32_t kSecondaryDeferredLightCountGlobal = 0x82CF2618;
constexpr uint32_t kPrimaryDeferredLightStride = 128;
constexpr uint32_t kSecondaryDeferredLightStride = 80;
constexpr uint32_t kNativeLocalLightCandidateLimit = 2048;

// Verified by sub_828C6568/sub_828C64C8 in generated/gta4_recomp.65.cpp.
constexpr uint32_t kActiveDeferredTechniqueGlobal = 0x831C3DE0;
constexpr uint32_t kDeferredTechniquePassTableOffset = 8;
constexpr uint32_t kDeferredTechniquePassStride = 32;
constexpr uint32_t kRetailNullClearColorGlobal = 0x82000A34;

struct NativeLightingExecutionFrame {
  uint32_t source_function = 0;
  LocalLightOccurrenceTracker local_occurrences;
};

thread_local std::vector<NativeLightingExecutionFrame> g_native_lighting_execution_stack;

class ScopedNativeLightingExecution {
 public:
  ScopedNativeLightingExecution(uint8_t* base, uint32_t source_function,
                               RenderExecutionStage stage, LightPassRole role,
                               LightSourceKind source = LightSourceKind::kUnknown,
                               uint32_t record_address = 0)
      : active_(IsNativeMode()) {
    if (!active_) {
      return;
    }
    LightingContext context{};
    context.occurrence_id = AcquireNativeLightingOccurrence();
    context.view_id = AcquireNativeLightingOccurrence();
    context.stage = stage;
    context.role = role;
    context.source = source;
    context.source_function = source_function;
    context.record_address = record_address;
    // sub_828BD648 publishes the viewport consumed by these execution paths.
    context.view_address = LoadU32(base, kCurrentViewportGlobal);
    scope_.emplace(context);
    g_native_lighting_execution_stack.push_back({source_function, {}});
  }

  ~ScopedNativeLightingExecution() {
    if (active_) {
      g_native_lighting_execution_stack.pop_back();
    }
  }

  ScopedNativeLightingExecution(const ScopedNativeLightingExecution&) = delete;
  ScopedNativeLightingExecution& operator=(const ScopedNativeLightingExecution&) = delete;

 private:
  bool active_ = false;
  std::optional<ScopedNativeLightingContext> scope_;
};

LightingContext CaptureNativeLightingSelection(uint8_t* base, PPCContext& ctx) {
  LightingContext context = GetNativeLightingContext();
  context.stage = RenderExecutionStage::kDeferredLighting;
  context.role = DeferredLightPassRole(ctx.r3.u32);
  context.requested_selector = ctx.r3.u32;
  context.requested_mode = ctx.r4.u32;
  context.selector_caller = uint32_t(ctx.lr);
  context.effective_technique = 0;
  context.effective_mode = kUnknownLightSelection;
  context.pass = 0;
  context.stencil_setup_expected = 0;
  context.record_address = 0;
  context.source = LightSourceKind::kUnknown;
  context.source_function = 0;
  context.view_address = LoadU32(base, kCurrentViewportGlobal);
  if (!context.view_id) {
    context.view_id = AcquireNativeLightingOccurrence();
  }
  context.occurrence_id = AcquireNativeLightingOccurrence();

  switch (context.selector_caller) {
    case 0x821BC5D0:
      // CDrawDefLight retains its command object in r31 (generated .4).
      context.source = LightSourceKind::kGlobalCommand;
      context.source_function = 0x821BC5B0;
      context.record_address = ctx.r31.u32;
      break;
    case 0x822B13A4:
    case 0x822B13C0:
      context.role = LightPassRole::kLocalStencilSetup;
      [[fallthrough]];
    case 0x822B142C:
    case 0x822B1448:
      // sub_822B0F08 adds 80 to the list base, then advances by 128.
      context.source = LightSourceKind::kPrimaryRecord;
      context.source_function = 0x822B0F08;
      context.record_address = ctx.r30.u32 >= 80 ? ctx.r30.u32 - 80 : 0;
      if (!g_native_lighting_execution_stack.empty() &&
          g_native_lighting_execution_stack.back().source_function == 0x822B0F08) {
        auto& occurrences = g_native_lighting_execution_stack.back().local_occurrences;
        context.stencil_setup_expected =
            context.role == LightPassRole::kLocalStencilSetup ||
            (context.role == LightPassRole::kLocalContribution &&
             occurrences.HasPending(context.record_address, context.view_address));
        context.occurrence_id = occurrences.Select(context.role, context.record_address,
                                                    context.view_address, context.occurrence_id);
      }
      break;
    case 0x822B0E50:
    case 0x822B0ECC:
    case 0x822B4C58:
    case 0x822B4C74:
    case 0x822B4C90:
    case 0x822B4CAC: {
      const uint32_t records = LoadU32(base, kPrimaryDeferredLightListPointerGlobal);
      context.source = LightSourceKind::kPrimaryRecord;
      context.source_function = context.role == LightPassRole::kAmbientVolume ? 0x822B0B90
                                                                            : 0x822B4640;
      context.record_address = records ? records + ctx.r29.u32 : 0;
      break;
    }
    case 0x822B49D0:
    case 0x822B49E8:
    case 0x822B4A08:
    case 0x822B4A20: {
      const uint32_t records = LoadU32(base, kSecondaryDeferredLightListPointerGlobal);
      context.source = LightSourceKind::kSecondaryRecord;
      context.source_function = 0x822B4640;
      context.record_address = records ? records + ctx.r28.u32 : 0;
      break;
    }
    case 0x82207454:
      context.source = LightSourceKind::kEffectBatch;
      context.source_function = 0x822072D0;
      break;
    case 0x8234A734:
      context.source = LightSourceKind::kEffectBatch;
      context.source_function = 0x8234A600;
      break;
    case 0x824F7614:
      context.source_function = 0x824F7328;
      context.role = LightPassRole::kGlobalStencil;
      break;
  }
  return context;
}

// Call-site return addresses are taken from the compiled PPC translation units,
// not the non-authoritative decompiler pseudocode. They identify the exact
// per-light loop and pass that selected a deferred technique.
enum class NativeLocalLightLoopKind : uint8_t {
  kNone,
  kCorona,
  kTypeThree,
  kPointSpot,
  kShaft,
  kWaterFx,
  kGlobalStencil,
};

enum class NativeLocalLightSource : uint8_t {
  kNone,
  kPrimary,
  kSecondary,
  kBucket,
  kSynthetic,
};

enum class NativeLocalLightOutcome : uint8_t {
  kUnknown,
  kSelected,
  kTypeFiltered,
  kDeferredFlagClear,
  kZeroExtent,
  kVisibilityRejected,
  kNoTechniqueSelection,
};

const char* NativeLocalLightLoopName(NativeLocalLightLoopKind kind) {
  switch (kind) {
    case NativeLocalLightLoopKind::kCorona:
      return "sub_822072D0";
    case NativeLocalLightLoopKind::kTypeThree:
      return "sub_822B0B90";
    case NativeLocalLightLoopKind::kPointSpot:
      return "sub_822B0F08";
    case NativeLocalLightLoopKind::kShaft:
      return "sub_822B4640";
    case NativeLocalLightLoopKind::kWaterFx:
      return "sub_8234A600";
    case NativeLocalLightLoopKind::kGlobalStencil:
      return "sub_824F7328";
    case NativeLocalLightLoopKind::kNone:
      break;
  }
  return "none";
}

const char* NativeLocalLightSourceName(NativeLocalLightSource source) {
  switch (source) {
    case NativeLocalLightSource::kPrimary:
      return "primary";
    case NativeLocalLightSource::kSecondary:
      return "secondary";
    case NativeLocalLightSource::kBucket:
      return "bucket";
    case NativeLocalLightSource::kSynthetic:
      return "synthetic";
    case NativeLocalLightSource::kNone:
      break;
  }
  return "none";
}

const char* NativeLocalLightOutcomeName(NativeLocalLightOutcome outcome) {
  switch (outcome) {
    case NativeLocalLightOutcome::kSelected:
      return "selected";
    case NativeLocalLightOutcome::kTypeFiltered:
      return "type-filtered";
    case NativeLocalLightOutcome::kDeferredFlagClear:
      return "deferred-flag-clear";
    case NativeLocalLightOutcome::kZeroExtent:
      return "zero-extent";
    case NativeLocalLightOutcome::kVisibilityRejected:
      return "visibility-rejected";
    case NativeLocalLightOutcome::kNoTechniqueSelection:
      return "no-technique-selection";
    case NativeLocalLightOutcome::kUnknown:
      break;
  }
  return "unknown";
}

struct NativeLocalLightCandidateSnapshot {
  NativeLocalLightSource source = NativeLocalLightSource::kNone;
  uint32_t instance = 0;
  uint32_t ordinal = 0;
  uint32_t type = 0;
  uint32_t flags = 0;
  uint32_t index = 0;
  uint32_t object = 0;
  std::array<uint32_t, 3> position_bits{};
  std::array<uint32_t, 3> extent_bits{};
  uint32_t auxiliary0 = 0;
  uint32_t auxiliary1 = 0;

  bool operator==(const NativeLocalLightCandidateSnapshot&) const = default;
};

struct NativeLocalLightLoopFrame {
  NativeLocalLightLoopKind kind = NativeLocalLightLoopKind::kNone;
  uint32_t caller = 0;
  uint32_t submitted_frame = 0;
  std::array<uint32_t, 4> arguments{};
  uint32_t primary_base = 0;
  uint32_t primary_count = 0;
  uint32_t secondary_base = 0;
  uint32_t secondary_count = 0;
  uint32_t bucket_count = 0;
  size_t context_depth = 0;
  uint32_t technique_calls = 0;
  uint32_t cookie_fallbacks = 0;
  uint32_t visibility_rejections = 0;
  uint32_t shadow_unavailable = 0;
  std::vector<NativeLocalLightCandidateSnapshot> candidates;
  std::unordered_set<uint32_t> selected_instances;
  std::unordered_map<uint32_t, NativeLocalLightOutcome> dynamic_outcomes;
};

struct NativeLocalLightTechniqueContext {
  uint32_t previous_context = 0;
  uint32_t previous_technique = 0xFFFFFFFFu;
  uint32_t previous_mode = 0;
  uint32_t instance = 0;
  uint32_t caller = 0;
};

struct NativeLocalLightCandidateEventState {
  NativeLocalLightCandidateSnapshot snapshot{};
  NativeLocalLightOutcome outcome = NativeLocalLightOutcome::kUnknown;
  uint32_t technique = 0;
  uint32_t mode = 0;
};

struct NativeLocalLightLoopEventState {
  uint32_t primary_base = 0;
  uint32_t primary_count = 0;
  uint32_t secondary_base = 0;
  uint32_t secondary_count = 0;
  uint32_t bucket_count = 0;
  uint32_t selected_count = 0;
  uint32_t technique_calls = 0;
  uint32_t cookie_fallbacks = 0;
  uint32_t visibility_rejections = 0;
  uint32_t shadow_unavailable = 0;

  bool operator==(const NativeLocalLightLoopEventState&) const = default;
};

thread_local std::vector<NativeLocalLightLoopFrame> g_native_local_light_loop_stack;
thread_local std::vector<NativeLocalLightTechniqueContext> g_native_local_light_context_stack;
std::mutex g_native_local_light_event_mutex;
std::unordered_map<uint64_t, NativeLocalLightCandidateEventState>
    g_native_local_light_candidate_event_states;
std::unordered_map<uint32_t, NativeLocalLightLoopEventState> g_native_local_light_loop_event_states;
std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>>
    g_native_local_light_technique_event_states;

struct NativeApartmentBulbClassifierSnapshot {
  uint32_t caller = 0;
  uint32_t technique = 0;
  uint32_t mode = 0;
  uint32_t flags = 0;
  uint32_t predicate_gate = 0;
  uint32_t predicate_result = 0;
  uint32_t selected_technique = 0;
  uint32_t light_type = 0;
  std::array<uint32_t, 3> position_bits{};

  bool operator==(const NativeApartmentBulbClassifierSnapshot&) const = default;
};

struct NativeApartmentBulbSourceSnapshot {
  uint32_t caller = 0;
  uint32_t owner = 0;
  uint32_t owner_vtable = 0;
  uint32_t owner_flags = 0;
  uint32_t light_type = 0;
  uint32_t flags = 0;
  std::array<uint32_t, 4> vector_pointers{};
  std::array<uint32_t, 3> position_bits{};
  std::array<uint32_t, 6> float_argument_bits{};

  bool operator==(const NativeApartmentBulbSourceSnapshot&) const = default;
};

struct NativeApartmentBulbConstructionSnapshot {
  uint32_t caller = 0;
  uint32_t destination = 0;
  uint32_t light_type = 0;
  uint32_t flags = 0;
  uint32_t position_pointer = 0;
  uint32_t direction_pointer = 0;
  uint32_t tangent_pointer = 0;
  uint32_t color_pointer = 0;
  std::array<uint32_t, 3> position_bits{};
  std::array<uint32_t, 10> preserved_registers{};

  bool operator==(const NativeApartmentBulbConstructionSnapshot&) const = default;
};

std::unordered_map<uint64_t, NativeApartmentBulbClassifierSnapshot>
    g_native_apartment_bulb_classifier_states;
std::unordered_map<uint64_t, NativeApartmentBulbConstructionSnapshot>
    g_native_apartment_bulb_construction_states;
std::unordered_map<uint64_t, NativeApartmentBulbSourceSnapshot>
    g_native_apartment_bulb_source_states;

uint32_t GetNativeLightSubmittedFrame(uint8_t* base) {
  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  return device ? LoadU32(base, device + kSubmittedFrameOffset) : 0;
}

bool IsNativeLightProvenanceTraceEnabled() {
  static const bool enabled =
      ReadNativeLightTraceSetting("REX_GTA4_NATIVE_LIGHT_TRACE_PROVENANCE");
  return IsNativeMode() && IsNativeLightTraceEnabled() && enabled;
}

// These scopes only add diagnostic provenance. They neither replace guest
// selection/admission logic nor extend the lifetime of a guest object/record.
struct NativeDeferredSelectorTrace {
  bool resolution_observed = false;
  bool resolution_succeeded = false;
  uint32_t explicit_handle = 0;
  uint32_t resolved_technique = 0;
  uint32_t return_pass_count = 0;
};

thread_local NativeDeferredSelectorTrace* g_native_deferred_selector_trace = nullptr;

class ScopedNativeDeferredSelectorTrace {
 public:
  ScopedNativeDeferredSelectorTrace()
      : previous_(g_native_deferred_selector_trace),
        active_(IsNativeLightProvenanceTraceEnabled()) {
    if (active_) {
      g_native_deferred_selector_trace = &trace_;
    }
  }

  ~ScopedNativeDeferredSelectorTrace() {
    if (active_) {
      g_native_deferred_selector_trace = previous_;
    }
  }

  ScopedNativeDeferredSelectorTrace(const ScopedNativeDeferredSelectorTrace&) = delete;
  ScopedNativeDeferredSelectorTrace& operator=(const ScopedNativeDeferredSelectorTrace&) = delete;

 private:
  NativeDeferredSelectorTrace trace_{};
  NativeDeferredSelectorTrace* previous_ = nullptr;
  bool active_ = false;
};

void TraceNativeDeferredSelectorResolution(uint8_t* base, const PPCContext& ctx, uint32_t caller,
                                           uint32_t effect, uint32_t material_index,
                                           uint32_t explicit_handle, uint32_t active_before) {
  auto* trace = g_native_deferred_selector_trace;
  if (!trace || caller != 0x824F6464) {
    return;
  }

  // generated .65:44726-44762: the null-handle branch leaves r11 == 0;
  // success leaves the newly stored technique in r11 and returns its pass
  // count in r3. __restgprlr_28 (.78:26528) preserves both registers. A
  // zero pass count alone is therefore not a reliable resolution result.
  trace->resolution_observed = true;
  trace->resolution_succeeded = ctx.r11.u32 != 0;
  trace->explicit_handle = explicit_handle;
  trace->resolved_technique = ctx.r11.u32;
  trace->return_pass_count = ctx.r3.u32;
  const LightingContext& lighting = GetNativeLightingContext();
  REXLOG_INFO(
      "gta4-native-light-selector: point=resolution sequence={} frame={} occurrence={} "
      "record={:08X} source-function={:08X} selector-caller={:08X} caller={:08X} "
      "requested-selector={} requested-mode={} effect={:08X} material-index={} "
      "handle-in-r6={:08X} handle-source={} resolution-success={} resolution-result={} "
      "return-r3={} return-r11={:08X} return-pass-count={} resolved-technique={:08X} "
      "active-before={:08X} active-after={:08X}",
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
      GetNativeLightSubmittedFrame(base), lighting.occurrence_id, lighting.record_address,
      lighting.source_function, lighting.selector_caller, caller, lighting.requested_selector,
      lighting.requested_mode, effect, material_index, explicit_handle,
      explicit_handle ? "explicit" : "fallback", trace->resolution_succeeded,
      trace->resolution_succeeded
          ? (trace->return_pass_count ? "resolved-with-passes" : "resolved-zero-passes")
          : "unresolved",
      ctx.r3.u32, ctx.r11.u32,
      trace->return_pass_count, trace->resolved_technique, active_before,
      LoadU32(base, kActiveDeferredTechniqueGlobal));
}

void TraceNativeDeferredSelectorPass(uint8_t* base, uint32_t caller) {
  const auto* trace = g_native_deferred_selector_trace;
  if (!trace || caller != 0x824F6470) {
    return;
  }
  const LightingContext& lighting = GetNativeLightingContext();
  REXLOG_INFO(
      "gta4-native-light-selector: point=pass-apply sequence={} frame={} occurrence={} "
      "record={:08X} source-function={:08X} selector-caller={:08X} caller={:08X} "
      "requested-selector={} requested-mode={} effective-mode={} effective-technique={:08X} "
      "pass={:08X} resolution-observed={} resolution-success={} handle-source={} "
      "return-pass-count={} mode-in-range={} technique-matches-resolution={}",
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
      GetNativeLightSubmittedFrame(base), lighting.occurrence_id, lighting.record_address,
      lighting.source_function, lighting.selector_caller, caller, lighting.requested_selector,
      lighting.requested_mode, lighting.effective_mode, lighting.effective_technique, lighting.pass,
      trace->resolution_observed, trace->resolution_succeeded,
      trace->resolution_observed ? (trace->explicit_handle ? "explicit" : "fallback") : "unknown",
      trace->return_pass_count,
      trace->resolution_observed && trace->resolution_succeeded &&
          lighting.effective_mode < trace->return_pass_count,
      trace->resolution_observed && trace->resolution_succeeded &&
          lighting.effective_technique == trace->resolved_technique);
}

struct NativeWorldLightProducerTrace {
  bool known = false;
  uint32_t caller = 0;
  uint32_t entity = 0;
  uint32_t model = 0;
  uint32_t ordinal = 0;
  uint32_t wrapper = 0;
  uint32_t attribute = 0;
  uint32_t attribute_flags = 0;
  uint32_t token = 0;
  uint32_t source_seed = 0;
  uint32_t room_handle = 0;
};

thread_local const NativeWorldLightProducerTrace* g_native_world_light_producer_trace = nullptr;

class ScopedNativeWorldLightProducerTrace {
 public:
  explicit ScopedNativeWorldLightProducerTrace(const PPCContext& ctx)
      : previous_(g_native_world_light_producer_trace) {
    // sub_82208408 keeps entity/model/ordinal in r30/r23/r25. Its call at
    // 0x822089C0 passes the attribute wrapper in r3 and entity+ordinal in r9.
    // This retail token is not an allocation generation or a global object ID.
    trace_.caller = uint32_t(ctx.lr);
    if (trace_.caller == 0x822089C4) {
      trace_.known = true;
      trace_.entity = ctx.r30.u32;
      trace_.model = ctx.r23.u32;
      trace_.ordinal = ctx.r25.u32;
      trace_.wrapper = ctx.r3.u32;
      trace_.token = ctx.r9.u32;
      trace_.source_seed = ctx.r8.u32;
      trace_.room_handle = ctx.r10.u32;
    }
    g_native_world_light_producer_trace = &trace_;
  }

  ~ScopedNativeWorldLightProducerTrace() { g_native_world_light_producer_trace = previous_; }

  ScopedNativeWorldLightProducerTrace(const ScopedNativeWorldLightProducerTrace&) = delete;
  ScopedNativeWorldLightProducerTrace& operator=(const ScopedNativeWorldLightProducerTrace&) = delete;

 private:
  NativeWorldLightProducerTrace trace_{};
  const NativeWorldLightProducerTrace* previous_ = nullptr;
};

struct NativeLightSubmissionTrace {
  uint64_t submission = 0;
  uint32_t caller = 0;
  uint32_t source_r3 = 0;
  uint32_t type = 0;
  uint32_t flags = 0;
  uint32_t primary_copies = 0;
  NativeWorldLightProducerTrace world{};
};

thread_local NativeLightSubmissionTrace* g_native_light_submission_trace = nullptr;

class ScopedNativeLightSubmissionTrace {
 public:
  ScopedNativeLightSubmissionTrace(uint8_t* base, const PPCContext& ctx)
      : previous_(g_native_light_submission_trace),
        active_(IsNativeLightProvenanceTraceEnabled()) {
    if (!active_) {
      return;
    }
    trace_.submission =
        g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1;
    trace_.caller = uint32_t(ctx.lr);
    trace_.source_r3 = ctx.r3.u32;
    trace_.type = ctx.r4.u32;
    trace_.flags = ctx.r5.u32;
    const auto* world = g_native_world_light_producer_trace;
    if (world && world->known && world->wrapper == trace_.source_r3 &&
        (trace_.caller == 0x82208328 || trace_.caller == 0x822083F8 ||
         trace_.caller == 0x822B32B0)) {
      trace_.world = *world;
      // sub_822077D8 receives the actual attribute from wrapper vtable+12
      // at 0x82207848 and retains it in r31 through these registrar calls.
      // The intermediate sub_822B3268 does not change r31.
      trace_.world.attribute = ctx.r31.u32;
      trace_.world.attribute_flags =
          trace_.world.attribute ? LoadU32(base, trace_.world.attribute + 76) : 0;
    }
    g_native_light_submission_trace = &trace_;
  }

  ~ScopedNativeLightSubmissionTrace() {
    if (active_) {
      g_native_light_submission_trace = previous_;
    }
  }

  void TraceNoPrimaryCopy(uint8_t* base) const {
    if (!active_ || trace_.primary_copies) {
      return;
    }
    REXLOG_INFO(
        "gta4-native-light-producer: point=submit-no-primary-copy submission={} frame={} "
        "caller={:08X} source-r3={:08X} type={} flags-in={:08X} world-source-known={} "
        "entity={:08X} model={:08X} ordinal={} wrapper={:08X} attribute={:08X} "
        "token={:08X} allocation-generation=unknown",
        trace_.submission, GetNativeLightSubmittedFrame(base), trace_.caller, trace_.source_r3,
        trace_.type, trace_.flags, trace_.world.known, trace_.world.entity, trace_.world.model,
        trace_.world.ordinal, trace_.world.wrapper, trace_.world.attribute, trace_.world.token);
  }

  ScopedNativeLightSubmissionTrace(const ScopedNativeLightSubmissionTrace&) = delete;
  ScopedNativeLightSubmissionTrace& operator=(const ScopedNativeLightSubmissionTrace&) = delete;

 private:
  NativeLightSubmissionTrace trace_{};
  NativeLightSubmissionTrace* previous_ = nullptr;
  bool active_ = false;
};

void TraceNativePrimaryLightAdmission(uint8_t* base, uint32_t caller, uint32_t destination,
                                      uint32_t candidate) {
  if (!destination || (caller != 0x822B278C && caller != 0x822B27E8)) {
    return;
  }
  NativeLightSubmissionTrace submission{};
  if (g_native_light_submission_trace) {
    ++g_native_light_submission_trace->primary_copies;
    submission = *g_native_light_submission_trace;
  }
  // sub_822B2748 reaches these copies only after append/replacement admission.
  // sub_822B25A0 rotates the producer arena; a destination address is a reused
  // slot, not a persistent identity. Log the observed arena, never a fabricated
  // generation. Publication to the consumer occurs separately in sub_822B3698.
  const auto& world = submission.world;
  REXLOG_INFO(
      "gta4-native-light-producer: point=primary-admit sequence={} submission={} frame={} "
      "caller={:08X} admission={} record={:08X} candidate={:08X} producer-base={:08X} "
      "producer-arena={} source-caller={:08X} source-r3={:08X} type={} flags-in={:08X} "
      "record-type={} record-flags={:08X} record-token={:08X} record-shadow-index={:08X} "
      "world-source-known={} world-caller={:08X} entity={:08X} model={:08X} ordinal={} "
      "wrapper={:08X} attribute={:08X} attribute-flags={:08X} token={:08X} "
      "source-seed={:08X} room-handle={:08X} source-lifetime=live-call "
      "record-lifetime=arena-slot allocation-generation=unknown",
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
      submission.submission, GetNativeLightSubmittedFrame(base), caller,
      caller == 0x822B278C ? "append" : "replace", destination, candidate,
      LoadU32(base, 0x82A99780), LoadU32(base, 0x82CF2610), submission.caller,
      submission.source_r3, submission.type, submission.flags, LoadU32(base, destination + 68),
      LoadU32(base, destination + 72), LoadU32(base, destination + 96),
      LoadU32(base, destination + 100), world.known, world.caller, world.entity, world.model,
      world.ordinal, world.wrapper, world.attribute, world.attribute_flags, world.token,
      world.source_seed, world.room_handle);
}

uint64_t MakeNativeLocalLightCandidateKey(NativeLocalLightLoopKind kind,
                                          NativeLocalLightSource source, uint32_t instance) {
  return (uint64_t(uint8_t(kind)) << 56) | (uint64_t(uint8_t(source)) << 48) | instance;
}

NativeLocalLightCandidateSnapshot CapturePrimaryDeferredLight(uint8_t* base, uint32_t instance,
                                                              uint32_t ordinal) {
  NativeLocalLightCandidateSnapshot snapshot{};
  snapshot.source = NativeLocalLightSource::kPrimary;
  snapshot.instance = instance;
  snapshot.ordinal = ordinal;
  snapshot.type = LoadU32(base, instance + 68);
  snapshot.flags = LoadU32(base, instance + 72);
  snapshot.index = LoadU32(base, instance + 76);
  snapshot.object = LoadU32(base, instance + 80);
  snapshot.position_bits = {LoadU32(base, instance + 32), LoadU32(base, instance + 36),
                            LoadU32(base, instance + 40)};
  snapshot.extent_bits = {LoadU32(base, instance + 84), LoadU32(base, instance + 112),
                          LoadU32(base, instance + 116)};
  snapshot.auxiliary0 = LoadU32(base, instance + 96);
  snapshot.auxiliary1 = LoadU32(base, instance + 100);
  return snapshot;
}

NativeLocalLightCandidateSnapshot CaptureSecondaryDeferredLight(uint8_t* base, uint32_t instance,
                                                                uint32_t ordinal) {
  NativeLocalLightCandidateSnapshot snapshot{};
  snapshot.source = NativeLocalLightSource::kSecondary;
  snapshot.instance = instance;
  snapshot.ordinal = ordinal;
  snapshot.type = LoadU32(base, instance + 68);
  snapshot.flags = LoadU32(base, instance + 72);
  snapshot.index = LoadU32(base, instance + 76);
  snapshot.object = LoadU32(base, instance + 60);
  snapshot.position_bits = {LoadU32(base, instance), LoadU32(base, instance + 4),
                            LoadU32(base, instance + 8)};
  snapshot.extent_bits = {LoadU32(base, instance + 48), LoadU32(base, instance + 52),
                          LoadU32(base, instance + 56)};
  snapshot.auxiliary0 = LoadU32(base, instance + 64);
  snapshot.auxiliary1 = LoadU32(base, instance + 12);
  return snapshot;
}

void CaptureNativeLocalLightList(uint8_t* base, NativeLocalLightSource source, uint32_t list_base,
                                 uint32_t count, uint32_t stride,
                                 std::vector<NativeLocalLightCandidateSnapshot>& candidates) {
  if (!list_base || !count || !stride) {
    return;
  }
  const uint32_t captured_count = std::min(count, kNativeLocalLightCandidateLimit);
  candidates.reserve(candidates.size() + captured_count);
  for (uint32_t ordinal = 0; ordinal < captured_count; ++ordinal) {
    const uint32_t instance = list_base + ordinal * stride;
    candidates.push_back(source == NativeLocalLightSource::kSecondary
                             ? CaptureSecondaryDeferredLight(base, instance, ordinal)
                             : CapturePrimaryDeferredLight(base, instance, ordinal));
  }
}

NativeLocalLightLoopFrame BeginNativeLocalLightLoop(NativeLocalLightLoopKind kind, PPCContext& ctx,
                                                    uint8_t* base) {
  NativeLocalLightLoopFrame frame{};
  frame.kind = kind;
  frame.caller = uint32_t(ctx.lr);
  frame.submitted_frame = GetNativeLightSubmittedFrame(base);
  frame.arguments = {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32};
  frame.context_depth = g_native_local_light_context_stack.size();

  if (kind == NativeLocalLightLoopKind::kTypeThree ||
      kind == NativeLocalLightLoopKind::kPointSpot || kind == NativeLocalLightLoopKind::kShaft) {
    frame.primary_base = LoadU32(base, kPrimaryDeferredLightListPointerGlobal);
    frame.primary_count = LoadU32(base, kPrimaryDeferredLightCountGlobal);
  }
  if (kind == NativeLocalLightLoopKind::kShaft) {
    frame.secondary_base = LoadU32(base, kSecondaryDeferredLightListPointerGlobal);
    frame.secondary_count = LoadU32(base, kSecondaryDeferredLightCountGlobal);
  }
  if (kind == NativeLocalLightLoopKind::kTypeThree ||
      kind == NativeLocalLightLoopKind::kPointSpot || kind == NativeLocalLightLoopKind::kShaft) {
    CaptureNativeLocalLightList(base, NativeLocalLightSource::kPrimary, frame.primary_base,
                                frame.primary_count, kPrimaryDeferredLightStride, frame.candidates);
  }
  if (kind == NativeLocalLightLoopKind::kShaft) {
    CaptureNativeLocalLightList(base, NativeLocalLightSource::kSecondary, frame.secondary_base,
                                frame.secondary_count, kSecondaryDeferredLightStride,
                                frame.candidates);
  }
  if (kind == NativeLocalLightLoopKind::kWaterFx && frame.arguments[2]) {
    for (uint32_t bucket = 0; bucket < 4; ++bucket) {
      frame.bucket_count += LoadU32(base, frame.arguments[2] + bucket * 12);
    }
  }
  return frame;
}

NativeLocalLightOutcome DetermineNativeLocalLightOutcome(
    const NativeLocalLightLoopFrame& frame, const NativeLocalLightCandidateSnapshot& candidate) {
  if (frame.selected_instances.contains(candidate.instance)) {
    return NativeLocalLightOutcome::kSelected;
  }
  if (const auto dynamic = frame.dynamic_outcomes.find(candidate.instance);
      dynamic != frame.dynamic_outcomes.end()) {
    return dynamic->second;
  }
  if (frame.kind == NativeLocalLightLoopKind::kTypeThree && candidate.type != 3) {
    return NativeLocalLightOutcome::kTypeFiltered;
  }
  if (frame.kind == NativeLocalLightLoopKind::kPointSpot && candidate.type != 0 &&
      candidate.type != 2) {
    return NativeLocalLightOutcome::kTypeFiltered;
  }
  if (frame.kind == NativeLocalLightLoopKind::kShaft &&
      candidate.source == NativeLocalLightSource::kPrimary) {
    if (!(candidate.flags & 0x8)) {
      return NativeLocalLightOutcome::kDeferredFlagClear;
    }
    if (candidate.type != 0 && candidate.type != 2) {
      return NativeLocalLightOutcome::kTypeFiltered;
    }
    if (!candidate.extent_bits[1] || !candidate.extent_bits[2]) {
      return NativeLocalLightOutcome::kZeroExtent;
    }
  }
  return NativeLocalLightOutcome::kNoTechniqueSelection;
}

void LogNativeLocalLightCandidateTransition(const NativeLocalLightLoopFrame& frame,
                                            const NativeLocalLightCandidateSnapshot& candidate,
                                            NativeLocalLightOutcome outcome) {
  const uint64_t key =
      MakeNativeLocalLightCandidateKey(frame.kind, candidate.source, candidate.instance);
  bool first = false;
  bool changed = false;
  NativeLocalLightCandidateEventState previous{};
  {
    std::lock_guard lock(g_native_local_light_event_mutex);
    auto [entry, inserted] = g_native_local_light_candidate_event_states.try_emplace(key);
    first = inserted;
    previous = entry->second;
    changed =
        inserted || !(entry->second.snapshot == candidate) || entry->second.outcome != outcome;
    if (changed) {
      entry->second.snapshot = candidate;
      entry->second.outcome = outcome;
    }
  }
  if (!changed) {
    return;
  }
  REXLOG_INFO(
      "gta4-native-local-light: point=candidate event={} sequence={} frame={} loop={} "
      "source={} instance={:08X} ordinal={} outcome={}:previous={} type={} flags={:08X} "
      "index={:08X} object={:08X} position={:08X},{:08X},{:08X} "
      "extent={:08X},{:08X},{:08X} auxiliary={:08X},{:08X}",
      first ? "first" : "changed",
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
      frame.submitted_frame, NativeLocalLightLoopName(frame.kind),
      NativeLocalLightSourceName(candidate.source), candidate.instance, candidate.ordinal,
      NativeLocalLightOutcomeName(outcome),
      first ? "none" : NativeLocalLightOutcomeName(previous.outcome), candidate.type,
      candidate.flags, candidate.index, candidate.object, candidate.position_bits[0],
      candidate.position_bits[1], candidate.position_bits[2], candidate.extent_bits[0],
      candidate.extent_bits[1], candidate.extent_bits[2], candidate.auxiliary0,
      candidate.auxiliary1);
}

void FinishNativeLocalLightLoop(NativeLocalLightLoopFrame& frame) {
  while (g_native_local_light_context_stack.size() > frame.context_depth) {
    const NativeLocalLightTechniqueContext context = g_native_local_light_context_stack.back();
    g_native_local_light_context_stack.pop_back();
    SetNativeLightTraceContext(context.previous_context);
    SetNativeLightTraceTechnique(context.previous_technique);
    SetNativeLightTraceMode(context.previous_mode);
    REXLOG_WARN(
        "gta4-native-local-light: point=context-recovery sequence={} frame={} loop={} "
        "instance={:08X} begin-caller={:08X}",
        g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
        frame.submitted_frame, NativeLocalLightLoopName(frame.kind), context.instance,
        context.caller);
  }

  for (const NativeLocalLightCandidateSnapshot& candidate : frame.candidates) {
    LogNativeLocalLightCandidateTransition(frame, candidate,
                                           DetermineNativeLocalLightOutcome(frame, candidate));
  }

  const NativeLocalLightLoopEventState current{
      frame.primary_base,       frame.primary_count,     frame.secondary_base,
      frame.secondary_count,    frame.bucket_count,      uint32_t(frame.selected_instances.size()),
      frame.technique_calls,    frame.cookie_fallbacks, frame.visibility_rejections,
      frame.shadow_unavailable,
  };
  bool first = false;
  bool changed = false;
  NativeLocalLightLoopEventState previous{};
  {
    std::lock_guard lock(g_native_local_light_event_mutex);
    auto [entry, inserted] =
        g_native_local_light_loop_event_states.try_emplace(uint32_t(frame.kind));
    first = inserted;
    previous = entry->second;
    changed = inserted || !(entry->second == current);
    if (changed) {
      entry->second = current;
    }
  }
  if (changed) {
    REXLOG_INFO(
        "gta4-native-local-light: point=loop-summary event={} sequence={} frame={} loop={} "
        "caller={:08X} args={:08X},{:08X},{:08X},{:08X} "
        "primary={:08X}:{} secondary={:08X}:{} buckets={} candidates={} selected={} "
        "technique-calls={} cookie-fallbacks={} visibility-rejected={} shadow-unavailable={} "
        "previous-primary={} previous-secondary={} previous-selected={} previous-techniques={}",
        first ? "first" : "changed",
        g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
        frame.submitted_frame, NativeLocalLightLoopName(frame.kind), frame.caller,
        frame.arguments[0], frame.arguments[1], frame.arguments[2], frame.arguments[3],
        frame.primary_base, frame.primary_count, frame.secondary_base, frame.secondary_count,
        frame.bucket_count, frame.candidates.size(), frame.selected_instances.size(),
        frame.technique_calls, frame.cookie_fallbacks, frame.visibility_rejections,
        frame.shadow_unavailable, previous.primary_count, previous.secondary_count,
        previous.selected_count, previous.technique_calls);
  }
}

class ScopedNativeLocalLightLoop {
 public:
  ScopedNativeLocalLightLoop(NativeLocalLightLoopKind kind, PPCContext& ctx, uint8_t* base)
      : active_(IsNativeMode() && IsNativeLightLoopTraceEnabled()) {
    if (active_) {
      g_native_local_light_loop_stack.push_back(BeginNativeLocalLightLoop(kind, ctx, base));
    }
  }

  ScopedNativeLocalLightLoop(const ScopedNativeLocalLightLoop&) = delete;
  ScopedNativeLocalLightLoop& operator=(const ScopedNativeLocalLightLoop&) = delete;

  ~ScopedNativeLocalLightLoop() {
    if (!active_ || g_native_local_light_loop_stack.empty()) {
      return;
    }
    FinishNativeLocalLightLoop(g_native_local_light_loop_stack.back());
    g_native_local_light_loop_stack.pop_back();
  }

 private:
  bool active_ = false;
};

struct NativeLocalLightTechniqueSite {
  NativeLocalLightLoopKind kind = NativeLocalLightLoopKind::kNone;
  NativeLocalLightSource source = NativeLocalLightSource::kNone;
  uint32_t instance = 0;
  const char* label = "unknown";
};

NativeLocalLightTechniqueSite ResolveNativeLocalLightTechniqueSite(uint8_t* base, PPCContext& ctx,
                                                                   uint32_t caller) {
  const uint32_t primary_base = LoadU32(base, kPrimaryDeferredLightListPointerGlobal);
  const uint32_t secondary_base = LoadU32(base, kSecondaryDeferredLightListPointerGlobal);
  switch (caller) {
    case 0x82207454:
      return {NativeLocalLightLoopKind::kCorona, NativeLocalLightSource::kSynthetic,
              0x822072D0, "corona-batch"};
    case 0x822B0E50:
    case 0x822B0ECC:
      return {NativeLocalLightLoopKind::kTypeThree, NativeLocalLightSource::kPrimary,
              primary_base ? primary_base + ctx.r29.u32 : 0, "type-three"};
    case 0x822B13A4:
    case 0x822B13C0:
    case 0x822B142C:
    case 0x822B1448:
      return {NativeLocalLightLoopKind::kPointSpot, NativeLocalLightSource::kPrimary,
              ctx.r30.u32 >= 80 ? ctx.r30.u32 - 80 : 0, "point-spot"};
    case 0x822B49D0:
    case 0x822B49E8:
    case 0x822B4A08:
    case 0x822B4A20:
      return {NativeLocalLightLoopKind::kShaft, NativeLocalLightSource::kSecondary,
              secondary_base ? secondary_base + ctx.r28.u32 : 0, "shaft-secondary"};
    case 0x822B4C58:
    case 0x822B4C74:
    case 0x822B4C90:
    case 0x822B4CAC:
      return {NativeLocalLightLoopKind::kShaft, NativeLocalLightSource::kPrimary,
              primary_base ? primary_base + ctx.r29.u32 : 0, "shaft-primary"};
    case 0x8234A734:
      return {NativeLocalLightLoopKind::kWaterFx, NativeLocalLightSource::kBucket,
              ctx.r19.u32 ? LoadU32(base, ctx.r19.u32) : 0, "waterFx-batch"};
    case 0x824F7614:
      return {NativeLocalLightLoopKind::kGlobalStencil, NativeLocalLightSource::kSynthetic,
              0x824F7328, "global-stencil"};
    default:
      break;
  }
  return {};
}

NativeLocalLightTechniqueSite ResolveNativeLocalLightBranchSite(uint8_t* base, PPCContext& ctx,
                                                                uint32_t caller) {
  const uint32_t primary_base = LoadU32(base, kPrimaryDeferredLightListPointerGlobal);
  switch (caller) {
    case 0x822B0C8C:
    case 0x822B0D5C:
      return {NativeLocalLightLoopKind::kTypeThree, NativeLocalLightSource::kPrimary,
              primary_base ? primary_base + ctx.r29.u32 : 0, "type-three"};
    case 0x822B104C:
    case 0x822B1120:
    case 0x822B1144:
      return {NativeLocalLightLoopKind::kPointSpot, NativeLocalLightSource::kPrimary,
              ctx.r30.u32 >= 80 ? ctx.r30.u32 - 80 : 0, "point-spot"};
    case 0x822B4B04:
    case 0x822B4B30:
      return {NativeLocalLightLoopKind::kShaft, NativeLocalLightSource::kPrimary,
              primary_base ? primary_base + ctx.r29.u32 : 0, "shaft-primary"};
    default:
      break;
  }
  return {};
}

NativeLocalLightLoopFrame* FindNativeLocalLightLoopFrame(NativeLocalLightLoopKind kind) {
  for (auto frame = g_native_local_light_loop_stack.rbegin();
       frame != g_native_local_light_loop_stack.rend(); ++frame) {
    if (frame->kind == kind) {
      return &*frame;
    }
  }
  return nullptr;
}

void TraceNativeApartmentBulbClassifier(uint8_t* base, PPCContext& ctx) {
  const uint32_t caller = uint32_t(ctx.lr);
  if (caller != 0x822B13A4 && caller != 0x822B13C0 && caller != 0x822B142C &&
      caller != 0x822B1448) {
    return;
  }

  const NativeLocalLightTechniqueSite site =
      ResolveNativeLocalLightTechniqueSite(base, ctx, caller);
  if (!site.instance) {
    return;
  }
  const std::array<uint32_t, 3> position_bits = {LoadU32(base, site.instance + 32),
                                                 LoadU32(base, site.instance + 36),
                                                 LoadU32(base, site.instance + 40)};
  if (position_bits[1] != 0xC3F92482u || position_bits[2] != 0x41A8A5E7u ||
      (position_bits[0] != 0x445F214Au && position_bits[0] != 0x445EA085u)) {
    return;
  }

  const uint32_t flags = LoadU32(base, site.instance + 72);
  const uint32_t stack = ctx.r1.u32;
  const std::array<uint32_t, 3> delta_bits = {
      LoadU32(base, stack + 144), LoadU32(base, stack + 148), LoadU32(base, stack + 152)};
  const uint32_t classifier_data = LoadU32(base, stack + 96);
  const uint32_t threshold_radius_bits = classifier_data ? LoadU32(base, classifier_data + 716) : 0;
  const uint32_t threshold_scale_bits = LoadU32(base, ctx.r16.u32 - 25992);
  const uint32_t numerator_bits = std::bit_cast<uint32_t>(float(ctx.f31.f64));

  const NativeApartmentBulbClassifierSnapshot snapshot{
      caller,      ctx.r3.u32,  ctx.r4.u32,  flags,         ctx.r26.u32,
      ctx.r29.u32, ctx.r28.u32, ctx.r31.u32, position_bits,
  };
  const uint64_t key = (uint64_t(position_bits[0]) << 32) | caller;
  bool first = false;
  bool changed = false;
  {
    std::lock_guard lock(g_native_local_light_event_mutex);
    auto [entry, inserted] = g_native_apartment_bulb_classifier_states.try_emplace(key);
    first = inserted;
    changed = inserted || !(entry->second == snapshot);
    if (changed) {
      entry->second = snapshot;
    }
  }
  if (!changed) {
    return;
  }

  const std::array<float, 3> delta = {std::bit_cast<float>(delta_bits[0]),
                                      std::bit_cast<float>(delta_bits[1]),
                                      std::bit_cast<float>(delta_bits[2])};
  const double delta_length_squared =
      std::fma(double(delta[0]), double(delta[0]),
               std::fma(double(delta[1]), double(delta[1]), double(delta[2]) * double(delta[2])));
  const double delta_length = delta_length_squared >= 0.0
                                  ? std::sqrt(delta_length_squared)
                                  : std::numeric_limits<double>::quiet_NaN();
  const double numerator = double(std::bit_cast<float>(numerator_bits));
  const double ratio =
      delta_length > 0.0 ? numerator / delta_length : std::numeric_limits<double>::infinity();
  const double threshold = double(std::bit_cast<float>(threshold_radius_bits)) *
                           double(std::bit_cast<float>(threshold_scale_bits));
  const bool predicate = ctx.r26.u32 == 1 && (ctx.r29.u32 & 0xFFu) == 1;
  const bool true_branch = caller == 0x822B13A4 || caller == 0x822B142C;
  const char* const stage =
      caller == 0x822B13A4 || caller == 0x822B13C0 ? "stencil" : "accumulation";

  REXLOG_INFO(
      "gta4-native-light-classifier: event={} sequence={} frame={} bulb={} "
      "instance={:08X} stage={} branch={} caller={:08X} technique={}:{} mode={} "
      "flags={:08X} bits=10:{},20:{},40:{},80:{},100:{},200:{},400:{} "
      "predicate={} consistent={} gate-r26={} result-r29={} selected-r28={} type-r31={} "
      "position={:.9g},{:.9g},{:.9g} delta={:.9g},{:.9g},{:.9g} "
      "delta-length={:.9g} numerator={:.9g} ratio={:.9g} threshold={:.9g} "
      "ratio-ge-threshold={} raw-delta={:08X},{:08X},{:08X} "
      "raw-radius={:08X} raw-scale={:08X} raw-numerator={:08X}",
      first ? "first" : "changed",
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
      GetNativeLightSubmittedFrame(base),
      position_bits[0] == 0x445F214Au ? "bulb-x892" : "bulb-x890", position_bits[0], stage,
      true_branch ? "predicate-true" : "predicate-false", caller, ctx.r3.u32,
      DeferredLightTechniqueName(ctx.r3.u32), ctx.r4.u32, flags, bool(flags & 0x10u),
      bool(flags & 0x20u), bool(flags & 0x40u), bool(flags & 0x80u), bool(flags & 0x100u),
      bool(flags & 0x200u), bool(flags & 0x400u), predicate, predicate == true_branch, ctx.r26.u32,
      ctx.r29.u32, ctx.r28.u32, ctx.r31.u32, std::bit_cast<float>(position_bits[0]),
      std::bit_cast<float>(position_bits[1]), std::bit_cast<float>(position_bits[2]), delta[0],
      delta[1], delta[2], delta_length, numerator, ratio, threshold, ratio >= threshold,
      delta_bits[0], delta_bits[1], delta_bits[2], threshold_radius_bits, threshold_scale_bits,
      numerator_bits);
}

void TraceNativeApartmentBulbSource(uint8_t* base, PPCContext& ctx) {
  const uint32_t position_pointer = ctx.r8.u32;
  if (!position_pointer) {
    return;
  }
  const std::array<uint32_t, 3> position_bits = {LoadU32(base, position_pointer),
                                                 LoadU32(base, position_pointer + 4),
                                                 LoadU32(base, position_pointer + 8)};
  if (position_bits[1] != 0xC3F92482u || position_bits[2] != 0x41A8A5E7u ||
      (position_bits[0] != 0x445F214Au && position_bits[0] != 0x445EA085u)) {
    return;
  }

  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t owner = ctx.r3.u32;
  const NativeApartmentBulbSourceSnapshot snapshot{
      caller,
      owner,
      owner ? LoadU32(base, owner) : 0,
      owner ? LoadU32(base, owner + 76) : 0,
      ctx.r4.u32,
      ctx.r5.u32,
      {ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32},
      position_bits,
      {std::bit_cast<uint32_t>(float(ctx.f1.f64)), std::bit_cast<uint32_t>(float(ctx.f2.f64)),
       std::bit_cast<uint32_t>(float(ctx.f3.f64)), std::bit_cast<uint32_t>(float(ctx.f4.f64)),
       std::bit_cast<uint32_t>(float(ctx.f5.f64)), std::bit_cast<uint32_t>(float(ctx.f6.f64))},
  };
  const uint64_t key = (uint64_t(position_bits[0]) << 32) | caller;
  bool first = false;
  bool changed = false;
  {
    std::lock_guard lock(g_native_local_light_event_mutex);
    auto [entry, inserted] = g_native_apartment_bulb_source_states.try_emplace(key);
    first = inserted;
    changed = inserted || !(entry->second == snapshot);
    if (changed) {
      entry->second = snapshot;
    }
  }
  if (!changed) {
    return;
  }

  REXLOG_INFO(
      "gta4-native-light-source: event={} sequence={} frame={} bulb={} instance={:08X} "
      "caller={:08X} owner-r3={:08X} owner-vtable={:08X} owner-flags={:08X} "
      "owner-bit-00100000={} type-r4={} flags-in-r5={:08X} "
      "bits=10:{},20:{},40:{},80:{},100:{},200:{},400:{} "
      "vectors-r6-r9={:08X},{:08X},{:08X},{:08X} "
      "f1-f6={:.9g},{:.9g},{:.9g},{:.9g},{:.9g},{:.9g} "
      "raw-f1-f6={:08X},{:08X},{:08X},{:08X},{:08X},{:08X}",
      first ? "first" : "changed",
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
      GetNativeLightSubmittedFrame(base),
      position_bits[0] == 0x445F214Au ? "bulb-x892" : "bulb-x890", position_bits[0], caller,
      snapshot.owner, snapshot.owner_vtable, snapshot.owner_flags,
      bool(snapshot.owner_flags & 0x00100000u), snapshot.light_type, snapshot.flags,
      bool(snapshot.flags & 0x10u), bool(snapshot.flags & 0x20u), bool(snapshot.flags & 0x40u),
      bool(snapshot.flags & 0x80u), bool(snapshot.flags & 0x100u), bool(snapshot.flags & 0x200u),
      bool(snapshot.flags & 0x400u), snapshot.vector_pointers[0], snapshot.vector_pointers[1],
      snapshot.vector_pointers[2], snapshot.vector_pointers[3],
      std::bit_cast<float>(snapshot.float_argument_bits[0]),
      std::bit_cast<float>(snapshot.float_argument_bits[1]),
      std::bit_cast<float>(snapshot.float_argument_bits[2]),
      std::bit_cast<float>(snapshot.float_argument_bits[3]),
      std::bit_cast<float>(snapshot.float_argument_bits[4]),
      std::bit_cast<float>(snapshot.float_argument_bits[5]), snapshot.float_argument_bits[0],
      snapshot.float_argument_bits[1], snapshot.float_argument_bits[2],
      snapshot.float_argument_bits[3], snapshot.float_argument_bits[4],
      snapshot.float_argument_bits[5]);
}

void TraceNativeApartmentBulbConstruction(uint8_t* base, uint32_t caller, uint32_t destination,
                                          uint32_t light_type, uint32_t flags,
                                          uint32_t position_pointer, uint32_t direction_pointer,
                                          uint32_t tangent_pointer, uint32_t color_pointer,
                                          const std::array<uint32_t, 10>& preserved_registers) {
  if (!position_pointer) {
    return;
  }
  const std::array<uint32_t, 3> position_bits = {LoadU32(base, position_pointer),
                                                 LoadU32(base, position_pointer + 4),
                                                 LoadU32(base, position_pointer + 8)};
  if (position_bits[1] != 0xC3F92482u || position_bits[2] != 0x41A8A5E7u ||
      (position_bits[0] != 0x445F214Au && position_bits[0] != 0x445EA085u)) {
    return;
  }

  const NativeApartmentBulbConstructionSnapshot snapshot{
      caller,           destination,         light_type,      flags,
      position_pointer, direction_pointer,   tangent_pointer, color_pointer,
      position_bits,    preserved_registers,
  };
  const uint64_t key = (uint64_t(position_bits[0]) << 32) | caller;
  bool first = false;
  bool changed = false;
  {
    std::lock_guard lock(g_native_local_light_event_mutex);
    auto [entry, inserted] = g_native_apartment_bulb_construction_states.try_emplace(key);
    first = inserted;
    changed = inserted || !(entry->second == snapshot);
    if (changed) {
      entry->second = snapshot;
    }
  }
  if (!changed) {
    return;
  }

  const uint32_t written_type = destination ? LoadU32(base, destination + 68) : 0;
  const uint32_t written_flags = destination ? LoadU32(base, destination + 72) : 0;
  // sub_821677B8 walks a source array with r31 as its byte offset and
  // *(r30) as the current array base. Reconstruct that pointer at the constructor
  // boundary so the asset/list flag can be compared with the constructed record.
  const uint32_t source_record =
      caller == 0x8216798C && preserved_registers[8]
          ? preserved_registers[9] + LoadU32(base, preserved_registers[8])
          : 0;
  const uint32_t source_word0 = source_record ? LoadU32(base, source_record) : 0;
  const uint32_t source_word1 = source_record ? LoadU32(base, source_record + 4) : 0;
  REXLOG_INFO(
      "gta4-native-light-construction: event={} sequence={} frame={} bulb={} "
      "instance={:08X} caller={:08X} destination={:08X} type={}:written={} "
      "flags={:08X}:written={:08X} bits=10:{},20:{},40:{},80:{},100:{},200:{},400:{} "
      "position-pointer={:08X} direction-pointer={:08X} tangent-pointer={:08X} "
      "color-pointer={:08X} source-record={:08X} source-words={:08X},{:08X} "
      "registers-r22-r31={:08X},{:08X},{:08X},{:08X},{:08X},{:08X},{:08X},{:08X},{:08X},{:08X}",
      first ? "first" : "changed",
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
      GetNativeLightSubmittedFrame(base),
      position_bits[0] == 0x445F214Au ? "bulb-x892" : "bulb-x890", position_bits[0], caller,
      destination, light_type, written_type, flags, written_flags, bool(flags & 0x10u),
      bool(flags & 0x20u), bool(flags & 0x40u), bool(flags & 0x80u), bool(flags & 0x100u),
      bool(flags & 0x200u), bool(flags & 0x400u), position_pointer, direction_pointer,
      tangent_pointer, color_pointer, source_record, source_word0, source_word1,
      preserved_registers[0], preserved_registers[1], preserved_registers[2],
      preserved_registers[3], preserved_registers[4], preserved_registers[5],
      preserved_registers[6], preserved_registers[7], preserved_registers[8],
      preserved_registers[9]);
}

void TraceNativeLocalLightTechniqueBegin(uint8_t* base, PPCContext& ctx) {
  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t technique = ctx.r3.u32;
  const uint32_t mode = ctx.r4.u32;
  const NativeLocalLightTechniqueSite site =
      ResolveNativeLocalLightTechniqueSite(base, ctx, caller);
  if (site.kind == NativeLocalLightLoopKind::kNone || !site.instance) {
    return;
  }

  const bool verbose_loop_trace = IsNativeLightLoopTraceEnabled();
  if (verbose_loop_trace) {
    NativeLocalLightLoopFrame* frame = FindNativeLocalLightLoopFrame(site.kind);
    if (frame) {
      ++frame->technique_calls;
      frame->selected_instances.insert(site.instance);
    }
  }

  // Cached technique command lists are built before a physical light selects
  // them, so replay-time provenance comes from this thread-local scope. Keep
  // the scope active for the base light trace even when the high-volume loop
  // inventory is disabled; otherwise cached VS1/PS5/PS9 draws lose their light
  // and technique identity and cannot be targeted safely by diagnostics.
  g_native_local_light_context_stack.push_back({GetNativeLightTraceContext(),
                                                GetNativeLightTraceTechnique(),
                                                GetNativeLightTraceMode(), site.instance, caller});
  SetNativeLightTraceContext(site.instance);
  SetNativeLightTraceTechnique(technique);
  SetNativeLightTraceMode(mode);

  if (verbose_loop_trace) {
    const uint64_t key = (uint64_t(site.instance) << 32) | caller;
    bool first = false;
    bool changed = false;
    std::pair<uint32_t, uint32_t> previous{};
    {
      std::lock_guard lock(g_native_local_light_event_mutex);
      auto [entry, inserted] = g_native_local_light_technique_event_states.try_emplace(key);
      first = inserted;
      previous = entry->second;
      changed = inserted || entry->second.first != technique || entry->second.second != mode;
      if (changed) {
        entry->second = {technique, mode};
      }
    }
    if (changed) {
      REXLOG_INFO(
          "gta4-native-local-light: point=technique-begin event={} sequence={} frame={} "
          "loop={} source={} label={} instance={:08X} caller={:08X} "
          "technique={}:{} mode={} previous-technique={} previous-mode={} context-depth={}",
          first ? "first" : "changed",
          g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
          GetNativeLightSubmittedFrame(base), NativeLocalLightLoopName(site.kind),
          NativeLocalLightSourceName(site.source), site.label, site.instance, caller, technique,
          DeferredLightTechniqueName(technique), mode, previous.first, previous.second,
          g_native_local_light_context_stack.size());
    }
  }
}

bool IsNativeLocalLightTechniqueEndCaller(uint32_t caller) {
  switch (caller) {
    case 0x822077A0:
    case 0x822B0EDC:
    case 0x822B13D0:
    case 0x822B1458:
    case 0x822B49DC:
    case 0x822B4A14:
    case 0x822B4A2C:
    case 0x822B4C68:
    case 0x822B4CA0:
    case 0x822B4CBC:
    case 0x8234AA38:
    case 0x824F767C:
      return true;
    default:
      return false;
  }
}

void TraceNativeLocalLightTechniqueEnd(uint8_t* base, uint32_t caller) {
  if (!IsNativeLocalLightTechniqueEndCaller(caller) || g_native_local_light_context_stack.empty()) {
    return;
  }
  const NativeLocalLightTechniqueContext context = g_native_local_light_context_stack.back();
  g_native_local_light_context_stack.pop_back();
  SetNativeLightTraceContext(context.previous_context);
  SetNativeLightTraceTechnique(context.previous_technique);
  SetNativeLightTraceMode(context.previous_mode);
  if (IsNativeLightTraceDetailEnabled()) {
    REXLOG_INFO(
        "gta4-native-local-light: point=technique-end sequence={} frame={} instance={:08X} "
        "begin-caller={:08X} end-caller={:08X} context-depth={}",
        g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
        GetNativeLightSubmittedFrame(base), context.instance, context.caller, caller,
        g_native_local_light_context_stack.size());
  }
}

void MarkNativeLocalLightBranch(uint8_t* base, PPCContext& ctx, uint32_t caller,
                                NativeLocalLightOutcome outcome, const char* reason) {
  const NativeLocalLightTechniqueSite site = ResolveNativeLocalLightBranchSite(base, ctx, caller);
  if (site.kind == NativeLocalLightLoopKind::kNone || !site.instance) {
    return;
  }
  if (NativeLocalLightLoopFrame* frame = FindNativeLocalLightLoopFrame(site.kind)) {
    frame->dynamic_outcomes[site.instance] = outcome;
    if (outcome == NativeLocalLightOutcome::kVisibilityRejected) {
      ++frame->visibility_rejections;
    }
  }
  REXLOG_INFO(
      "gta4-native-local-light: point=skip-branch sequence={} frame={} loop={} source={} "
      "instance={:08X} caller={:08X} reason={}",
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
      GetNativeLightSubmittedFrame(base), NativeLocalLightLoopName(site.kind),
      NativeLocalLightSourceName(site.source), site.instance, caller, reason);
}

void TraceNativeLocalLightShadowUnavailable(uint8_t* base, PPCContext& ctx, uint32_t caller) {
  const NativeLocalLightTechniqueSite site = ResolveNativeLocalLightBranchSite(base, ctx, caller);
  if (site.kind == NativeLocalLightLoopKind::kNone || !site.instance) {
    return;
  }
  if (NativeLocalLightLoopFrame* frame = FindNativeLocalLightLoopFrame(site.kind)) {
    ++frame->shadow_unavailable;
  }
  REXLOG_INFO(
      "gta4-native-local-light: point=branch sequence={} frame={} loop={} source={} "
      "instance={:08X} caller={:08X} result=shadow-unavailable-fallback",
      g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
      GetNativeLightSubmittedFrame(base), NativeLocalLightLoopName(site.kind),
      NativeLocalLightSourceName(site.source), site.instance, caller);
}

struct CloudGuestStateSnapshot {
  uint32_t selected_slot = 0;
  uint32_t producer_slot = 0;
  std::array<uint64_t, 2> slot_hashes{};
  std::array<std::array<uint32_t, kCloudConsumedFieldOffsets.size()>, 2> consumed_fields{};
};

struct CloudProceduralSnapshot {
  uint32_t sky = 0;
  uint32_t procedural = 0;
  uint32_t backing = 0;
  uint32_t backing_vtable = 0;
  bool sky_valid = false;
  bool backing_valid = false;
  std::array<uint32_t, kCloudSkyProceduralFieldOffsets.size()> sky_fields{};
  std::array<uint32_t, kCloudProceduralFieldOffsets.size()> procedural_fields{};
  std::array<uint32_t, kCloudProceduralBackingFieldOffsets.size()> backing_fields{};
};

CloudGuestStateSnapshot CaptureCloudGuestState(uint8_t* base) {
  CloudGuestStateSnapshot snapshot{};
  snapshot.selected_slot = LoadU32(base, kCloudDoubleBufferIndexGlobal);
  snapshot.producer_slot = LoadU32(base, kCloudDoubleBufferProducerIndexGlobal);
  for (uint32_t slot = 0; slot < snapshot.slot_hashes.size(); ++slot) {
    const uint32_t slot_address = kCloudDoubleBufferBase + slot * kCloudDoubleBufferStride;
    snapshot.slot_hashes[slot] =
        XXH3_64bits(GuestPointer(base, slot_address), kCloudDoubleBufferStride);
    for (uint32_t field = 0; field < kCloudConsumedFieldOffsets.size(); ++field) {
      snapshot.consumed_fields[slot][field] =
          LoadU32(base, slot_address + kCloudConsumedFieldOffsets[field]);
    }
  }
  return snapshot;
}

CloudProceduralSnapshot CaptureCloudProceduralState(uint8_t* base) {
  CloudProceduralSnapshot snapshot{};
  snapshot.sky = LoadU32(base, kCloudSkyObjectGlobal);
  if (!snapshot.sky) {
    return snapshot;
  }
  snapshot.sky_valid = true;
  snapshot.procedural = snapshot.sky + kCloudProceduralObjectOffset;
  for (uint32_t field = 0; field < snapshot.sky_fields.size(); ++field) {
    snapshot.sky_fields[field] =
        LoadU32(base, snapshot.sky + kCloudSkyProceduralFieldOffsets[field]);
  }
  for (uint32_t field = 0; field < snapshot.procedural_fields.size(); ++field) {
    snapshot.procedural_fields[field] =
        LoadU32(base, snapshot.procedural + kCloudProceduralFieldOffsets[field]);
  }
  snapshot.backing = LoadU32(base, snapshot.procedural + kCloudProceduralBackingPointerOffset);
  if (!snapshot.backing) {
    return snapshot;
  }
  snapshot.backing_vtable = LoadU32(base, snapshot.backing);
  if (snapshot.backing_vtable != kCloudProceduralBackingVtable) {
    return snapshot;
  }
  snapshot.backing_valid = true;
  for (uint32_t field = 0; field < snapshot.backing_fields.size(); ++field) {
    snapshot.backing_fields[field] =
        LoadU32(base, snapshot.backing + kCloudProceduralBackingFieldOffsets[field]);
  }
  return snapshot;
}

std::string FormatCloudGuestState(const CloudGuestStateSnapshot& snapshot) {
  std::string result =
      fmt::format("producer={} consumer={} hashes={:016X}/{:016X}", snapshot.producer_slot,
                  snapshot.selected_slot, snapshot.slot_hashes[0], snapshot.slot_hashes[1]);
  for (uint32_t slot = 0; slot < snapshot.consumed_fields.size(); ++slot) {
    result += fmt::format(" slot{}=[", slot);
    for (uint32_t field = 0; field < kCloudConsumedFieldOffsets.size(); ++field) {
      const uint32_t word = snapshot.consumed_fields[slot][field];
      result += fmt::format("{}+{}:{:08X}:{:.9g}", field ? "," : "",
                            kCloudConsumedFieldOffsets[field], word, std::bit_cast<float>(word));
    }
    result += "]";
  }
  return result;
}

std::string FormatCloudProceduralState(const CloudProceduralSnapshot& snapshot) {
  std::string result = fmt::format(
      "sky={:08X}:{} proc={:08X} backing={:08X} vtable={:08X}:{}", snapshot.sky, snapshot.sky_valid,
      snapshot.procedural, snapshot.backing, snapshot.backing_vtable, snapshot.backing_valid);
  if (!snapshot.sky_valid) {
    return result;
  }
  result += " sky-fields=[";
  for (uint32_t field = 0; field < snapshot.sky_fields.size(); ++field) {
    const uint32_t word = snapshot.sky_fields[field];
    result += fmt::format("{}+{:X}:{:08X}:{:.9g}", field ? "," : "",
                          kCloudSkyProceduralFieldOffsets[field], word, std::bit_cast<float>(word));
  }
  result += "] proc-fields=[";
  for (uint32_t field = 0; field < snapshot.procedural_fields.size(); ++field) {
    const uint32_t word = snapshot.procedural_fields[field];
    result += fmt::format("{}+{:X}:{:08X}:{:.9g}", field ? "," : "",
                          kCloudProceduralFieldOffsets[field], word, std::bit_cast<float>(word));
  }
  result += "] backing-fields=[";
  if (snapshot.backing_valid) {
    for (uint32_t field = 0; field < snapshot.backing_fields.size(); ++field) {
      const uint32_t word = snapshot.backing_fields[field];
      result +=
          fmt::format("{}+{:X}:{:08X}:{:.9g}", field ? "," : "",
                      kCloudProceduralBackingFieldOffsets[field], word, std::bit_cast<float>(word));
    }
  }
  result += "]";
  return result;
}

uint32_t BeginCloudGuestTrace(std::atomic<uint32_t>& counter) {
  const uint32_t limit = REXCVAR_QUERY(uint32_t, gta4_trace_cloud_frames);
  if (!limit) {
    return 0;
  }
  const uint32_t ordinal = counter.fetch_add(1, std::memory_order_relaxed) + 1;
  return ordinal <= limit ? ordinal : 0;
}

const char* IdentifyDeferredWrapperRole(uint8_t* base, uint32_t wrapper) {
  if (!wrapper) {
    return "none";
  }
  constexpr std::array<const char*, 9> roles = {"gbuffer-0",    "gbuffer-1",    "gbuffer-2",
                                                "gbuffer-z",    "gbuffer-0-aa", "gbuffer-1-aa",
                                                "gbuffer-2-aa", "gbuffer-z-aa", "depth-alias"};
  for (size_t index = 0; index < kDeferredFullSizeWrapperGlobals.size(); ++index) {
    if (LoadU32(base, kDeferredFullSizeWrapperGlobals[index]) == wrapper) {
      return roles[index];
    }
  }
  if (LoadU32(base, kDeferredAliasGlobal) == wrapper) {
    return "gbuffer-2-alias";
  }
  return "other";
}

uint64_t LoadU64(uint8_t* base, uint32_t address) {
  return __builtin_bswap64(*reinterpret_cast<volatile uint64_t*>(GuestPointer(base, address)));
}

void StoreU8(uint8_t* base, uint32_t address, uint8_t value) {
  *reinterpret_cast<volatile uint8_t*>(GuestPointer(base, address)) = value;
}

void StoreU16(uint8_t* base, uint32_t address, uint16_t value) {
  *reinterpret_cast<volatile uint16_t*>(GuestPointer(base, address)) = __builtin_bswap16(value);
}

void StoreU32(uint8_t* base, uint32_t address, uint32_t value) {
  *reinterpret_cast<volatile uint32_t*>(GuestPointer(base, address)) = __builtin_bswap32(value);
}

void StoreU64(uint8_t* base, uint32_t address, uint64_t value) {
  *reinterpret_cast<volatile uint64_t*>(GuestPointer(base, address)) = __builtin_bswap64(value);
}

void StoreF32(uint8_t* base, uint32_t address, float value) {
  StoreU32(base, address, std::bit_cast<uint32_t>(value));
}

std::array<uint32_t, 16> CaptureLiveVertexTransform(uint8_t* base, uint32_t device) {
  std::array<uint32_t, 16> transform{};
  if (!base || !device) {
    return transform;
  }
  for (uint32_t index = 0; index < transform.size(); ++index) {
    transform[index] =
        LoadU32(base, device + kReplayVertexTransformConstantsOffset + index * sizeof(uint32_t));
  }
  return transform;
}

std::array<uint32_t, 16> CaptureSnapshotVertexTransform(const CapturedDrawSnapshot& snapshot) {
  std::array<uint32_t, 16> transform{};
  if (!snapshot.valid) {
    return transform;
  }
  for (uint32_t index = 0; index < transform.size(); ++index) {
    uint32_t raw = 0;
    std::memcpy(&raw,
                snapshot.shader_constants.data() + kReplayVertexTransformSnapshotOffset +
                    index * sizeof(uint32_t),
                sizeof(raw));
    transform[index] = __builtin_bswap32(raw);
  }
  return transform;
}

bool IsKnownOffscreenVertexTransform(const std::array<uint32_t, 16>& transform) {
  return transform[12] == 0x431B959E && transform[13] == 0x4311C5BE &&
         transform[14] == 0x3C7DD5B0 && transform[15] == 0x415D1833;
}

float SnapFontCoordinate(float coordinate, uint32_t extent) {
  if (!extent || !std::isfinite(coordinate)) {
    return coordinate;
  }
  const float extent_float = float(extent);
  return std::round(coordinate * extent_float) / extent_float;
}

template <size_t Size>
bool GuestStringEquals(uint8_t* base, uint32_t address, const char (&expected)[Size]) {
  if (!address) {
    return false;
  }
  for (size_t index = 0; index < Size; ++index) {
    if (LoadU8(base, address + uint32_t(index)) != uint8_t(expected[index])) {
      return false;
    }
  }
  return true;
}

bool IsDeferredAaResourceName(uint8_t* base, uint32_t address) {
  return GuestStringEquals(base, address, "_DEFERRED_GBUFFER_Z_AA_") ||
         GuestStringEquals(base, address, "_DEFERRED_GBUFFER_0_AA_") ||
         GuestStringEquals(base, address, "_DEFERRED_GBUFFER_1_AA_") ||
         GuestStringEquals(base, address, "_DEFERRED_GBUFFER_2_AA_");
}

struct ReflectionResourceName {
  ReflectionFamily family;
  ReflectionRole role;
  uint32_t logical_width;
  uint32_t logical_height;
  const char* name;
};

bool GetReflectionResourceName(uint8_t* base, uint32_t address, ReflectionResourceName& result) {
  if (GuestStringEquals(base, address, "MIRROR_RT")) {
    result = {ReflectionFamily::kMirror, ReflectionRole::kColor, 320, 180, "MIRROR_RT"};
  } else if (GuestStringEquals(base, address, "MIRROR_DT")) {
    result = {ReflectionFamily::kMirror, ReflectionRole::kDepth, 320, 180, "MIRROR_DT"};
  } else if (GuestStringEquals(base, address, "WATER_REFLECTION_COLOUR")) {
    result = {ReflectionFamily::kWater, ReflectionRole::kColor, 320, 180,
              "WATER_REFLECTION_COLOUR"};
  } else if (GuestStringEquals(base, address, "WATER_REFLECTION_DEPTH")) {
    result = {ReflectionFamily::kWater, ReflectionRole::kDepth, 320, 180, "WATER_REFLECTION_DEPTH"};
  } else if (GuestStringEquals(base, address, "REFLECTION_MAP_COLOUR")) {
    result = {ReflectionFamily::kEnvironment, ReflectionRole::kColor, 256, 256,
              "REFLECTION_MAP_COLOUR"};
  } else if (GuestStringEquals(base, address, "REFLECTION_MAP_DEPTH")) {
    result = {ReflectionFamily::kEnvironment, ReflectionRole::kDepth, 256, 256,
              "REFLECTION_MAP_DEPTH"};
  } else {
    return false;
  }
  return true;
}

std::string_view GetReflectionResolutionSelection(ReflectionFamily family) {
  const std::string* override_value = nullptr;
  switch (family) {
    case ReflectionFamily::kMirror:
      override_value = &REXCVAR_GET(gta4_mirror_reflection_resolution);
      break;
    case ReflectionFamily::kWater:
      override_value = &REXCVAR_GET(gta4_water_reflection_resolution);
      break;
    case ReflectionFamily::kEnvironment:
      override_value = &REXCVAR_GET(gta4_environment_reflection_resolution);
      break;
  }
  if (override_value && *override_value != "inherit") {
    return *override_value;
  }
  return REXCVAR_GET(gta4_reflection_resolution);
}

std::pair<uint32_t, uint32_t> GetReflectionPhysicalExtent(const ReflectionResourceName& resource) {
  const std::string_view selection = GetReflectionResolutionSelection(resource.family);
  if (selection == "original") {
    return {resource.logical_width, resource.logical_height};
  }
  if (selection == "1080p") {
    return resource.family == ReflectionFamily::kEnvironment
               ? std::pair<uint32_t, uint32_t>{1024, 1024}
               : std::pair<uint32_t, uint32_t>{1920, 1080};
  }

  // 1440p and 4k are fixed presets; legacy "full" follows the cap setting.
  uint32_t target_height = 1440;
  const std::string_view cap = REXCVAR_GET(gta4_reflection_resolution_cap);
  if (selection == "4k") {
    target_height = 2160;
  } else if (selection == "1440p") {
    target_height = 1440;
  } else if (cap == "1080p") {
    target_height = 1080;
  } else if (cap == "display") {
    auto* runtime = rex::Runtime::instance();
    auto* window = runtime ? runtime->display_window() : nullptr;
    if (window && window->GetActualPhysicalHeight()) {
      target_height = window->GetActualPhysicalHeight();
    }
  }

  if (resource.family == ReflectionFamily::kEnvironment) {
    const uint32_t square_extent = target_height <= 1080   ? 1024
                                   : target_height <= 2160 ? 2048
                                                           : 4096;
    return {square_extent, square_extent};
  }
  const uint64_t scaled_width = uint64_t(target_height) * 16 + 4;
  return {uint32_t(scaled_width / 9), target_height};
}

uint32_t GetReflectionSampleCountOverride() {
  const std::string_view selection = REXCVAR_GET(gta4_reflection_aa);
  if (selection == "off") {
    return 1;
  }
  if (selection == "2x") {
    return 2;
  }
  if (selection == "4x") {
    return 4;
  }
  return 0;
}

double GetExteriorReflectionCaptureDistance() {
  const std::string_view selection = REXCVAR_GET(gta4_reflection_capture_distance);
  if (selection == "extended") {
    return 60.0;
  }
  if (selection == "far") {
    return 80.0;
  }
  return 40.0;
}

rex::system::IGraphicsSystem* GetNativeGraphicsSystem() {
  auto* runtime = rex::Runtime::instance();
  if (!runtime) {
    return nullptr;
  }
  auto* graphics = runtime->graphics_system();
  if (!graphics || graphics->GetTitleCommandAbi(kTitleId) != kTitleCommandAbi) {
    return nullptr;
  }
  return graphics;
}

bool IsNativeMode() {
  return GetNativeGraphicsSystem() != nullptr;
}

bool ShouldLogNativeHookCall(uint64_t call_count);

template <typename Command>
bool SubmitNativeCommand(const Command& command);

void RegisterNativeVirtualResource(uint32_t resource, VirtualResourceKind kind, uint32_t wrapper,
                                   uint32_t companion, uint32_t backing_width,
                                   uint32_t backing_height, uint32_t logical_width,
                                   uint32_t logical_height, uint32_t physical_width,
                                   uint32_t physical_height,
                                   VirtualResourceScaleDomain scale_domain,
                                   uint32_t constructor_caller) {
  if (!resource) {
    return;
  }
  RegisterVirtualResourceCommand command{};
  command.resource = resource;
  command.kind = kind;
  command.wrapper = wrapper;
  command.companion = companion;
  command.guest_backing_width = backing_width;
  command.guest_backing_height = backing_height;
  command.logical_width = logical_width;
  command.logical_height = logical_height;
  command.physical_width = physical_width;
  command.physical_height = physical_height;
  command.scale_domain = scale_domain;
  command.constructor_caller = constructor_caller;
  SubmitNativeCommand(command);
}
uint64_t NextNativeHookDiagnosticCall(std::atomic<uint64_t>& counter);

bool QueryNativeDeviceCapabilities(DeviceCapabilitiesResult& result) {
  QueryDeviceCapabilitiesCommand command{};
  if (auto* graphics = GetNativeGraphicsSystem()) {
    return graphics->ExecuteTitleCommand(kTitleId, kTitleCommandAbi, &command, sizeof(command),
                                         &result, sizeof(result));
  }
  return false;
}

bool QueryNativeTemporalUpscaler(uint32_t output_width, uint32_t output_height,
                                uint64_t sequence, TemporalUpscalerResult& result) {
  const auto requested = rex::cvar::GetFlagByName("gta4_native_upscaler");
  if (requested != "fsr3" && requested != "dlss" && requested != "xess") return false;
  QueryTemporalUpscalerCommand command;
  command.provider = requested == "fsr3" ? TemporalUpscalerProvider::kFsr3
                   : requested == "xess" ? TemporalUpscalerProvider::kXess
                                         : TemporalUpscalerProvider::kDlss;
  const auto quality = rex::cvar::GetFlagByName("gta4_temporal_upscaler_quality");
  if (quality == "native") command.quality = TemporalUpscalerQuality::kNative;
  else if (quality == "quality") command.quality = TemporalUpscalerQuality::kQuality;
  else if (quality == "balanced") command.quality = TemporalUpscalerQuality::kBalanced;
  else if (quality == "performance") command.quality = TemporalUpscalerQuality::kPerformance;
  else if (quality == "ultra_performance") command.quality = TemporalUpscalerQuality::kUltraPerformance;
  else return false;
  command.output_width = output_width;
  command.output_height = output_height;
  command.sequence = sequence;
  if (auto* graphics = GetNativeGraphicsSystem()) {
    return graphics->ExecuteTitleCommand(kTitleId, kTitleCommandAbi, &command, sizeof(command),
                                         &result, sizeof(result));
  }
  return false;
}

SupersampledExtent GetNativePrimaryPhysicalExtent(uint32_t logical_width, uint32_t logical_height) {
  const uint32_t pixel_factor =
      g_native_supersampling_effective_factor.load(std::memory_order_acquire);
  if (pixel_factor == 1u) {
    return {logical_width, logical_height};
  }

  const auto physical = CalculateSupersampledExtent(logical_width, logical_height, pixel_factor);
  if (physical) {
    return *physical;
  }

  REXLOG_ERROR(
      "GTA4SSAA event=reject-resource factor={} logical={}x{} "
      "reason=physical-extent-overflow",
      pixel_factor, logical_width, logical_height);
  return {logical_width, logical_height};
}

void ApplyShadowDistanceScale(uint8_t* base) {
  // Saved configs may hold a larger value; the receiver fade only works at 1.0.
  const double configured_scale = std::min(REXCVAR_GET(gta4_shadow_distance_scale), 1.0);
  static std::mutex shadow_range_mutex;
  static bool originals_captured = false;
  static std::array<float, kNativeShadowContextCount> original_ranges{};

  std::lock_guard lock(shadow_range_mutex);
  if (!originals_captured) {
    std::array<float, kNativeShadowContextCount> candidate_ranges{};
    for (uint32_t context = 0; context < kNativeShadowContextCount; ++context) {
      const uint32_t address =
          kShadowQualityTable + context * kShadowQualityContextStride + kShadowQualityRangeOffset;
      const float range = std::bit_cast<float>(LoadU32(base, address));
      if (!std::isfinite(range) || range <= 0.0f) {
        REXLOG_WARN(
            "gta4-native-quality: shadow context is not initialized context={} "
            "address={:08X} value={}; leaving ranges unchanged",
            context, address, range);
        return;
      }
      candidate_ranges[context] = range;
    }
    original_ranges = candidate_ranges;
    originals_captured = true;
  }

  std::array<float, kNativeShadowContextCount> scaled_ranges{};
  if (!CalculateNativeShadowRanges(original_ranges, configured_scale, scaled_ranges)) {
    REXLOG_WARN(
        "gta4-native-quality: invalid shadow distance multiplier={} or scaled range; "
        "leaving both contexts unchanged",
        configured_scale);
    return;
  }
  for (uint32_t context = 0; context < kNativeShadowContextCount; ++context) {
    const uint32_t address =
        kShadowQualityTable + context * kShadowQualityContextStride + kShadowQualityRangeOffset;
    StoreF32(base, address, scaled_ranges[context]);
  }

  static std::atomic<uint64_t> override_count{0};
  const uint64_t override = NextNativeHookDiagnosticCall(override_count);
  if (ShouldLogNativeHookCall(override)) {
    REXLOG_INFO(
        "gta4-native-quality: shadow distance #{} multiplier={} context0={} -> {} "
        "context1={} -> {}",
        override, configured_scale, original_ranges.front(), scaled_ranges.front(),
        original_ranges.back(), scaled_ranges.back());
  }
}

struct NativeResolutionOverride {
  uint32_t width;
  uint32_t height;
  uint32_t display_width;
  uint32_t display_height;
  bool override_width;
  bool override_height;
  bool automatic_display;
  bool fsr1_active;

  bool active() const { return override_width || override_height; }
};

NativeResolutionOverride GetNativeResolutionOverride(uint32_t requested_width,
                                                     uint32_t requested_height) {
  int32_t configured_width = REXCVAR_GET(video_mode_width);
  int32_t configured_height = REXCVAR_GET(video_mode_height);
  bool override_width = rex::cvar::HasNonDefaultValue("video_mode_width");
  bool override_height = rex::cvar::HasNonDefaultValue("video_mode_height");
  bool automatic_display = false;

  if (!override_width && !override_height) {
    int32_t preset_width = 0;
    int32_t preset_height = 0;
    if (rex::graphics::video_mode_util::TryGetResolutionPresetFromCVar(preset_width,
                                                                       preset_height)) {
      configured_width = preset_width;
      configured_height = preset_height;
      override_width = true;
      override_height = true;
    }
  }

  // Presentation is initialized before the runtime and the guest thread. If
  // no video mode was explicitly selected, use the finalized drawable size
  // so GTA IV constructs its render graph and projection for the display's
  // physical pixel resolution and aspect ratio from the first frame.
  if (!override_width && !override_height) {
    auto* runtime = rex::Runtime::instance();
    auto* window = runtime ? runtime->display_window() : nullptr;
    const uint32_t display_width = window ? window->GetActualPhysicalWidth() : 0;
    const uint32_t display_height = window ? window->GetActualPhysicalHeight() : 0;
    if (display_width && display_height) {
      configured_width = int32_t(display_width);
      configured_height = int32_t(display_height);
      override_width = true;
      override_height = true;
      automatic_display = true;
    }
  }

  NativeResolutionOverride result{
      requested_width, requested_height, requested_width,   requested_height,
      override_width,  override_height,  automatic_display, false};
  if (override_width) {
    result.display_width = uint32_t(std::max(configured_width, 640));
  }
  if (override_height) {
    result.display_height = uint32_t(std::max(configured_height, 480));
  }
  result.width = result.display_width;
  result.height = result.display_height;

  // Resolution selects a pixel budget; aspect selects a shape within it. Auto
  // follows the drawable even with an explicit resolution preset. Limit both
  // dimensions uniformly before fitting, avoiding independent 4095px clamps.
  auto* aspect_runtime = rex::Runtime::instance();
  auto* aspect_window = aspect_runtime ? aspect_runtime->display_window() : nullptr;
  const gta4::aspect::Extent drawable{
      aspect_window ? aspect_window->GetActualPhysicalWidth() : 0,
      aspect_window ? aspect_window->GetActualPhysicalHeight() : 0};
  const auto selected = gta4::aspect::resolution::Select(
      gta4::aspect::resolution::Limit({result.display_width, result.display_height}, 0x0FFF),
      REXCVAR_GET(gta4_aspect_ratio), drawable);
  result.display_width = result.width = selected.width;
  result.display_height = result.height = selected.height;
  result.override_width |= selected.width != requested_width;
  result.override_height |= selected.height != requested_height;

  const uint32_t requested_ssaa_factor =
      GetAntiAliasingRoute(GetActiveAntiAliasingMode()).supersampling_pixel_factor;
  uint32_t effective_ssaa_factor = 1u;
  if (requested_ssaa_factor > 1u) {
    DeviceCapabilitiesResult capabilities{};
    const uint32_t maximum_dimension = QueryNativeDeviceCapabilities(capabilities)
                                           ? capabilities.max_image_dimension_2d
                                           : UINT32_MAX;
    const auto physical = CalculateSupersampledExtent(result.display_width, result.display_height,
                                                      requested_ssaa_factor, maximum_dimension);
    if (physical) {
      effective_ssaa_factor = requested_ssaa_factor;
      static std::atomic<bool> logged_ssaa_activation{false};
      if (!logged_ssaa_activation.exchange(true)) {
        REXLOG_INFO(
            "GTA4SSAA event=activate factor={} logical={}x{} physical={}x{} "
            "max-dimension={}",
            requested_ssaa_factor, result.display_width, result.display_height, physical->width,
            physical->height, maximum_dimension);
      }
    } else {
      static std::atomic<bool> logged_ssaa_rejection{false};
      if (!logged_ssaa_rejection.exchange(true)) {
        REXLOG_ERROR(
            "GTA4SSAA event=reject-runtime factor={} logical={}x{} max-dimension={} "
            "reason=physical-extent-unsupported",
            requested_ssaa_factor, result.display_width, result.display_height, maximum_dimension);
      }
    }
  }
  g_native_supersampling_effective_factor.store(effective_ssaa_factor, std::memory_order_release);

  const bool ssaa_active = requested_ssaa_factor > 1u;
  const bool fsr1_requested = REXCVAR_GET(gta4_native_upscaler) == "fsr1";
  const bool metalfx_requested=REXCVAR_GET(gta4_native_upscaler)=="metalfx";
  const bool hdr_requested = rex::cvar::Query<bool>("vulkan_hdr");
  DeviceCapabilitiesResult upscaling_capabilities{};
  const bool perceptual_before_hdr = fsr1_requested && hdr_requested &&
      QueryNativeDeviceCapabilities(upscaling_capabilities) &&
      (upscaling_capabilities.capabilities & kCapabilityPerceptualPresentationBeforeHdr);
  const auto upscaling = metalfx_requested
      ? SelectMetalFxRenderExtent(result.display_width,result.display_height,true,REXCVAR_GET(gta4_fsr1_quality),ssaa_active)
      : SelectFsr1RenderExtent(result.display_width, result.display_height,
          fsr1_requested, REXCVAR_GET(gta4_fsr1_quality), ssaa_active, hdr_requested, perceptual_before_hdr);
  result.width = upscaling.width; result.height = upscaling.height;
  result.fsr1_active = fsr1_requested&&upscaling.active();
  const auto selected_upscaler = REXCVAR_GET(gta4_native_upscaler);
  if (selected_upscaler == "fsr3" || selected_upscaler == "dlss" || selected_upscaler == "xess") {
    TemporalUpscalerResult temporal;
    const bool ready = !ssaa_active &&
        QueryNativeTemporalUpscaler(result.display_width, result.display_height, 0, temporal) &&
        temporal.status == TemporalUpscalerStatus::kReady &&
        temporal.render_width >= 640 && temporal.render_height >= 360 &&
        temporal.render_width <= result.display_width && temporal.render_height <= result.display_height;
    if (ready) {
      result.width = temporal.render_width;
      result.height = temporal.render_height;
    }
    static std::atomic<uint32_t> temporal_extent_logs{0};
    if (temporal_extent_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
      REXLOG_INFO("gta4-temporal-upscaler: requested={} quality={} ready={} status={} render={}x{} output={}x{}",
          selected_upscaler, rex::cvar::GetFlagByName("gta4_temporal_upscaler_quality"), ready,
          uint32_t(temporal.status), result.width, result.height, result.display_width, result.display_height);
      if (!ready) REXLOG_WARN("{} is unavailable for this scene/backend; rendering at native resolution", selected_upscaler);
    }
  }
  if(metalfx_requested){
    static std::atomic<uint32_t> metalfx_extent_logs{0};
    if(metalfx_extent_logs.fetch_add(1)<8)REXLOG_INFO("gta4-metalfx-upscaler: quality={} selection={} input={}x{} output={}x{}",REXCVAR_GET(gta4_fsr1_quality),uint32_t(upscaling.selection),result.width,result.height,result.display_width,result.display_height);
  }
  if (fsr1_requested) {
    static std::atomic<uint32_t> logged_upscaling{0};
    if (logged_upscaling.fetch_add(1, std::memory_order_relaxed) < 8) {
      REXLOG_INFO("gta4-native-upscaler: quality={} selection={} render={}x{} display={}x{} hdr={} perceptual-before-hdr={}",
          REXCVAR_GET(gta4_fsr1_quality), uint32_t(upscaling.selection), result.width, result.height,
          result.display_width, result.display_height, hdr_requested, perceptual_before_hdr);
      if (upscaling.selection == Fsr1Selection::kHdrInputUnsupported)
        REXLOG_WARN("gta4-native-upscaler: active backend converts to HDR before upscaling; using native resolution");
      else if (upscaling.selection == Fsr1Selection::kBelowRenderFloor)
        REXLOG_WARN("gta4-native-upscaler: FSR1 input would fall below the validated 640x360 scene floor; using native resolution");
    }
  }
  {
    std::lock_guard lock(g_native_resolution_mutex);
    g_native_resolution.render_width = result.width;
    g_native_resolution.render_height = result.height;
    g_native_resolution.display_width = result.display_width;
    g_native_resolution.display_height = result.display_height;
  }
  gta4::aspect::Publish({result.width, result.height},
                             {result.display_width, result.display_height});
  return result;
}

bool ShouldLogNativeHookCall(uint64_t call_count);

bool IsNativeDisplayResourceConstructorCaller(uint32_t return_address) {
  switch (return_address) {
    case 0x828BF2C0:
    case 0x828BF2F0:
    case 0x828BF318:
    case 0x828BF334:
    case 0x828BF354:
    case 0x828DBFE0:
    case 0x828DC2A8:
    case 0x82A504F4:
    case 0x82A5052C:
    case 0x82A50568:
      return true;
    default:
      return false;
  }
}

bool IsRageRenderTargetTextureConstructorCaller(uint32_t return_address) {
  switch (return_address) {
    // sub_828BEC78 creates the texture half of a RAGE render target through
    // one of these three D3D texture paths (2D, cube, or the default type).
    case 0x828BEFA8:
    case 0x828BEFEC:
    case 0x828BF014:
      return true;
    default:
      return false;
  }
}

bool ShouldUseNativeDisplayBacking(const PPCContext& ctx, uint32_t width, uint32_t height) {
  if (!IsNativeMode()) {
    return false;
  }
  if (IsNativeDisplayResourceConstructorCaller(ctx.lr)) {
    return width > kNativeBackingWidth || height > kNativeBackingHeight;
  }

  // The generic RAGE render-target factory also creates CPU-lockable textures
  // such as PHONE_SCREEN and PHOTO. Keep those smaller resources concretely
  // backed, and virtualize only targets exceeding the Xbox 360 render envelope.
  return IsRageRenderTargetTextureConstructorCaller(ctx.lr) &&
         (width > kOriginalRenderTargetWidth || height > kOriginalRenderTargetHeight);
}

uint32_t EncodeSurfaceResourceDimensions(uint32_t original, uint32_t width, uint32_t height) {
  return (original & kResourceNonDimensionMask) | ((width - 1) << 18) | ((height - 1) << 3);
}

uint32_t EncodeTextureResourceDimensions(uint32_t original, uint32_t width, uint32_t height) {
  return (original & kTextureNonDimensionMask) | ((width - 1) & kTextureDimensionFieldMask) |
         (((height - 1) & kTextureDimensionFieldMask) << 13);
}

void PatchNativeDisplayResourceDimensions(uint8_t* base, uint32_t resource, uint32_t width,
                                          uint32_t height, uint32_t return_address,
                                          const char* resource_kind, bool texture_layout) {
  if (!resource) {
    REXLOG_ERROR("gta4-native-resolution: {} construction failed caller={:08X} requested={}x{}",
                 resource_kind, return_address, width, height);
    return;
  }

  const uint32_t dimensions_address = resource + kResourcePackedDimensionsOffset;
  const uint32_t original_dimensions = LoadU32(base, dimensions_address);
  const uint32_t native_dimensions =
      texture_layout ? EncodeTextureResourceDimensions(original_dimensions, width, height)
                     : EncodeSurfaceResourceDimensions(original_dimensions, width, height);
  StoreU32(base, dimensions_address, native_dimensions);
  const SupersampledExtent physical = GetNativePrimaryPhysicalExtent(width, height);
  RegisterNativeVirtualResource(
      resource, texture_layout ? VirtualResourceKind::kTexture : VirtualResourceKind::kSurface, 0,
      0, std::min(width, kNativeBackingWidth), std::min(height, kNativeBackingHeight), width,
      height, physical.width, physical.height, VirtualResourceScaleDomain::kPrimaryScene,
      return_address);

  static std::atomic<uint64_t> patch_count{0};
  const uint64_t patch = NextNativeHookDiagnosticCall(patch_count);
  if (ShouldLogNativeHookCall(patch)) {
    REXLOG_INFO(
        "gta4-native-resolution: {} descriptor #{} caller={:08X} resource={:08X} "
        "requested={}x{} backing={}x{} packed={:08X}->{:08X}",
        resource_kind, patch, return_address, resource, width, height,
        std::min(width, kNativeBackingWidth), std::min(height, kNativeBackingHeight),
        original_dimensions, native_dimensions);
  }
}

bool PatchDeferredWrapperDimensions(uint8_t* base, uint32_t wrapper, uint32_t width,
                                    uint32_t height, uint32_t constructor_caller) {
  if (!wrapper || !width || !height || width > UINT16_MAX || height > UINT16_MAX) {
    return false;
  }

  StoreU16(base, wrapper + kDeferredWrapperPhysicalWidthOffset, uint16_t(width));
  StoreU16(base, wrapper + kDeferredWrapperPhysicalHeightOffset, uint16_t(height));
  StoreU16(base, wrapper + kDeferredWrapperLogicalWidthOffset, uint16_t(width));
  StoreU16(base, wrapper + kDeferredWrapperLogicalHeightOffset, uint16_t(height));

  const uint32_t surface = LoadU32(base, wrapper + kDeferredWrapperSurfaceOffset);
  if (surface) {
    const uint32_t dimensions_address = surface + kResourcePackedDimensionsOffset;
    StoreU32(base, dimensions_address,
             EncodeSurfaceResourceDimensions(LoadU32(base, dimensions_address), width, height));
  }

  const uint32_t texture = LoadU32(base, wrapper + kDeferredWrapperTextureOffset);
  if (texture) {
    const uint32_t dimensions_address = texture + kResourcePackedDimensionsOffset;
    StoreU32(base, dimensions_address,
             EncodeTextureResourceDimensions(LoadU32(base, dimensions_address), width, height));
  }

  const SupersampledExtent physical = GetNativePrimaryPhysicalExtent(width, height);

  RegisterNativeVirtualResource(surface, VirtualResourceKind::kSurface, wrapper, texture,
                                kNativeBackingWidth, kNativeBackingHeight, width, height,
                                physical.width, physical.height,
                                VirtualResourceScaleDomain::kPrimaryScene, constructor_caller);
  RegisterNativeVirtualResource(texture, VirtualResourceKind::kTexture, wrapper, surface,
                                kNativeBackingWidth, kNativeBackingHeight, width, height,
                                physical.width, physical.height,
                                VirtualResourceScaleDomain::kPrimaryScene, constructor_caller);

  return surface || texture;
}

bool PatchNativePackedDepthAlias(uint8_t* base, uint32_t alias_global,
                                 uint32_t source_wrapper, uint32_t constructor_caller) {
  // Compiled sub_828D9768 uses the alternate wrapper layout (+24/+28/+30).
  // sub_828D9608 returns the source wrapper's sampled texture at +72.
  const uint32_t wrapper = LoadU32(base, alias_global);
  if (!wrapper || !source_wrapper ||
      LoadU32(base, wrapper) != kDeferredPackedDepthAliasVtable ||
      LoadU32(base, LoadU32(base, source_wrapper) + 64) != 0x828D9608) {
    return false;
  }
  const uint32_t texture = LoadU32(base, wrapper + kDeferredPackedDepthAliasTextureOffset);
  const uint32_t source = LoadU32(base, source_wrapper + kDeferredWrapperTextureOffset);
  const uint32_t width = LoadU16(base, source_wrapper + kDeferredWrapperLogicalWidthOffset);
  const uint32_t height = LoadU16(base, source_wrapper + kDeferredWrapperLogicalHeightOffset);
  if (!texture || !source || !width || !height || width > 8192 || height > 8192) {
    return false;
  }
  StoreU16(base, wrapper + kDeferredPackedDepthAliasWidthOffset, uint16_t(width));
  StoreU16(base, wrapper + kDeferredPackedDepthAliasHeightOffset, uint16_t(height));
  StoreU32(base, texture + kResourcePackedDimensionsOffset,
           EncodeTextureResourceDimensions(
               LoadU32(base, texture + kResourcePackedDimensionsOffset), width, height));
  const auto physical = GetNativePrimaryPhysicalExtent(width, height);
  RegisterVirtualResourceCommand registration{};
  registration.resource = texture;
  registration.wrapper = wrapper;
  registration.companion = source;
  registration.guest_backing_width = kNativeBackingWidth;
  registration.guest_backing_height = kNativeBackingHeight;
  registration.logical_width = width;
  registration.logical_height = height;
  registration.physical_width = physical.width;
  registration.physical_height = physical.height;
  registration.scale_domain = VirtualResourceScaleDomain::kPrimaryScene;
  registration.constructor_caller = constructor_caller;
  registration.packed_depth_source = source;
  return SubmitNativeCommand(registration);
}

// sub_828D9768 allocates a 52-byte D3D texture header, then binds the source
// resource's word at +32 masked by 0xFFFFF000 (returns 0x828D97C4 / 0x828D9834).
// Capture that exact header without reading backing pixels or resolving guest
// virtual methods. The address is an observation, not an allocation generation.
struct NativePackedDepthAliasHeaderTrace {
  bool read = false;
  std::array<uint32_t, 13> words{};
};

NativePackedDepthAliasHeaderTrace ReadNativePackedDepthAliasHeader(uint8_t* base,
                                                                 uint32_t texture) {
  NativePackedDepthAliasHeaderTrace result;
  // Last start address that contains the complete header in the guest range.
  if (!texture || texture > 0xFFFFFFCC) {
    return result;
  }
  constexpr std::array<uint32_t, 13> offsets = {0, 4, 8, 12, 16, 20, 24,
                                               28, 32, 36, 40, 44, 48};
  for (size_t word = 0; word < offsets.size(); ++word) {
    result.words[word] = LoadU32(base, texture + offsets[word]);
  }
  result.read = true;
  return result;
}

std::string FormatNativePackedDepthAliasHeader(const NativePackedDepthAliasHeaderTrace& header) {
  std::string result = "[";
  for (size_t word = 0; word < header.words.size(); ++word) {
    result += fmt::format("{}{:08X}", word ? "," : "", header.words[word]);
  }
  result += "]";
  return result;
}

std::string FormatNativePackedDepthAliasFetch(const NativePackedDepthAliasHeaderTrace& header) {
  // The six fetch words occupy header byte offsets 28, 32, 36, 40, 44, 48.
  return fmt::format("[{:08X},{:08X},{:08X},{:08X},{:08X},{:08X}]", header.words[7],
                     header.words[8], header.words[9], header.words[10], header.words[11],
                     header.words[12]);
}

void TraceNativePackedDepthAliasSetup(uint8_t* base, uint64_t setup, const char* phase,
                                    uint32_t caller, uint32_t mode, uint32_t target_width,
                                    uint32_t target_height) {
  if (!setup || setup > kDeferredPackedDepthAliasTraceSetupLimit ||
      !IsNativeLightProvenanceTraceEnabled()) {
    return;
  }

  const uint32_t source_wrapper = LoadU32(base, kDeferredGbufferZWrapperGlobal);
  const uint32_t source_surface =
      source_wrapper ? LoadU32(base, source_wrapper + kDeferredWrapperSurfaceOffset) : 0;
  const uint32_t source_texture =
      source_wrapper ? LoadU32(base, source_wrapper + kDeferredWrapperTextureOffset) : 0;
  const auto source_header = ReadNativePackedDepthAliasHeader(base, source_texture);
  const uint32_t source_surface_word32 = source_surface ? LoadU32(base, source_surface + 32) : 0;
  const uint32_t source_physical_width =
      source_wrapper ? LoadU16(base, source_wrapper + kDeferredWrapperPhysicalWidthOffset) : 0;
  const uint32_t source_physical_height =
      source_wrapper ? LoadU16(base, source_wrapper + kDeferredWrapperPhysicalHeightOffset) : 0;
  const uint32_t source_logical_width =
      source_wrapper ? LoadU16(base, source_wrapper + kDeferredWrapperLogicalWidthOffset) : 0;
  const uint32_t source_logical_height =
      source_wrapper ? LoadU16(base, source_wrapper + kDeferredWrapperLogicalHeightOffset) : 0;

  for (uint32_t alias_global : kDeferredPackedDepthAliasGlobals) {
    const uint32_t wrapper = LoadU32(base, alias_global);
    const uint32_t vtable = wrapper ? LoadU32(base, wrapper) : 0;
    const bool layout_matches = vtable == kDeferredPackedDepthAliasVtable;
    const uint32_t texture =
        layout_matches ? LoadU32(base, wrapper + kDeferredPackedDepthAliasTextureOffset) : 0;
    const uint32_t width =
        layout_matches ? LoadU16(base, wrapper + kDeferredPackedDepthAliasWidthOffset) : 0;
    const uint32_t height =
        layout_matches ? LoadU16(base, wrapper + kDeferredPackedDepthAliasHeightOffset) : 0;
    const auto header = ReadNativePackedDepthAliasHeader(base, texture);
    // The first alias is built from GBufferZ (return 0x824F497C). The second
    // uses the factory's slot +40 with r4=0 (return 0x824F49D4); the GBufferZ
    // fields below are only a comparison for that alias, not a source claim.
    const bool source_is_gbuffer_z = alias_global == kDeferredPackedDepthAliasGlobals.front();
    REXLOG_INFO(
        "gta4-native-light-producer: point=packed-depth-alias phase={} event={} setup={} "
        "submitted-frame={} source-pc=824F4730 caller={:08X} alias-constructor-return={:08X} "
        "mode={} target={}x{} alias-global={:08X} wrapper={:08X} vtable={:08X} "
        "layout-matches={} alias-size={}x{} texture={:08X} header-read={} header-bytes=52 "
        "header={} fetch={} physical-base-field={:08X} source-is-gbuffer-z={} "
        "gbuffer-z-global={:08X} gbuffer-z-wrapper={:08X} gbuffer-z-physical={}x{} "
        "gbuffer-z-logical={}x{} gbuffer-z-surface={:08X} gbuffer-z-surface-word32={:08X} "
        "gbuffer-z-surface-physical-base-field={:08X} gbuffer-z-texture={:08X} "
        "gbuffer-z-header-read={} gbuffer-z-header={} gbuffer-z-fetch={} "
        "gbuffer-z-texture-physical-base-field={:08X}",
        phase, g_native_title_light_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1,
        setup, GetNativeLightSubmittedFrame(base), caller,
        source_is_gbuffer_z ? 0x824F497C : 0x824F49D4, mode, target_width, target_height,
        alias_global, wrapper, vtable, layout_matches, width, height, texture, header.read,
        FormatNativePackedDepthAliasHeader(header), FormatNativePackedDepthAliasFetch(header),
        header.words[8] & 0xFFFFF000, source_is_gbuffer_z, kDeferredGbufferZWrapperGlobal,
        source_wrapper, source_physical_width, source_physical_height, source_logical_width,
        source_logical_height, source_surface, source_surface_word32,
        source_surface_word32 & 0xFFFFF000, source_texture, source_header.read,
        FormatNativePackedDepthAliasHeader(source_header),
        FormatNativePackedDepthAliasFetch(source_header), source_header.words[8] & 0xFFFFF000);
  }
}

bool RegisterNativeRenderTargetWrapper(uint8_t* base, uint32_t wrapper, uint32_t width,
                                       uint32_t height, uint32_t constructor_caller) {
  if (!wrapper || !width || !height) {
    return false;
  }

  const uint32_t surface = LoadU32(base, wrapper + kDeferredWrapperSurfaceOffset);
  const uint32_t texture = LoadU32(base, wrapper + kDeferredWrapperTextureOffset);
  if (!surface && !texture) {
    return false;
  }

  // The surface factory is host-virtualized for every non-trivial render
  // target. The texture factory intentionally keeps Xbox-envelope targets
  // concretely backed because some of them are CPU-lockable (PHONE_SCREEN and
  // PHOTO are examples). Pair both objects under one wrapper lifetime while
  // retaining their independently correct guest-backing extents.
  const bool texture_uses_placeholder =
      width > kOriginalRenderTargetWidth || height > kOriginalRenderTargetHeight;
  const uint32_t surface_backing_width = std::min(width, kNativeBackingWidth);
  const uint32_t surface_backing_height = std::min(height, kNativeBackingHeight);
  const uint32_t texture_backing_width =
      texture_uses_placeholder ? std::min(width, kNativeBackingWidth) : width;
  const uint32_t texture_backing_height =
      texture_uses_placeholder ? std::min(height, kNativeBackingHeight) : height;
  RegisterNativeVirtualResource(surface, VirtualResourceKind::kSurface, wrapper, texture,
                                surface_backing_width, surface_backing_height, width, height, width,
                                height, VirtualResourceScaleDomain::kLogical, constructor_caller);
  RegisterNativeVirtualResource(texture, VirtualResourceKind::kTexture, wrapper, surface,
                                texture_backing_width, texture_backing_height, width, height, width,
                                height, VirtualResourceScaleDomain::kLogical, constructor_caller);
  return true;
}

bool IsCachedListCommandType(CommandType type) {
  switch (type) {
    case CommandType::kSetRenderState:
    case CommandType::kSetPixelShader:
    case CommandType::kSetVertexShader:
    case CommandType::kSetVertexDeclaration:
    case CommandType::kSetTexture:
    case CommandType::kSetDepthStencil:
    case CommandType::kSetRenderTarget:
    case CommandType::kSetVertexStream:
    case CommandType::kSetIndexBuffer:
    case CommandType::kDrawPrimitive:
    case CommandType::kDrawPrimitiveUp:
    case CommandType::kDrawIndexedPrimitive:
    case CommandType::kResolve:
    case CommandType::kClear:
      return true;
    case CommandType::kDeviceCreated:
    case CommandType::kDeviceDestroyed:
    case CommandType::kRegisterShader:
    case CommandType::kRegisterVertexDeclaration:
    case CommandType::kResourceUnlock:
    case CommandType::kTextureLock:
    case CommandType::kRenderPhaseMarker:
    case CommandType::kPresent:
    case CommandType::kQueryDeviceCapabilities:
    case CommandType::kRegisterReflectionTarget:
    case CommandType::kReleaseResource:
    case CommandType::kUpdateEnvironmentalData:
    case CommandType::kDepthSurfaceHandoff:
    case CommandType::kRegisterVirtualResource:
      return false;
  }
  return false;
}

#include "gta4_phone_trace.inc"
#include "gta4_tv_trace.inc"
#include "gta4_fire_escape_trace.inc"

template <typename Command>
bool CaptureNativeCommand(const Command& command) {
  if (!g_active_native_capture.active || !IsCachedListCommandType(command.header.type)) {
    return false;
  }

  CapturedNativeCommand captured{};
  captured.type = command.header.type;
  captured.selector_mask = g_active_native_capture.selector_mask;
  captured.bytes.resize(sizeof(command));
  std::memcpy(captured.bytes.data(), &command, sizeof(command));

  if constexpr (std::is_same_v<Command, DrawPrimitiveCommand> ||
                std::is_same_v<Command, DrawPrimitiveUpCommand> ||
                std::is_same_v<Command, DrawIndexedPrimitiveCommand>) {
    CaptureDrawState(g_active_native_capture.base, command.device, captured.draw_snapshot);
    if (scene::UsesSceneBackend() && captured.draw_snapshot.valid) {
      auto compiled = std::make_shared<gta4::scene_producer::CompiledPrimitive>();
      compiled->raster = gta4::scene_producer::CurrentRaster(command.device);
      auto& primitive = compiled->primitive;
      captured.compiled = std::move(compiled);
      primitive.topology = command.primitive_type;
      if constexpr (std::is_same_v<Command, DrawIndexedPrimitiveCommand>) {
        primitive.source = scene::PrimitiveInput::Source::kIndexed;
        primitive.first = command.start_index;
        primitive.count = command.index_count;
        primitive.base_vertex = command.base_vertex;
        primitive.restart = command.primitive_restart_enabled;
        primitive.restart_index = command.primitive_restart_index;
      } else {
        primitive.count = command.vertex_count;
        if constexpr (std::is_same_v<Command, DrawPrimitiveUpCommand>) {
          primitive.source = scene::PrimitiveInput::Source::kInline;
          primitive.inline_stride = command.stride;
        } else {
          primitive.first = command.start_vertex;
        }
      }
    }
  }

  if constexpr (std::is_same_v<Command, DrawIndexedPrimitiveCommand>) {
    const bool trace_gbuffer_snapshot =
        rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace) &&
        (command.index_count == 5961 || command.index_count == 1056);
    if (trace_gbuffer_snapshot) {
      captured.draw_diagnostic_valid = true;
      captured.capture_frame =
          LoadU32(g_active_native_capture.base, command.device + kSubmittedFrameOffset);
      captured.capture_device = command.device;
      captured.capture_build_object = g_active_native_capture.build_object;
      captured.capture_command_ordinal = uint32_t(g_active_native_capture.commands.size() + 1);
      const NativeShaderBindingDiagnosticState bindings =
          CaptureNativeShaderBindings(command.device);
      captured.capture_vertex_shader = bindings.vertex_shader;
      captured.capture_pixel_shader = bindings.pixel_shader;
      captured.capture_vertex_declaration =
          LoadU32(g_active_native_capture.base, command.device + kVertexDeclarationOffset);
      captured.capture_index_buffer =
          LoadU32(g_active_native_capture.base, command.device + kIndexBufferOffset);
      captured.capture_constants_hash = XXH3_64bits(captured.draw_snapshot.shader_constants.data(),
                                                    captured.draw_snapshot.shader_constants.size());
      captured.capture_transform_hash = XXH3_64bits(
          captured.draw_snapshot.shader_constants.data() + kReplayVertexTransformSnapshotOffset,
          kReplayVertexTransformConstantsSize);
      captured.capture_transform = CaptureSnapshotVertexTransform(captured.draw_snapshot);
      REXLOG_INFO(
          "gta4-native-cause: point=cached-draw-capture frame={} build={:08X} "
          "ordinal={} selector={:08X} device={:08X} caller={:08X} draw={} "
          "primitive={} base={} start={} indices={} vs-handle={:08X} "
          "ps-handle={:08X} vdecl={:08X} ib={:08X} constants={:016X} "
          "transform={:016X} known-offscreen={} "
          "c8={:08X},{:08X},{:08X},{:08X} "
          "c9={:08X},{:08X},{:08X},{:08X} "
          "c10={:08X},{:08X},{:08X},{:08X} "
          "c11={:08X},{:08X},{:08X},{:08X}",
          captured.capture_frame, captured.capture_build_object, captured.capture_command_ordinal,
          captured.selector_mask, captured.capture_device, command.caller, command.draw_id,
          command.primitive_type, command.base_vertex, command.start_index, command.index_count,
          captured.capture_vertex_shader, captured.capture_pixel_shader,
          captured.capture_vertex_declaration, captured.capture_index_buffer,
          captured.capture_constants_hash, captured.capture_transform_hash,
          IsKnownOffscreenVertexTransform(captured.capture_transform),
          captured.capture_transform[0], captured.capture_transform[1],
          captured.capture_transform[2], captured.capture_transform[3],
          captured.capture_transform[4], captured.capture_transform[5],
          captured.capture_transform[6], captured.capture_transform[7],
          captured.capture_transform[8], captured.capture_transform[9],
          captured.capture_transform[10], captured.capture_transform[11],
          captured.capture_transform[12], captured.capture_transform[13],
          captured.capture_transform[14], captured.capture_transform[15]);
    }
  }

  if constexpr (std::is_same_v<Command, DrawPrimitiveUpCommand>) {
    if (command.vertex_data && command.vertex_data_size) {
      captured.payload.resize(command.vertex_data_size);
      std::memcpy(captured.payload.data(),
                  GuestPointer(g_active_native_capture.base, command.vertex_data),
                  captured.payload.size());
    }
  }

  if (PhoneTraceConfig().enabled) {
    captured.phone_capture = std::make_shared<PhoneTraceContext>();
    auto& phone = *captured.phone_capture;
    phone.event = NextPhoneEvent();
    phone.capture_object = g_active_native_capture.build_object;
    phone.capture_ordinal = uint32_t(g_active_native_capture.commands.size());
    phone.snapshot_valid = captured.draw_snapshot.valid;
    if constexpr (requires { command.device; }) {
      phone.device = command.device;
      phone.guest_frame = command.device ? LoadU32(g_active_native_capture.base, command.device + kSubmittedFrameOffset) : 0;
      phone.applied = CapturePhoneGuestState(g_active_native_capture.base, command.device);
    }
  }
  if (g_fire_context.occurrence) captured.fire_capture = std::make_shared<FireTraceContext>(g_fire_context);
  g_active_native_capture.commands.push_back(std::move(captured));
  return true;
}

template <typename Command>
bool SubmitNativeCommand(const Command& command) {
  uint32_t help_device = 0;
  if constexpr (requires { command.device; }) help_device = command.device;
  if (CaptureNativeCommand(command)) {
    GTA4_HelpTraceNativeSubmission(uint32_t(command.header.type), help_device, true, true);
    return true;
  }
  if (auto* graphics = GetNativeGraphicsSystem()) {
    uint32_t phone_device = 0;
    if constexpr (requires { command.device; }) phone_device = command.device;
    const bool accepted = SubmitFireTracedCommand(&command, sizeof(command), phone_device);
    GTA4_HelpTraceNativeSubmission(uint32_t(command.header.type), help_device, accepted, false);
    if (!accepted && rex::diagnostics::IsEnabled(rex::diagnostics::Category::kGuestHooks)) {
      static std::atomic<uint64_t> rejection_count{0};
      const uint64_t count = NextNativeHookDiagnosticCall(rejection_count);
      if (ShouldLogNativeHookCall(count)) {
        REXLOG_WARN("gta4-native-hook: rejected command #{} type={} size={}", count,
                    uint32_t(command.header.type), sizeof(command));
      }
    }
    return accepted;
  }
  GTA4_HelpTraceNativeSubmission(uint32_t(command.header.type), help_device, false, false);
  return false;
}

bool ShouldLogNativeHookCall(uint64_t call_count);

template <size_t Count>
bool LoadFiniteGuestFloats(uint8_t* base, uint32_t address, std::array<float, Count>& values) {
  uint32_t cursor = address;
  for (float& value : values) {
    value = std::bit_cast<float>(LoadU32(base, cursor));
    if (!std::isfinite(value)) {
      values = {};
      return false;
    }
    cursor += sizeof(uint32_t);
  }
  return true;
}

const FusionTimecycle* CapturedFusionModifier(uint8_t* base, uint32_t address) {
  if (!g_fusion_cycle_capture) return nullptr;
  auto it = g_fusion_cycle_capture->temporary_modifiers.find(address);
  if (it != g_fusion_cycle_capture->temporary_modifiers.end()) return &it->second;
  // Retail modifier table: 200 records, 188 bytes each, name hash at offset zero.
  if (address >= 0x82D2BD18 && address < 0x82D34FF8 &&
      (address - 0x82D2BD18) % 188 == 0)
    return FindFusionModifier(LoadU32(base, address));
  return nullptr;
}

EnvironmentalDataV2 CaptureEnvironmentalData(uint8_t* base, uint32_t postfx) {
  static std::atomic<uint64_t> source_sequence{0};
  EnvironmentalDataV2 data{};
  data.byte_size = sizeof(data);
  data.source_sequence = source_sequence.fetch_add(1, std::memory_order_relaxed) + 1;

  const uint32_t render_index = LoadU32(base, kPostFxTimecycleIndexGlobal);
  if (render_index < g_fusion_cycles.size()) {
    std::lock_guard lock(g_fusion_cycle_mutex);
    const auto& cycle = g_fusion_cycles[render_index];
    data.fog_far_clip = std::bit_cast<float>(LoadU32(base,
        kCloudDoubleBufferBase + render_index * kCloudDoubleBufferStride + 68));
    if (std::isfinite(data.fog_far_clip) && data.fog_far_clip > 0)
      data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kFogFarClip);
    if (cycle.valid) {
      data.fog_density = cycle.values.values[0];
      data.fog_height_falloff = cycle.values.values[1];
      data.fog_altitude_tweak = cycle.values.values[2];
      data.fog_power = cycle.values.values[3];
      data.sun_shafts_intensity = cycle.values.values[4];
      data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kFogDensity) |
          EnvironmentalFieldBit(EnvironmentalField::kFogHeightFalloff) |
          EnvironmentalFieldBit(EnvironmentalField::kFogAltitudeTweak) |
          EnvironmentalFieldBit(EnvironmentalField::kFogPower) |
          EnvironmentalFieldBit(EnvironmentalField::kSunShaftIntensity);
    }
  }
  if (g_captured_sun_payload.sky_valid) {
    data.azimuth_color_height = g_captured_sun_payload.azimuth_color_height;
    data.azimuth_east_strength = g_captured_sun_payload.azimuth_east_strength;
    data.sky_color_exposure = g_captured_sun_payload.sky_color_exposure;
    data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kAzimuthColorHeight) |
        EnvironmentalFieldBit(EnvironmentalField::kAzimuthEastStrength) |
        EnvironmentalFieldBit(EnvironmentalField::kSkyColorExposure);
  }

  if (g_captured_sun_payload.direction_valid) {
    data.sun_direction = g_captured_sun_payload.direction;
    data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kSunDirection);
  }
  if (g_captured_sun_payload.color_valid) {
    data.sun_color = g_captured_sun_payload.color;
    data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kSunColor);
  }

  data.time_step_seconds = std::bit_cast<float>(LoadU32(base, kGuestTimeStepGlobal));
  if (std::isfinite(data.time_step_seconds) && data.time_step_seconds >= 0.0f) {
    data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kTimeStepSeconds);
  } else {
    data.time_step_seconds = 0.0f;
  }

  // sub_822CFC00 uploads postfx[timecycle_index].field_168 through the
  // PPPDirectionalMotionBlurLength handle stored at postfx+0x2D8. Preserve the
  // uploaded scalar independently from the currently unavailable user scale.
  const uint32_t timecycle_index = LoadU32(base, kPostFxTimecycleIndexGlobal);
  if (postfx && timecycle_index <= kMaximumEnvironmentalContextIndex) {
    const uint32_t record = postfx + timecycle_index * kPostFxTimecycleStride;
    data.directional_motion_blur_length =
        std::bit_cast<float>(LoadU32(base, record + kPostFxDirectionalMotionBlurLengthOffset));
    if (std::isfinite(data.directional_motion_blur_length)) {
      data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kDirectionalMotionBlurLength);
    } else {
      data.directional_motion_blur_length = 0.0f;
    }
  }

  // sub_828BD648 publishes the active grcViewport through this guest global.
  // FusionFix's validated grcViewport layout names these raw float[4][4]
  // regions and the camera row consumed for altitude-dependent effects.
  const uint32_t viewport = LoadU32(base, kCurrentViewportGlobal);
  if (viewport) {
    if (LoadFiniteGuestFloats(base, viewport + kViewportViewOffset, data.view_matrix)) {
      data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kViewMatrix);
    }
    if (LoadFiniteGuestFloats(base, viewport + kViewportViewInverseOffset,
                              data.view_inverse_matrix)) {
      data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kViewInverseMatrix);
    }
    if (LoadFiniteGuestFloats(base, viewport + kViewportProjectionOffset, data.projection_matrix)) {
      data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kProjectionMatrix);
    }
    if (LoadFiniteGuestFloats(base, viewport + kViewportViewProjectionOffset,
                              data.view_projection_matrix)) {
      data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kViewProjectionMatrix);
      if (InvertEnvironmentalMatrix(data.view_projection_matrix, data.inverse_view_projection_matrix))
        data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kInverseViewProjectionMatrix);
    }
    if (LoadFiniteGuestFloats(base, viewport + kViewportCameraPositionOffset,
                              data.camera_position)) {
      data.camera_altitude = data.camera_position[2];
      data.valid_fields |= EnvironmentalFieldBit(EnvironmentalField::kCameraPosition) |
                           EnvironmentalFieldBit(EnvironmentalField::kCameraAltitude);
    }
  }

  return data;
}

void SubmitEnvironmentalData(uint8_t* base, uint32_t device, uint32_t postfx) {
  if (!device) {
    return;
  }
  UpdateEnvironmentalDataCommand command{};
  command.device = device;
  command.data = CaptureEnvironmentalData(base, postfx);
  if (!SubmitNativeCommand(command)) {
    static std::atomic<uint64_t> rejection_count{0};
    const uint64_t count = NextNativeHookDiagnosticCall(rejection_count);
    if (ShouldLogNativeHookCall(count)) {
      REXLOG_WARN("gta4-native-environment: rejected snapshot #{} sequence={} valid={:016X}", count,
                  command.data.source_sequence, command.data.valid_fields);
    }
  }
}

#include "gta4_scene_hooks.inc"
#include "gta4_scene_level1.inc"
#include "gta4_scene_models.inc"
#include "gta4_scene_materials.inc"
#include "gta4_scene_material_bindings.inc"
#include "gta4_scene_geometry.inc"
#include "gta4_temporal_hooks.inc"

bool ShouldLogNativeHookCall(uint64_t call_count) {
  return call_count != 0 && rex::diagnostics::IsEnabled(rex::diagnostics::Category::kGuestHooks) &&
         (call_count <= 32 || !(call_count % 4096));
}

uint64_t NextNativeHookDiagnosticCall(std::atomic<uint64_t>& counter) {
  if (!rex::diagnostics::IsEnabled(rex::diagnostics::Category::kGuestHooks)) {
    return 0;
  }
  return counter.fetch_add(1, std::memory_order_relaxed) + 1;
}

void SubmitRenderPhaseMarker(uint32_t device, RenderPhase phase, RenderPhaseEvent event,
                             uint32_t object, uint32_t caller, uint32_t half_scene_texture = 0) {
  if (!device) {
    return;
  }
  RenderPhaseMarkerCommand marker{};
  marker.device = device;
  marker.phase = phase;
  marker.event = event;
  marker.object = object;
  marker.caller = caller;
  marker.half_scene_texture = half_scene_texture;
  SubmitNativeCommand(marker);
}

class ScopedRenderPhaseMarker {
 public:
  ScopedRenderPhaseMarker(uint32_t device, RenderPhase phase, uint32_t object, uint32_t caller,
                          uint32_t half_scene_texture = 0)
      : device_(device), phase_(phase), object_(object), caller_(caller) {
    SubmitRenderPhaseMarker(device_, phase_, RenderPhaseEvent::kBegin, object_, caller_, half_scene_texture);
  }

  ~ScopedRenderPhaseMarker() {
    SubmitRenderPhaseMarker(device_, phase_, RenderPhaseEvent::kEnd, object_, caller_);
  }

  ScopedRenderPhaseMarker(const ScopedRenderPhaseMarker&) = delete;
  ScopedRenderPhaseMarker& operator=(const ScopedRenderPhaseMarker&) = delete;

 private:
  uint32_t device_;
  RenderPhase phase_;
  uint32_t object_;
  uint32_t caller_;
};

template <typename Command, typename Result>
bool ExecuteNativeCommand(const Command& command, Result& result) {
  if (auto* graphics = GetNativeGraphicsSystem()) {
    if constexpr (std::is_same_v<Command, TextureLockCommand>) {
      if (TvDetailActive()) {
        auto* base = g_tv_detail_base.load(std::memory_order_relaxed);
        const auto context = NewTvTraceContext(base ? LoadU32(base, kDeferredDeviceGlobal) : 0);
        const auto bytes = PackTvTraceEnvelope(&command,sizeof(command),kTitleCommandAbi,context);
        TvTraceLog("sync-lock",fmt::format("run={} event={} texture={:08X}",context.run,context.event,command.texture));
        return graphics->ExecuteTitleCommand(kTitleId,kTvTraceEnvelopeAbi,bytes.data(),bytes.size(),&result,sizeof(result));
      }
      if (PhoneCaptureActive()) {
        uint8_t* base = g_phone_guest_base.load(std::memory_order_relaxed);
        const auto context = NewPhoneContext(base ? LoadU32(base, kDeferredDeviceGlobal) : 0);
        PhoneTraceLog("guest-sync-submit", fmt::format(
            "run={} event={} texture={:08X} frame={}", context.run, context.event,
            command.texture, context.guest_frame));
        const auto envelope = PackPhoneTraceEnvelope(&command, sizeof(command), kTitleCommandAbi, context);
        const bool accepted = graphics->ExecuteTitleCommand(kTitleId, kPhoneTraceEnvelopeAbi,
            envelope.data(), envelope.size(), &result, sizeof(result));
        PhoneTraceLog("guest-sync-result", fmt::format(
            "run={} event={} accepted={}", context.run, context.event, accepted));
        return accepted;
      }
    }
    return graphics->ExecuteTitleCommand(kTitleId, kTitleCommandAbi, &command, sizeof(command),
                                         &result, sizeof(result));
  }
  return false;
}

void DumpXenosShaderContainer(uint8_t* base, uint32_t shader_container, uint32_t total_size,
                              uint64_t hash, ShaderStage stage,
                              const std::filesystem::path& dump_root) {
  static std::mutex dump_mutex;
  std::lock_guard lock(dump_mutex);

  const std::filesystem::path target_directory = dump_root / "gta4_containers";
  std::error_code error;
  std::filesystem::create_directories(target_directory, error);
  if (error) {
    REXLOG_ERROR("GTA IV shader dump: failed to create '{}': {}", target_directory.string(),
                 error.message());
    return;
  }

  const char* stage_extension = stage == ShaderStage::kVertex ? "vert" : "frag";
  const std::filesystem::path output_path =
      target_directory / fmt::format("gta4_{:016X}.container.{}", hash, stage_extension);
  if (std::filesystem::exists(output_path, error) && !error) {
    return;
  }

  std::filesystem::path temporary_path = output_path;
  temporary_path += ".tmp";
  FILE* output = std::fopen(temporary_path.string().c_str(), "wb");
  if (!output) {
    REXLOG_ERROR("GTA IV shader dump: failed to open '{}'", temporary_path.string());
    return;
  }

  const size_t bytes_written =
      std::fwrite(GuestPointer(base, shader_container), 1, total_size, output);
  const bool close_succeeded = std::fclose(output) == 0;
  if (bytes_written != total_size || !close_succeeded) {
    std::filesystem::remove(temporary_path, error);
    REXLOG_ERROR("GTA IV shader dump: incomplete write for {:016X}", hash);
    return;
  }

  std::filesystem::rename(temporary_path, output_path, error);
  if (error) {
    std::filesystem::remove(temporary_path, error);
    REXLOG_ERROR("GTA IV shader dump: failed to publish '{}'", output_path.string());
  }
}

uint32_t UpdateResourceLockCount(uint8_t* base, uint32_t resource, int32_t delta) {
  auto* raw_value = reinterpret_cast<uint32_t*>(GuestPointer(base, resource));
  uint32_t expected_raw = __atomic_load_n(raw_value, __ATOMIC_SEQ_CST);
  while (true) {
    const uint32_t previous = __builtin_bswap32(expected_raw);
    const uint32_t updated = previous + uint32_t(delta);
    const uint32_t desired_raw = __builtin_bswap32(updated);
    if (__atomic_compare_exchange_n(raw_value, &expected_raw, desired_raw, false, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST)) {
      return previous;
    }
  }
}

struct NativeResourceLockState {
  uint32_t nesting = 0;
  uint32_t flags = 0;
  uint32_t minimum_offset = UINT32_MAX;
  uint32_t maximum_end = 0;
  uint32_t lock_caller = 0;
  bool guest_write = false;
};

std::mutex g_native_resource_lock_mutex;
std::unordered_map<uint32_t, NativeResourceLockState> g_native_resource_locks;

void UpdateGuestDirtyRange(uint8_t* base, uint32_t resource, uint32_t secondary_selector,
                           uint32_t primary_base, uint32_t secondary_base, uint32_t pointer,
                           uint32_t size, uint32_t flags) {
  // The retail lock routine uses bit zero as the no-dirty-update contract.
  // The DMA/cache-maintenance branches around this range bookkeeping target
  // the Xbox GPU and intentionally remain stubbed in the native renderer.
  if (flags & 1u) {
    return;
  }

  const bool secondary_range = secondary_selector && secondary_base;
  const uint32_t range_base = secondary_range ? secondary_base : primary_base;
  const uint32_t range_field = resource + (secondary_range ? 24u : 20u);
  const uint32_t offset = pointer - range_base;
  const uint32_t end = offset + size;
  const uint32_t first_block = offset >> 7;
  const uint32_t end_block = (end + 127u) >> 7;
  const uint32_t previous = LoadU32(base, range_field);
  const uint32_t previous_first = previous >> 16;
  const uint32_t previous_end = previous & 0xFFFFu;
  StoreU32(base, range_field,
           (std::min(first_block, previous_first) << 16) | std::max(end_block, previous_end));
}

void RecordNativeResourceLock(uint32_t resource, uint32_t base_pointer, uint32_t pointer,
                              uint32_t size, uint32_t flags, uint32_t caller) {
  std::lock_guard lock(g_native_resource_lock_mutex);
  NativeResourceLockState& state = g_native_resource_locks[resource];
  ++state.nesting;
  state.flags |= flags;
  if (!state.lock_caller) {
    state.lock_caller = caller;
  }
  if (!(flags & 1u)) {
    const uint32_t offset = pointer - base_pointer;
    state.minimum_offset = std::min(state.minimum_offset, offset);
    state.maximum_end = std::max(state.maximum_end, offset + size);
    state.guest_write = true;
  }
}

NativeResourceLockState ConsumeNativeResourceLock(uint32_t resource, bool outermost) {
  std::lock_guard lock(g_native_resource_lock_mutex);
  const auto existing = g_native_resource_locks.find(resource);
  if (existing == g_native_resource_locks.end()) {
    NativeResourceLockState conservative;
    conservative.guest_write = true;
    return conservative;
  }

  if (existing->second.nesting) {
    --existing->second.nesting;
  }
  NativeResourceLockState state = existing->second;
  if (outermost || !existing->second.nesting) {
    g_native_resource_locks.erase(existing);
  }
  return state;
}

void RegisterNativeShader(PPCContext& ctx, uint8_t* base, GuestFunction implementation,
                          ShaderStage stage) {
  const bool native_mode = IsNativeMode();
  const std::string dump_path =
      native_mode ? std::string() : rex::cvar::Query<std::string>("dump_shaders");
  if (!native_mode && dump_path.empty()) {
    implementation(ctx, base);
    return;
  }

  const uint32_t shader_container = ctx.r3.u32;
  const uint32_t virtual_size = shader_container ? LoadU32(base, shader_container + 4) : 0;
  const uint32_t physical_size = shader_container ? LoadU32(base, shader_container + 8) : 0;
  const bool size_valid = virtual_size <= UINT32_MAX - physical_size;
  const uint32_t total_size = size_valid ? virtual_size + physical_size : 0;
  const uint64_t hash =
      total_size ? XXH3_64bits(GuestPointer(base, shader_container), total_size) : 0;

  implementation(ctx, base);

  if (ctx.r3.u32 && hash) {
    if (native_mode) {
      RegisterShaderCommand command;
      command.shader = ctx.r3.u32;
      command.stage = stage;
      command.hash = hash;
      SubmitNativeCommand(command);
    } else {
      DumpXenosShaderContainer(base, shader_container, total_size, hash, stage, dump_path);
    }
  }
}

bool SubmitNativeVertexDeclaration(uint8_t* base, uint32_t device, uint32_t declaration) {
  // The GTA IV default-state table binds 0xFFFF before any declaration object
  // exists. The generated setter stores this value but never dereferences it.
  if (declaration <= UINT16_MAX || declaration == UINT32_MAX ||
      LoadU32(base, declaration) != kVertexDeclarationMagic) {
    return false;
  }

  const uint32_t element_count = LoadU32(base, declaration + kVertexDeclarationElementCountOffset);
  const uint32_t maximum_stream =
      LoadU32(base, declaration + kVertexDeclarationMaximumStreamOffset);
  if (!element_count || element_count > kMaximumVertexElementCount ||
      maximum_stream >= kVertexStreamCount) {
    return false;
  }

  RegisterVertexDeclarationCommand command{};
  command.device = device;
  command.declaration = declaration;
  command.element_count = element_count;
  command.maximum_stream = maximum_stream;
  const uint32_t elements = declaration + kVertexDeclarationElementsOffset;
  for (uint32_t index = 0; index < element_count; ++index) {
    const uint32_t element = elements + index * sizeof(VertexElement);
    VertexElement& output = command.elements[index];
    output.stream =
        __builtin_bswap16(*reinterpret_cast<volatile uint16_t*>(GuestPointer(base, element)));
    output.offset =
        __builtin_bswap16(*reinterpret_cast<volatile uint16_t*>(GuestPointer(base, element + 2)));
    output.type = LoadU32(base, element + 4);
    output.method = LoadU8(base, element + 8);
    output.usage = LoadU8(base, element + 9);
    output.usage_index = LoadU8(base, element + 10);
    output.padding = 0;
  }

  bool log_declaration = false;
  {
    std::lock_guard lock(g_vertex_declaration_diagnostic_mutex);
    if (g_logged_vertex_declarations.size() < kVertexDeclarationDiagnosticLimit) {
      log_declaration = g_logged_vertex_declarations.emplace(declaration, true).second;
    }
  }
  if (log_declaration) {
    std::string elements_summary;
    for (uint32_t index = 0; index < element_count; ++index) {
      const VertexElement& element = command.elements[index];
      elements_summary += fmt::format(
          "{}s{}+{} type={:08X} method={} usage={}/{}", index ? ", " : "", element.stream,
          element.offset, element.type, element.method, element.usage, element.usage_index);
    }
    REXLOG_INFO("gta4-native-vertex-declaration: handle={:08X} elements={} maximum-stream={} [{}]",
                declaration, element_count, maximum_stream, elements_summary);
  }
  SubmitNativeCommand(command);
  return true;
}

PPCContext InvokeGuest(PPCContext& parent, uint8_t* base, GuestFunction function, uint64_t r3 = 0,
                       uint64_t r4 = 0, uint64_t r5 = 0, uint64_t r6 = 0, uint64_t r7 = 0) {
  PPCContext nested = parent;
  nested.r3.u64 = r3;
  nested.r4.u64 = r4;
  nested.r5.u64 = r5;
  nested.r6.u64 = r6;
  nested.r7.u64 = r7;
  function(nested, base);
  return nested;
}

void FreeAlignedGuestAllocation(PPCContext& ctx, uint8_t* base, uint32_t address) {
  if (!address) {
    return;
  }
  const uint32_t allocation = LoadU32(base, address - 4);
  if (allocation) {
    InvokeGuest(ctx, base, sub_821B3700, allocation, kAlignedAllocationFreeFlags);
  }
}

bool CachedSelectorMatches(uint32_t command_mask, uint32_t replay_mask) {
  return !command_mask || !replay_mask || (command_mask & replay_mask) != 0;
}

bool IsDrawCommandType(CommandType type) {
  return type == CommandType::kDrawPrimitive || type == CommandType::kDrawPrimitiveUp ||
         type == CommandType::kDrawIndexedPrimitive;
}

void PatchCommandDevice(std::vector<uint8_t>& bytes, uint32_t device) {
  if (bytes.size() < sizeof(CommandHeader) + sizeof(device)) {
    return;
  }
  std::memcpy(bytes.data() + sizeof(CommandHeader), &device, sizeof(device));
}

void PatchCachedDrawExecutionState(std::vector<uint8_t>& bytes, CommandType type,
                                   const LightingContext& lighting) {
  const auto patch = [&bytes, &lighting]<typename DrawCommand>() {
    if (bytes.size() != sizeof(DrawCommand)) {
      return;
    }
    DrawCommand draw{};
    std::memcpy(&draw, bytes.data(), sizeof(draw));
    ApplyDrawLightingContext(draw, lighting);
    draw.dirty_state.words.fill(UINT64_MAX);
    std::memcpy(bytes.data(), &draw, sizeof(draw));
  };
  switch (type) {
    case CommandType::kDrawPrimitive:
      patch.template operator()<DrawPrimitiveCommand>();
      break;
    case CommandType::kDrawPrimitiveUp:
      patch.template operator()<DrawPrimitiveUpCommand>();
      break;
    case CommandType::kDrawIndexedPrimitive:
      patch.template operator()<DrawIndexedPrimitiveCommand>();
      break;
    default:
      break;
  }
}

bool SubmitCapturedNativeCommand(PPCContext& ctx, uint8_t* base, uint32_t device,
                                 uint32_t command_list, uint32_t replay_mask,
                                 uint32_t replay_command_ordinal,
                                 const CapturedNativeCommand& captured) {
  scene_host::Scope scene_scope(scene_host::Scope::Kind::kReplay, ctx, base);
  if (rex::graphics::gta4_native::scene::UsesSceneBackend()) {
    auto& scene = rex::graphics::gta4_native::scene::current;
    scene.command_list = command_list; scene.replay_ordinal = replay_command_ordinal;
  }
  const gta4::scene_producer::ReplayGeometryScope replay_geometry(device, captured.draw_snapshot);
  auto* graphics = GetNativeGraphicsSystem();
  if (!graphics || captured.bytes.empty()) {
    return false;
  }

  // Selector and flattening are resolved by the list iterator. Execute its
  // native primitive at this light/view occurrence. Inline bytes already
  // belong to the list, so no temporary guest allocation is necessary.
  if (captured.compiled && scene::UsesSceneBackend() && !PhoneCaptureActive() &&
      !TvDetailActive() && !g_fire_context.occurrence && !captured.fire_capture &&
      !captured.draw_diagnostic_valid) {
    auto primitive = captured.compiled->primitive;
    if (primitive.source == scene::PrimitiveInput::Source::kInline)
      primitive.inline_vertices = captured.payload;
    const auto vertex = std::span(captured.draw_snapshot.shader_constants).first(0x1000);
    temporal_host::Draw(base, device, vertex);
    const bool accepted = gta4::scene_producer::DrawCompiled(base, device, *captured.compiled,
                                                            primitive, GetNativeLightingContext());
    MarkReplayConstantChanges(GuestPointer(base, device), captured.draw_snapshot);
    return accepted;
  }
  std::vector<uint8_t> bytes = captured.bytes;
  PatchCommandDevice(bytes, device);
  // Selector-filtered cached lists do not preserve a trustworthy predecessor
  // dirty-mask chain. The scoped replay snapshot is authoritative, so force a
  // conservative semantic refresh for every replayed draw. The local-light ID
  // must also be applied at replay time because command lists are built before
  // a particular light instance selects them.
  PatchCachedDrawExecutionState(bytes, captured.type, GetNativeLightingContext());

  // A cached command may execute many times. Give each execution unique
  // provenance at submission rather than reusing the ID and LR from the list
  // build, otherwise transition events from distinct frames collide.
  DrawIndexedPrimitiveCommand indexed_draw{};
  if (captured.type == CommandType::kDrawIndexedPrimitive) {
    if (bytes.size() != sizeof(DrawIndexedPrimitiveCommand)) {
      return false;
    }
    DrawIndexedPrimitiveCommand draw;
    std::memcpy(&draw, bytes.data(), sizeof(draw));
    draw.caller = static_cast<uint32_t>(ctx.lr);
    draw.origin_flags = kDrawCommandOriginCachedReplay;
    draw.command_list = command_list;
    draw.draw_id = g_indexed_draw_invocation_id.fetch_add(1, std::memory_order_relaxed) + 1;
    indexed_draw = draw;
    std::memcpy(bytes.data(), &draw, sizeof(draw));
  }

  uint32_t replay_vertex_data = 0;
  if (captured.type == CommandType::kDrawPrimitiveUp) {
    if (bytes.size() != sizeof(DrawPrimitiveUpCommand)) {
      return false;
    }
    DrawPrimitiveUpCommand draw;
    std::memcpy(&draw, bytes.data(), sizeof(draw));
    if (!captured.payload.empty()) {
      replay_vertex_data =
          InvokeGuest(ctx, base, D3D_MemAllocAligned, captured.payload.size(), 16).r3.u32;
      if (!replay_vertex_data) {
        return false;
      }
      std::memcpy(GuestPointer(base, replay_vertex_data), captured.payload.data(),
                  captured.payload.size());
      draw.vertex_data = replay_vertex_data;
      draw.vertex_data_size = uint32_t(captured.payload.size());
      std::memcpy(bytes.data(), &draw, sizeof(draw));
    }
  }

  const bool trace_gbuffer_replay =
      captured.draw_diagnostic_valid &&
      rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace);
  const uint32_t replay_frame =
      trace_gbuffer_replay ? LoadU32(base, device + kSubmittedFrameOffset) : 0;
  auto log_replay_state = [&](std::string_view point, const std::array<uint32_t, 16>& transform,
                              uint64_t constants_hash, uint64_t transform_hash, bool accepted) {
    if (!trace_gbuffer_replay) {
      return;
    }
    REXLOG_INFO(
        "gta4-native-cause: point={} frame={} capture-frame={} "
        "build={:08X} command-list={:08X} capture-ordinal={} "
        "replay-ordinal={} selector={:08X} replay-mask={:08X} "
        "capture-device={:08X} replay-device={:08X} caller={:08X} "
        "draw={} indices={} accepted={} capture-constants={:016X} "
        "capture-transform={:016X} constants={:016X} "
        "transform={:016X} capture-known-offscreen={} "
        "known-offscreen={} vs-handle={:08X} ps-handle={:08X} "
        "capture-vdecl={:08X} live-vdecl={:08X} capture-ib={:08X} "
        "live-ib={:08X} c8={:08X},{:08X},{:08X},{:08X} "
        "c9={:08X},{:08X},{:08X},{:08X} "
        "c10={:08X},{:08X},{:08X},{:08X} "
        "c11={:08X},{:08X},{:08X},{:08X}",
        point, replay_frame, captured.capture_frame, captured.capture_build_object, command_list,
        captured.capture_command_ordinal, replay_command_ordinal, captured.selector_mask,
        replay_mask, captured.capture_device, device, indexed_draw.caller, indexed_draw.draw_id,
        indexed_draw.index_count, accepted, captured.capture_constants_hash,
        captured.capture_transform_hash, constants_hash, transform_hash,
        IsKnownOffscreenVertexTransform(captured.capture_transform),
        IsKnownOffscreenVertexTransform(transform), captured.capture_vertex_shader,
        captured.capture_pixel_shader, captured.capture_vertex_declaration,
        LoadU32(base, device + kVertexDeclarationOffset), captured.capture_index_buffer,
        LoadU32(base, device + kIndexBufferOffset), transform[0], transform[1], transform[2],
        transform[3], transform[4], transform[5], transform[6], transform[7], transform[8],
        transform[9], transform[10], transform[11], transform[12], transform[13], transform[14],
        transform[15]);
  };
  auto capture_live_hashes = [&]() {
    return std::pair<uint64_t, uint64_t>{
        XXH3_64bits(GuestPointer(base, device + kReplayShaderConstantsOffset),
                    kReplayShaderConstantsSize),
        XXH3_64bits(GuestPointer(base, device + kReplayVertexTransformConstantsOffset),
                    kReplayVertexTransformConstantsSize)};
  };

  if (trace_gbuffer_replay) {
    const auto [constants_hash, transform_hash] = capture_live_hashes();
    log_replay_state("cached-draw-replay-before", CaptureLiveVertexTransform(base, device),
                     constants_hash, transform_hash, false);
  }

  const bool trace_phone_replay = PhoneCaptureActive();
  PhoneTraceContext phone_replay{};
  if (trace_phone_replay) {
    phone_replay = NewPhoneContext(device);
    phone_replay.replay = 1;
    phone_replay.command_list = command_list;
    phone_replay.caller = uint32_t(ctx.lr);
    phone_replay.live = phone_replay.applied;
    phone_replay.snapshot_valid = captured.draw_snapshot.valid;
    if (captured.phone_capture) {
      phone_replay.captured_event = captured.phone_capture->event;
      phone_replay.capture_object = captured.phone_capture->capture_object;
      phone_replay.capture_ordinal = captured.phone_capture->capture_ordinal;
      PhoneTraceLog("cache-captured", fmt::format("run={} event={} captured={} build={:08X} ordinal={} frame={} snapshot={} {}",
          phone_replay.run, phone_replay.event, phone_replay.captured_event, phone_replay.capture_object,
          phone_replay.capture_ordinal, captured.phone_capture->guest_frame, phone_replay.snapshot_valid,
          PhoneGuestStateText(captured.phone_capture->applied)));
    }
    PhoneTraceLog("replay-live", fmt::format("run={} event={} list={:08X} ordinal={} mask={:08X} {}",
        phone_replay.run, phone_replay.event, command_list, replay_command_ordinal, replay_mask,
        PhoneGuestStateText(phone_replay.live)));
  }
  bool accepted = false;
  const bool trace_fire_replay = FireTraceConfig().enabled &&
      (g_fire_context.occurrence || captured.fire_capture);
  const auto fire_live = trace_fire_replay ? CaptureFireReplayState(base, device) : FireReplayState{};
  {
    ScopedReplayDrawState replay_state(GuestPointer(base, device), captured.draw_snapshot);
    const auto fire_applied = trace_fire_replay ? CaptureFireReplayState(base, device) : FireReplayState{};
    if (trace_gbuffer_replay) {
      const auto [constants_hash, transform_hash] = capture_live_hashes();
      log_replay_state("cached-draw-replay-applied", CaptureLiveVertexTransform(base, device),
                       constants_hash, transform_hash, false);
    }
    if(IsDrawCommandType(captured.type))temporal_host::Draw(base,device);
    accepted = (g_fire_context.occurrence || captured.fire_capture)
        ? SubmitFireTracedCommand(bytes.data(), bytes.size(), device, captured.fire_capture.get(), command_list, replay_command_ordinal, &fire_live, &fire_applied)
        : TvDetailActive() ? SubmitTvTracedCommand(bytes.data(), bytes.size(), device)
        : SubmitPhoneTracedCommand(bytes.data(), bytes.size(), device,
                                   trace_phone_replay ? &phone_replay : nullptr);
  }
  if (trace_gbuffer_replay) {
    const auto [constants_hash, transform_hash] = capture_live_hashes();
    log_replay_state("cached-draw-replay-restored", CaptureLiveVertexTransform(base, device),
                     constants_hash, transform_hash, accepted);
  }
  if (trace_phone_replay) {
    const auto restored = CapturePhoneGuestState(base, device);
    PhoneTraceLog("replay-restored", fmt::format("run={} event={} matches-live={} {}",
        phone_replay.run, phone_replay.event, restored == phone_replay.live, PhoneGuestStateText(restored)));
  }
  FreeAlignedGuestAllocation(ctx, base, replay_vertex_data);
  return accepted;
}

std::shared_ptr<const CachedNativeCommandList> FindCachedNativeCommandList(uint32_t command_list) {
  std::lock_guard lock(g_cached_native_command_lists_mutex);
  const auto found = g_cached_native_command_lists.find(command_list);
  return found != g_cached_native_command_lists.end() ? found->second : nullptr;
}

void PublishCachedNativeCommandList(uint32_t command_list,
                                    std::vector<CapturedNativeCommand> commands) {
  if (!command_list) {
    return;
  }
  auto cached = std::make_shared<CachedNativeCommandList>();
  cached->commands = std::move(commands);
  std::lock_guard lock(g_cached_native_command_lists_mutex);
  g_cached_native_command_lists[command_list] = std::move(cached);
}

void EraseCachedNativeCommandList(uint32_t command_list) {
  if (!command_list) {
    return;
  }
  std::lock_guard lock(g_cached_native_command_lists_mutex);
  g_cached_native_command_lists.erase(command_list);
}

bool ReplayCachedNativeCommandList(PPCContext& ctx, uint8_t* base, uint32_t device,
                                   uint32_t command_list, uint32_t replay_mask,
                                   uint64_t& selected_count, uint64_t& submitted_count) {
  const auto cached = FindCachedNativeCommandList(command_list);
  if (!cached) {
    return false;
  }

  selected_count = 0;
  submitted_count = 0;
  if (g_active_native_capture.active) {
    for (const auto& command : cached->commands) {
      if (!CachedSelectorMatches(command.selector_mask, replay_mask)) {
        continue;
      }
      CapturedNativeCommand flattened = command;
      flattened.selector_mask = g_active_native_capture.selector_mask;
      g_active_native_capture.commands.push_back(std::move(flattened));
      ++selected_count;
      ++submitted_count;
    }
    return true;
  }

  for (size_t command_index = 0; command_index < cached->commands.size(); ++command_index) {
    const auto& command = cached->commands[command_index];
    if (!CachedSelectorMatches(command.selector_mask, replay_mask)) {
      continue;
    }
    ++selected_count;
    if (command.type == CommandType::kResolve && command.bytes.size() == sizeof(ResolveCommand)) {
      ResolveCommand resolve{};
      std::memcpy(&resolve, command.bytes.data(), sizeof(resolve));
      const uint32_t known_frontbuffer = g_last_present_frontbuffer.load(std::memory_order_relaxed);
      if (rex::diagnostics::IsEnabled(rex::diagnostics::Category::kGuestHooks) &&
          ((known_frontbuffer && resolve.destination_texture == known_frontbuffer) ||
           (resolve.flags & 0x04000000u))) {
        std::fprintf(stderr,
                     "[ResolveOriginTrace] origin=replay caller=%08X command-list=%08X "
                     "replay-mask=%08X selector=%08X "
                     "source=%08X/%08X destination=%08X flags=%08X\n",
                     uint32_t(ctx.lr), command_list, replay_mask, command.selector_mask,
                     resolve.source.handle, resolve.source.address, resolve.destination_texture,
                     resolve.flags);
        std::fflush(stderr);
      }
    }
    if (SubmitCapturedNativeCommand(ctx, base, device, command_list, replay_mask,
                                    uint32_t(command_index + 1), command)) {
      ++submitted_count;
    }
  }
  return true;
}

void StoreAllDirty(uint8_t* base, uint32_t device) {
  StoreU64(base, device, UINT64_MAX);
  StoreU64(base, device + 8, UINT64_MAX);
  StoreU64(base, device + 16, UINT64_MAX);
  StoreU64(base, device + 24, UINT64_MAX);
  StoreU64(base, device + 32, UINT64_MAX);
}

void ApplyNativeDirtyDefaults(uint8_t* base, uint32_t device) {
  StoreU64(base, device + 16, LoadU64(base, device + 16) | kNativeDirtyMask16);
  StoreU64(base, device + 24, LoadU64(base, device + 24) | kNativeDirtyMask24);
  StoreU64(base, device + 32, LoadU64(base, device + 32) | kNativeDirtyMask32);
}

void ApplyDeviceCpuPrefix(uint8_t* base, uint32_t device) {
  StoreU64(base, device + 11816, UINT32_MAX);
  for (uint32_t index = 0; index < 26; ++index) {
    const uint32_t address = device + 1152 + index * 24;
    StoreU32(base, address, LoadU32(base, address) & ~uint32_t(3));
  }
  for (uint32_t index = 0; index < 18; ++index) {
    const uint32_t address = device + 1776 + index * 8;
    StoreU32(base, address, (LoadU32(base, address) & ~uint32_t(3)) | 1);
  }

  StoreU32(base, device + 10428, 0x20002000);
  StoreU32(base, device + 10604, 8);
  StoreU32(base, device + 10708, 0x000FF000);
  StoreU32(base, device + 10712, 0x000FF100);
  StoreU32(base, device + 10564, LoadU32(base, device + 10564) | 0x00080000);
  StoreU32(base, device + 10628, 14);
  StoreU32(base, device + 10580, 4);
  StoreU32(base, device + 10688, 4);
  StoreU32(base, device + 10768, 14);
  StoreU32(base, device + 10772, 16);
  StoreU32(base, device + 10568, LoadU32(base, device + 10568) | 0x00010000);
  StoreU32(base, device + 10444, 0x00FFFFFF);
  StoreU32(base, device + 10824, 2);
  StoreU32(base, device + 10916, 14);
  StoreAllDirty(base, device);
}

void PublishGlobalDevice(uint8_t* base, uint32_t device) {
  const uint32_t global_device = LoadU32(base, kVdGlobalDeviceImport);
  if (global_device) {
    StoreU32(base, global_device, device);
  }
}

void FreeNativeDeviceAllocation(PPCContext& ctx, uint8_t* base, uint32_t device) {
  const uint32_t fallback = LoadU32(base, device + 16712);
  if (fallback) {
    InvokeGuest(ctx, base, sub_821B3700, fallback, kFallbackAllocationFreeFlags);
  }
  FreeAlignedGuestAllocation(ctx, base, device);
}

void InitializeNativeCommandScratch(uint8_t* base, uint32_t device) {
  const uint32_t scratch = LoadU32(base, device + 16712);
  StoreU32(base, device + kCommandScratchHeadOffset, 0);
  StoreU32(base, device + kCommandScratchWriteOffset, scratch);
  StoreU32(base, device + kCommandScratchEndOffset, scratch ? scratch + kCommandScratchSize : 0);
}

NativeDirtyState ConsumeNativeDrawDirtyState(uint8_t* base, uint32_t device) {
  NativeDirtyState dirty_state{};
  for (uint32_t index = 0; index < dirty_state.words.size(); ++index) {
    dirty_state.words[index] = LoadU64(base, device + index * sizeof(uint64_t));
    StoreU64(base, device + index * sizeof(uint64_t), 0);
  }
  return dirty_state;
}

bool InitializePrimaryCpuState(PPCContext& ctx, uint8_t* base, uint32_t device,
                               uint32_t presentation) {
  InvokeGuest(ctx, base, __imp__RtlInitializeCriticalSection, device + 14928);
  InvokeGuest(ctx, base, __imp__RtlInitializeCriticalSection, device + 14956);
  StoreU8(base, device + 10942, LoadU8(base, device + 10942) | 4);
  PublishGlobalDevice(base, device);

  const uint32_t scratch = LoadU32(base, device + 16712);
  if (!scratch) {
    return false;
  }
  StoreU16(base, scratch, 0);
  PPCContext config_result =
      InvokeGuest(ctx, base, __imp__ExGetXConfigSetting, 3, 10, device + 16700, 4, scratch);
  if (config_result.r3.s32 < 0) {
    return false;
  }

  StoreU32(base, device + 21540, UINT32_MAX);
  StoreU32(base, device + 21544, UINT32_MAX);
  ApplyDeviceCpuPrefix(base, device);

  PPCContext display_result = InvokeGuest(ctx, base, sub_82A503C8, device, presentation);
  if (!display_result.r3.u32) {
    return false;
  }
  InvokeGuest(ctx, base, sub_82A50160, device);

  PPCContext frequency_result = InvokeGuest(ctx, base, sub_82A153C0, scratch);
  (void)frequency_result;
  const int64_t frequency = int64_t(LoadU64(base, scratch));
  if (frequency > 0) {
    const float frequency_float = float(frequency);
    StoreU32(base, device + 21568, std::bit_cast<uint32_t>(frequency_float));
    StoreU32(base, device + 21572, std::bit_cast<uint32_t>(1.0f / frequency_float));
  }

  InvokeGuest(ctx, base, sub_82A4DAB0, device);
  InvokeGuest(ctx, base, sub_82A3BAA8, device, 0);
  return InvokeGuest(ctx, base, sub_82A53058, device).r3.u32 != 0;
}

bool InitializeSecondaryCpuState(PPCContext& ctx, uint8_t* base, uint32_t device) {
  StoreU8(base, device + 10940, LoadU8(base, device + 10940) | 0x80);
  StoreU32(base, device + 14920, UINT32_MAX);
  StoreU32(base, device + 21540, UINT32_MAX);
  StoreU32(base, device + 21544, UINT32_MAX);
  ApplyDeviceCpuPrefix(base, device);
  InvokeGuest(ctx, base, sub_82A50160, device);
  return true;
}

void RetireNativeBoundResource(uint8_t* base, uint32_t device, uint32_t resource) {
  if (!resource) {
    return;
  }
  const uint32_t live_fence = LoadU32(base, device + kLiveResourceFenceOffset);
  if (live_fence) {
    StoreU32(base, resource + kResourceFenceOffset, live_fence);
  }
}

void ApplyNativeShaderState(PPCContext& ctx, uint8_t* base, GuestFunction implementation) {
  const uint32_t device = ctx.r3.u32;
  const uint32_t pending_resource_mask = LoadU32(base, device + kPendingResourceMaskOffset);

  // The generated shader setters combine CPU-visible shader state expansion with an
  // eight-byte PM4 resource-retirement packet. Native mode retains the former, while
  // making the packet predicate false for this synchronous call.
  const auto shader = ctx.r4.u32;
  // VS and PS embed their patch header at different offsets. The first
  // block controls constant dirty bits; only a nonempty data block writes
  // register defaults relative to the fetch table.
  bool patches = false;
  if (scene::UsesSceneBackend() && shader) {
    const uint32_t header = shader + (implementation == __imp__sub_82A42760 ? 872u : 40u);
    const auto offset = header ? LoadU32(base, header + 20) : 0u;
    patches = offset && LoadU32(base, header + offset + 16);
  }
  StoreU32(base, device + kPendingResourceMaskOffset, 0);
  implementation(ctx, base);
  if (patches) gta4::scene_producer::ShaderDefaultsChanged(base, device);
  StoreU32(base, device + kPendingResourceMaskOffset, pending_resource_mask);
}

extern "C" void sub_82A42168(PPCContext& ctx, uint8_t* base) {
  const uint32_t device = ctx.r3.u32;
  const uint32_t first_register = ctx.r4.u32;
  const uint32_t source = ctx.r5.u32;
  const uint32_t register_count = ctx.r6.u32;
  const auto write = [&] {
    __imp__sub_82A42168(ctx, base);
    if (scene::UsesSceneBackend())
      gta4::scene_producer::FloatRegistersChanged(base, device, false, first_register, register_count);
  };
  if (!IsNativeMode() || !rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace)) {
    write();
    return;
  }

  const uint32_t caller = uint32_t(ctx.lr);
  const uint64_t register_end = uint64_t(first_register) + uint64_t(register_count);
  const bool touches_gbuffer_transform = register_count && first_register < 12 && register_end > 8;

  std::array<uint32_t, 16> transform_before{};
  if (touches_gbuffer_transform) {
    for (uint32_t index = 0; index < transform_before.size(); ++index) {
      transform_before[index] =
          LoadU32(base, device + kReplayVertexTransformConstantsOffset + index * sizeof(uint32_t));
    }
  }

  write();

  if (!touches_gbuffer_transform) {
    return;
  }

  std::array<uint32_t, 16> transform_after{};
  for (uint32_t index = 0; index < transform_after.size(); ++index) {
    transform_after[index] =
        LoadU32(base, device + kReplayVertexTransformConstantsOffset + index * sizeof(uint32_t));
  }
  static std::atomic<uint64_t> transform_upload_count{0};
  static std::atomic<uint64_t> bad_transform_upload_count{0};
  const uint64_t ordinal = transform_upload_count.fetch_add(1, std::memory_order_relaxed) + 1;
  const bool known_offscreen_transform =
      transform_after[12] == 0x431B959E && transform_after[13] == 0x4311C5BE &&
      transform_after[14] == 0x3C7DD5B0 && transform_after[15] == 0x415D1833;
  const uint64_t bad_ordinal =
      known_offscreen_transform
          ? bad_transform_upload_count.fetch_add(1, std::memory_order_relaxed) + 1
          : 0;
  if (ordinal > 64 && (!bad_ordinal || bad_ordinal > 32)) {
    return;
  }

  uint64_t source_hash = 0;
  if (source && register_count <= 256) {
    source_hash = XXH3_64bits(GuestPointer(base, source), size_t(register_count) * 16);
  }
  const uint32_t submitted_frame = LoadU32(base, device + kSubmittedFrameOffset);
  REXLOG_INFO(
      "gta4-native-cause: point=vertex-constant-producer frame={} ordinal={} "
      "bad-ordinal={} caller={:08X} device={:08X} first={} count={} "
      "source={:08X} source-hash={:016X} known-offscreen={} "
      "before-c11={:08X},{:08X},{:08X},{:08X} "
      "after-c8={:08X},{:08X},{:08X},{:08X} "
      "after-c9={:08X},{:08X},{:08X},{:08X} "
      "after-c10={:08X},{:08X},{:08X},{:08X} "
      "after-c11={:08X},{:08X},{:08X},{:08X}",
      submitted_frame, ordinal, bad_ordinal, caller, device, first_register, register_count, source,
      source_hash, known_offscreen_transform, transform_before[12], transform_before[13],
      transform_before[14], transform_before[15], transform_after[0], transform_after[1],
      transform_after[2], transform_after[3], transform_after[4], transform_after[5],
      transform_after[6], transform_after[7], transform_after[8], transform_after[9],
      transform_after[10], transform_after[11], transform_after[12], transform_after[13],
      transform_after[14], transform_after[15]);
}

void LogKnownOffscreenTransformBoundary(std::string_view point, const PPCContext& ctx,
                                        uint8_t* base, uint32_t object,
                                        uint32_t explicit_device = 0) {
  if (!IsNativeMode() || !rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace)) {
    return;
  }
  const uint32_t device = explicit_device ? explicit_device : LoadU32(base, kDeferredDeviceGlobal);
  if (!device) {
    return;
  }
  const std::array<uint32_t, 16> transform = CaptureLiveVertexTransform(base, device);
  if (!IsKnownOffscreenVertexTransform(transform)) {
    return;
  }
  const uint64_t constants_hash = XXH3_64bits(
      GuestPointer(base, device + kReplayShaderConstantsOffset), kReplayShaderConstantsSize);
  const uint64_t transform_hash =
      XXH3_64bits(GuestPointer(base, device + kReplayVertexTransformConstantsOffset),
                  kReplayVertexTransformConstantsSize);
  const NativeShaderBindingDiagnosticState bindings = CaptureNativeShaderBindings(device);
  REXLOG_INFO(
      "gta4-native-cause: point={} frame={} caller={:08X} object={:08X} "
      "device={:08X} args={:08X},{:08X},{:08X},{:08X},{:08X} "
      "vs-handle={:08X} ps-handle={:08X} vdecl={:08X} ib={:08X} "
      "constants={:016X} transform={:016X} "
      "c8={:08X},{:08X},{:08X},{:08X} "
      "c9={:08X},{:08X},{:08X},{:08X} "
      "c10={:08X},{:08X},{:08X},{:08X} "
      "c11={:08X},{:08X},{:08X},{:08X}",
      point, LoadU32(base, device + kSubmittedFrameOffset), uint32_t(ctx.lr), object, device,
      ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, bindings.vertex_shader,
      bindings.pixel_shader, LoadU32(base, device + kVertexDeclarationOffset),
      LoadU32(base, device + kIndexBufferOffset), constants_hash, transform_hash, transform[0],
      transform[1], transform[2], transform[3], transform[4], transform[5], transform[6],
      transform[7], transform[8], transform[9], transform[10], transform[11], transform[12],
      transform[13], transform[14], transform[15]);
}

void LogKnownOffscreenTransformTransition(std::string_view point, uint8_t* base, uint32_t device,
                                          uint32_t caller, uint32_t object,
                                          const std::array<uint32_t, 5>& args,
                                          const std::array<uint32_t, 16>& before,
                                          const std::array<uint32_t, 16>& after) {
  if (!IsNativeMode() || !rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace) ||
      !device) {
    return;
  }
  const bool before_known = IsKnownOffscreenVertexTransform(before);
  const bool after_known = IsKnownOffscreenVertexTransform(after);
  if (!before_known && !after_known) {
    return;
  }
  const uint64_t before_hash = XXH3_64bits(before.data(), sizeof(before));
  const uint64_t after_hash = XXH3_64bits(after.data(), sizeof(after));
  REXLOG_INFO(
      "gta4-native-cause: point={} frame={} caller={:08X} object={:08X} "
      "device={:08X} args={:08X},{:08X},{:08X},{:08X},{:08X} "
      "before-known={} after-known={} changed={} "
      "before-transform={:016X} after-transform={:016X} "
      "before-c8={:08X},{:08X},{:08X},{:08X} "
      "before-c9={:08X},{:08X},{:08X},{:08X} "
      "before-c10={:08X},{:08X},{:08X},{:08X} "
      "before-c11={:08X},{:08X},{:08X},{:08X} "
      "after-c8={:08X},{:08X},{:08X},{:08X} "
      "after-c9={:08X},{:08X},{:08X},{:08X} "
      "after-c10={:08X},{:08X},{:08X},{:08X} "
      "after-c11={:08X},{:08X},{:08X},{:08X}",
      point, LoadU32(base, device + kSubmittedFrameOffset), caller, object, device, args[0],
      args[1], args[2], args[3], args[4], before_known, after_known, before != after, before_hash,
      after_hash, before[0], before[1], before[2], before[3], before[4], before[5], before[6],
      before[7], before[8], before[9], before[10], before[11], before[12], before[13], before[14],
      before[15], after[0], after[1], after[2], after[3], after[4], after[5], after[6], after[7],
      after[8], after[9], after[10], after[11], after[12], after[13], after[14], after[15]);
}

template <typename Function>
void TraceKnownOffscreenTransformTransition(std::string_view point, PPCContext& ctx, uint8_t* base,
                                            Function function) {
  if (!IsNativeMode() || !rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace)) {
    function(ctx, base);
    return;
  }
  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  if (!device) {
    function(ctx, base);
    return;
  }
  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t object = ctx.r3.u32;
  const std::array<uint32_t, 5> args = {ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32};
  const std::array<uint32_t, 16> before = CaptureLiveVertexTransform(base, device);
  function(ctx, base);
  const std::array<uint32_t, 16> after = CaptureLiveVertexTransform(base, device);
  LogKnownOffscreenTransformTransition(point, base, device, caller, object, args, before, after);
}

// A procedural emitter can inherit the actual selected RAGE material outside
// a deferred list. Both title globals must still identify that application.
struct AppliedRageMaterial {
  scene::MaterialDispatch dispatch;
  uint32_t technique = 0, pass = 0;
};
static thread_local AppliedRageMaterial applied_rage_material;
static const scene::MaterialDispatch* InheritedMaterial(uint8_t* base) {
  const auto& applied = applied_rage_material;
  return applied.pass && applied.technique && LoadU32(base, scene_materials::kActivePass) == applied.pass &&
      LoadU32(base, scene_materials::kActiveTechnique) == applied.technique ? &applied.dispatch : nullptr;
}

// RAGE effect technique selection (grceffecttech.rs::start_technique).
// This is a leaf on the host. The retail lighting-mode query for slot 1 is
// a single table read. The selected technique and cleanup flag remain visible
// to subsequent material and procedural passes in the title.
static void SelectSceneTechnique(PPCContext& ctx, uint8_t* base) {
  if (!scene::UsesSceneBackend()) return __imp__sub_828C6568(ctx, base);
  const uint32_t effect = ctx.r3.u32;
  uint32_t mode = LoadU32(base, 0x82B0D1F8);
  if (mode == UINT32_MAX)
    mode = LoadU32(base, LoadU32(base, 0x831C2744) ? 0x82B0D1FC : 0x82B0D200);
  const uint32_t selection = ctx.r6.u32 ? ctx.r6.u32 :
      LoadU8(base, LoadU32(base, effect + 64) + mode * 3 + ctx.r4.u32);
  const uint32_t resources = LoadU32(base, effect + 24);
  if (!selection) {
    ctx.r3.u64 = 0;
    return;
  }
  REX_STORE_U8(scene_materials::kCleanupEnabled, ctx.r5.u8);
  const uint32_t technique = LoadU32(base, resources) + (selection - 1) * 16;
  REX_STORE_U32(scene_materials::kActiveTechnique, technique);
  ctx.r3.u64 = LoadU16(base, technique + 12);
}

extern "C" void sub_828C6568(PPCContext& ctx, uint8_t* base) {
  applied_rage_material = {};
  scene_host::Select(ctx.r3.u32, ctx.r4.u32, ctx.r6.u32);
  if (PhoneCaptureActive()) {
    g_phone_context.material = ctx.r3.u32;
    PhoneTraceLog("material-select", fmt::format("run={} occurrence={} material={:08X} selector={} explicit={} caller={:08X}",
        g_phone_run.load(), g_phone_context.occurrence, ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, uint32_t(ctx.lr)));
  }
  const bool trace = g_native_deferred_selector_trace != nullptr;
  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t effect = ctx.r3.u32;
  const uint32_t material_index = ctx.r4.u32;
  const uint32_t explicit_handle = ctx.r6.u32;
  const uint32_t active_before = trace ? LoadU32(base, kActiveDeferredTechniqueGlobal) : 0;
  TraceKnownOffscreenTransformTransition("offscreen-transition-material-list-select", ctx, base,
                                         SelectSceneTechnique);
  if (trace) {
    TraceNativeDeferredSelectorResolution(base, ctx, caller, effect, material_index, explicit_handle,
                                           active_before);
  }
}

extern "C" void sub_828C64C8(PPCContext& ctx, uint8_t* base) {
  const uint32_t effect_owner = ctx.r3.u32, selected_pass = ctx.r4.u32;
  applied_rage_material = {};
  scene_host::Pass(ctx.r3.u32, ctx.r4.u32);
  if (PhoneCaptureActive()) {
    g_phone_context.material = ctx.r3.u32;
    g_phone_context.mode = ctx.r4.u32;
    g_phone_context.technique = LoadU32(base, kActiveDeferredTechniqueGlobal);
    PhoneTraceLog("material-pass", fmt::format("run={} occurrence={} material={:08X} technique={:08X} mode={} caller={:08X}",
        g_phone_run.load(), g_phone_context.occurrence, ctx.r3.u32, g_phone_context.technique,
        ctx.r4.u32, uint32_t(ctx.lr)));
  }
  if (IsNativeMode() && RequiresFullLightingConstants(GetNativeLightingContext())) {
    // The selector has already applied mode overrides and any null-handle
    // fallback. Record the exact pass BEFORE sub_828C8F38 can replay draws.
    // generated .65:44567 computes pass = technique->passes + mode * 32.
    LightingContext& lighting = g_native_lighting_context;
    lighting.effective_technique = LoadU32(base, kActiveDeferredTechniqueGlobal);
    lighting.effective_mode = ctx.r4.u32;
    lighting.pass = lighting.effective_technique
                        ? LoadU32(base, lighting.effective_technique +
                                           kDeferredTechniquePassTableOffset) +
                              lighting.effective_mode * kDeferredTechniquePassStride
                        : 0;
    TraceNativeDeferredSelectorPass(base, uint32_t(ctx.lr));
  }
  if (!scene::UsesSceneBackend()) return __imp__sub_828C64C8(ctx, base);
  {
    const uint32_t resources = LoadU32(base, effect_owner + 24);
    const uint32_t technique = LoadU32(base, scene_materials::kActiveTechnique);
    ctx.r3.u64 = LoadU32(base, technique + 8) + selected_pass * 32;
    REX_STORE_U32(scene_materials::kActivePass, ctx.r3.u32);
    ctx.r4.u64 = resources + 16;
    ctx.r5.u64 = resources + 24;
    ctx.r6.u64 = effect_owner + 20;
    ctx.r7.u64 = resources + 8;
    sub_828C8F38(ctx, base);
    auto& applied = applied_rage_material;
    applied.technique = LoadU32(base, scene_materials::kActiveTechnique);
    applied.pass = LoadU32(base, scene_materials::kActivePass);
    applied.dispatch = {effect_owner, 0, applied.technique, selected_pass, scene::PassSource::kProcedure};
  }
}

extern "C" void sub_828C6500(PPCContext& ctx, uint8_t* base) {
  applied_rage_material = {};
  __imp__sub_828C6500(ctx, base);
}
extern "C" void sub_828C60A0(PPCContext& ctx, uint8_t* base) {
  applied_rage_material = {};
  __imp__sub_828C60A0(ctx, base);
}

extern "C" void sub_828C6620(PPCContext& ctx, uint8_t* base) {
  ScopedFireMaterial fire_scope(ctx, base);
  TraceKnownOffscreenTransformTransition("offscreen-transition-material-list-render", ctx, base,
                                         scene_materials::Rigid);
}
extern "C" void sub_828C66E8(PPCContext& ctx, uint8_t* base) {
  scene_materials::Posed(ctx,base);
}

extern "C" void sub_828C4338(PPCContext& ctx, uint8_t* base) {
  scene_host::Scope scene_scope(scene_host::Scope::Kind::kModel, ctx, base);
  // The executed model, not its outer model-list, distinguishes rigid submodels
  // that share a vertex stream. r5 is a material bucket in this entry point.
  temporal_host::Scope temporal_scope(temporal_host::instance.matrix, ctx.r3.u32,
                                      temporal_host::instance.pose);
  FireModelEntry(ctx, base);
  TraceKnownOffscreenTransformTransition("offscreen-transition-model-materials", ctx, base,
                                         scene_models::RigidModel);
}

extern "C" void sub_828C4578(PPCContext& ctx, uint8_t* base) {
  scene_host::Scope scene_scope(scene_host::Scope::Kind::kPosedModel, ctx, base);
  // Skinned submodels retain the owning transform/skeleton from D4268 while
  // capturing the model actually being executed in this nested call.
  temporal_host::Scope temporal_scope(temporal_host::instance.matrix, ctx.r3.u32,
                                      temporal_host::instance.pose);
  scene_models::PosedModel(ctx, base);
}

extern "C" void sub_821BE8A0(PPCContext& ctx, uint8_t* base) {
  TraceKnownOffscreenTransformTransition("offscreen-transition-model-materials-legacy-caller", ctx,
                                         base, __imp__sub_821BE8A0);
}

extern "C" void sub_828D41A8(PPCContext& ctx, uint8_t* base) {
  scene_host::Scope scene_scope(scene_host::Scope::Kind::kRigidDrawable, ctx, base);
  // This rigid-model entry passes r6 through as the material bucket, not a pose.
  temporal_host::Scope temporal_scope(ctx.r5.u32, ctx.r3.u32, 0);
  TraceKnownOffscreenTransformTransition("offscreen-transition-model-list-caller", ctx, base,
                                         scene_models::RigidDrawable);
}

extern "C" void sub_828D4268(PPCContext& ctx, uint8_t* base) {
  scene_host::Scope scene_scope(scene_host::Scope::Kind::kPosedDrawable, ctx, base);
  temporal_host::Scope temporal_scope(ctx.r5.u32?ctx.r5.u32:ctx.r6.u32,ctx.r3.u32,ctx.r6.u32);
  TraceKnownOffscreenTransformTransition("offscreen-transition-model-transform-caller", ctx, base,
                                         scene_models::PosedDrawable);
}

extern "C" void liberty_scene_set_world(uint8_t* viewport, const uint8_t* matrix);
extern "C" void liberty_scene_update_matrices(uint8_t* viewport);

static void SetInstanceWorld(PPCContext& ctx, uint8_t* base) {
  if (!scene::UsesSceneBackend()) return __imp__sub_828BD250(ctx, base);
  liberty_scene_set_world(GuestPointer(base, ctx.r3.u32 & ~15u), GuestPointer(base, ctx.r4.u32 & ~15u));
  // Route through the viewport hook so a phone camera still applies its
  // projection adjustment before the matrix products are published.
  const auto caller = ctx.lr;
  ctx.lr = 0x828BD2F8;
  sub_828BD1D8(ctx, base);
  ctx.lr = caller;
}

extern "C" void sub_828BD250(PPCContext& ctx, uint8_t* base) {
  scene_host::World(base, ctx.r4.u32);
  if (!IsNativeMode() || !rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace)) {
    SetInstanceWorld(ctx, base);
    return;
  }
  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t state = ctx.r3.u32;
  const uint32_t source = ctx.r4.u32;
  const std::array<uint32_t, 16> before =
      device ? CaptureLiveVertexTransform(base, device) : std::array<uint32_t, 16>{};
  std::array<uint32_t, 16> source_matrix{};
  if (source) {
    for (uint32_t index = 0; index < source_matrix.size(); ++index) {
      source_matrix[index] = LoadU32(base, source + index * sizeof(uint32_t));
    }
  }
  SetInstanceWorld(ctx, base);
  const std::array<uint32_t, 16> after =
      device ? CaptureLiveVertexTransform(base, device) : std::array<uint32_t, 16>{};
  if (!device ||
      (!IsKnownOffscreenVertexTransform(before) && !IsKnownOffscreenVertexTransform(after))) {
    return;
  }
  const uint64_t source_hash = XXH3_64bits(source_matrix.data(), sizeof(source_matrix));
  REXLOG_INFO(
      "gta4-native-cause: point=offscreen-transition-matrix-setter-source "
      "frame={} caller={:08X} state={:08X} source={:08X} "
      "source-transform={:016X} "
      "source-r0={:08X},{:08X},{:08X},{:08X} "
      "source-r1={:08X},{:08X},{:08X},{:08X} "
      "source-r2={:08X},{:08X},{:08X},{:08X} "
      "source-r3={:08X},{:08X},{:08X},{:08X}",
      LoadU32(base, device + kSubmittedFrameOffset), caller, state, source, source_hash,
      source_matrix[0], source_matrix[1], source_matrix[2], source_matrix[3], source_matrix[4],
      source_matrix[5], source_matrix[6], source_matrix[7], source_matrix[8], source_matrix[9],
      source_matrix[10], source_matrix[11], source_matrix[12], source_matrix[13], source_matrix[14],
      source_matrix[15]);
  const std::array<uint32_t, 5> args = {state, source, 0, 0, 0};
  LogKnownOffscreenTransformTransition("offscreen-transition-matrix-setter", base, device, caller,
                                       state, args, before, after);
}

extern "C" void sub_828CC298(PPCContext& ctx, uint8_t* base) {
  if (!scene::UsesSceneBackend()) { __imp__sub_828CC298(ctx, base); return; }
  // This entry inherits its active pass material. Open a drawable occurrence
  // before the root transform is installed, including for shadow submissions.
  scene::Scope scope(scene::current);
  auto& source = scene::current;
  source.instance_occurrence = scene_host::next_instance_occurrence.fetch_add(1, std::memory_order_relaxed);
  source.drawable = ctx.r3.u32;
  source.material_owner = LoadU32(base, ctx.r3.u32 + 8);
  source.lod = ctx.r6.u32;
  source.bucket = ctx.r8.u32;
  source.model = source.geometry = 0;
  scene_host::DrawableScope drawable(base, source);
  gta4::scene_producer::FilteredMaterialScope inherited;
  scene_models::FilteredDrawableBody(ctx, base);
}

extern "C" void sub_821BB6D8(PPCContext& ctx, uint8_t* base) {
  if (scene::UsesSceneBackend()) {
    // Level 1 admission (gta4_scene_level1.inc) is read-only; refused
    // commands run exactly the existing host walk below.
    const level1::EntityScope level1_entity(base, ctx.r3.u32);
    scene_models::DrawEntityBody(ctx, base);
  } else __imp__sub_821BB6D8(ctx, base);
}

// A rigid material pass dispatches one selected model geometry. Resolve its
// actual virtual before publishing the pass. Custom geometry can change state
// and therefore publishes at its own executed geometry boundary.
extern "C" void sub_828C42F0(PPCContext& ctx, uint8_t* base) {
  if (!scene::UsesSceneBackend()) { __imp__sub_828C42F0(ctx, base); return; }
  const uint32_t list = LoadU32(base, ctx.r3.u32 + 4);
  ctx.r10.u64 = uint32_t(ctx.r4.u32 * sizeof(uint32_t));
  ctx.r3.u64 = LoadU32(base, list + ctx.r10.u32);
  ctx.r11.u64 = LoadU32(base, LoadU32(base, ctx.r3.u32) + 8);
  ctx.ctr.u64 = ctx.r11.u64;
  if (ctx.ctr.u32 == 0x828E7000 && !g_active_native_capture.active &&
      !PhoneCaptureActive() && !TvDetailActive()) {
    gta4::scene_producer::GeometryPassScope pass(base, LoadU32(base, kDeferredDeviceGlobal), ctx.r3.u32,
        gta4::scene_producer::GeometryDispatch::kRigidMaterial, ctx.lr == 0x828C669C, ctx.lr == 0x828CC500);
    sub_828E7000(ctx, base);
  } else {
    gta4::scene_producer::FilteredMaterialScope::Invalidate();
    REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
    gta4::scene_producer::FilteredMaterialScope::Invalidate();
  }
}

extern "C" void sub_828C4310(PPCContext& ctx, uint8_t* base) {
  if (!scene::UsesSceneBackend()) { __imp__sub_828C4310(ctx, base); return; }
  ctx.r10.u64 = LoadU32(base, ctx.r3.u32 + 4);
  ctx.r11.u64 = uint32_t(ctx.r4.u32 * sizeof(uint32_t));
  ctx.r4.u64 = ctx.r5.u64;
  ctx.r3.u64 = LoadU32(base, ctx.r10.u32 + ctx.r11.u32);
  ctx.r11.u64 = LoadU32(base, LoadU32(base, ctx.r3.u32) + 12);
  ctx.ctr.u64 = ctx.r11.u64;
  if (ctx.ctr.u32 == 0x828E57B0 && LoadU32(base, LoadU32(base, ctx.r3.u32) + 8) == 0x828E7000 &&
      !g_active_native_capture.active && !PhoneCaptureActive() && !TvDetailActive()) {
    gta4::scene_producer::GeometryPassScope pass(base, LoadU32(base, kDeferredDeviceGlobal), ctx.r3.u32,
        gta4::scene_producer::GeometryDispatch::kPosedMaterial, ctx.lr == 0x828C676C, ctx.lr == 0x828CC404);
    sub_828E57B0(ctx, base);
  } else {
    gta4::scene_producer::FilteredMaterialScope::Invalidate();
    REX_CALL_INDIRECT_FUNC(ctx.ctr.u32);
    gta4::scene_producer::FilteredMaterialScope::Invalidate();
  }
}

extern "C" void sub_828E7000(PPCContext& ctx, uint8_t* base) {
  scene_host::Scope scene_scope(scene_host::Scope::Kind::kGeometry, ctx, base);
  // The posed model route can emit rigid bone attachments. A live remap scope
  // distinguishes the skin geometry virtual call from its rigid sibling; the
  // latter already installed its copied bone/world transform through BD250.
  if (rex::graphics::gta4_native::scene::UsesSceneBackend() &&
      rex::graphics::gta4_native::scene::current.kind == rex::graphics::gta4_native::scene::GeometryKind::kPosed &&
      !gta4::scene_resources::current_palette)
    rex::graphics::gta4_native::scene::current.kind = rex::graphics::gta4_native::scene::GeometryKind::kRigid;
  LogKnownOffscreenTransformBoundary("offscreen-boundary-render-entry", ctx, base, ctx.r3.u32);
  if (scene::UsesSceneBackend()) {
    if (g_active_native_capture.active || PhoneCaptureActive() || TvDetailActive()) {
      scene_geometry::GeometryBody(ctx, base);
      return;
    }
    // A posed virtual has now published its palette. The remaining RAGE
    // geometry body binds streams and indices without changing the material.
    gta4::scene_producer::GeometryPassScope pass(base, LoadU32(base, kDeferredDeviceGlobal), ctx.r3.u32);
    scene_geometry::GeometryBody(ctx, base);
  } else __imp__sub_828E7000(ctx, base);
}

extern "C" void sub_828BFC00(PPCContext& ctx, uint8_t* base) {
  LogKnownOffscreenTransformBoundary("offscreen-boundary-indexed-entry", ctx, base, ctx.r3.u32);
  if (scene::UsesSceneBackend()) scene_geometry::IndexedBody(ctx, base);
  else __imp__sub_828BFC00(ctx, base);
}

extern "C" void sub_828C8DB0(PPCContext& ctx, uint8_t* base) {
  LogKnownOffscreenTransformBoundary("offscreen-boundary-material-vertex", ctx, base, ctx.r3.u32);
  scene_materials::BindVertex(ctx, base);
}

extern "C" void sub_828C8E80(PPCContext& ctx, uint8_t* base) {
  LogKnownOffscreenTransformBoundary("offscreen-boundary-material-pixel", ctx, base, ctx.r3.u32);
  scene_materials::BindPixel(ctx, base);
}

extern "C" void sub_828C8F38(PPCContext& ctx, uint8_t* base) {
  const uint32_t applied_pass = ctx.r3.u32;
  FireMaterialPass(ctx, base, false);
  LogKnownOffscreenTransformBoundary("offscreen-boundary-material-apply", ctx, base, ctx.r3.u32);
  scene_materials::ApplyPass(ctx, base);
  if (scene::UsesSceneBackend())
    gta4::scene_producer::MaterialApplied(base, LoadU32(base, kDeferredDeviceGlobal), applied_pass);
  FireMaterialPass(ctx, base, true);
}

extern "C" void sub_828DFF00(PPCContext& ctx, uint8_t* base) {
  LogKnownOffscreenTransformBoundary("offscreen-boundary-shader-select", ctx, base, ctx.r3.u32);
  __imp__sub_828DFF00(ctx, base);
}

SurfaceDescriptor CaptureSurfaceDescriptor(uint8_t* base, uint32_t surface) {
  SurfaceDescriptor descriptor;
  descriptor.handle = surface;
  if (!surface) {
    return descriptor;
  }

  descriptor.flags = LoadU32(base, surface);
  descriptor.base = LoadU32(base, surface + 24);
  descriptor.address = LoadU32(base, surface + 28);
  descriptor.packed_dimensions = LoadU32(base, surface + 36);
  descriptor.format = LoadU32(base, surface + 40);
  descriptor.width = (std::rotl(descriptor.packed_dimensions, 14) & 0x3FFF) + 1;
  descriptor.height = (std::rotl(descriptor.packed_dimensions, 29) & 0x7FFF) + 1;
  descriptor.sample_type = DecodeSurfaceSampleType(descriptor.base);
  return descriptor;
}

#include "gta4_scene_postfx.inc"



uint32_t EncodeNativeFetchAddress(uint32_t address) {
  const uint32_t page = std::rotl(address, 12) & 0xFFF;
  const uint32_t bank = (page + 512) & 0x1000;
  return bank + (address & 0x1FFFFFFF);
}

int32_t TruncateViewportCoordinate(float value) {
  if (std::isnan(value) || value <= float(std::numeric_limits<int32_t>::min())) {
    return std::numeric_limits<int32_t>::min();
  }
  if (value >= float(std::numeric_limits<int32_t>::max())) {
    return std::numeric_limits<int32_t>::max();
  }
  return int32_t(value);
}

}  // namespace

void gta4::scene_producer::UpdateViewportMatrices(PPCContext& ctx, uint8_t* base) {
  const uint32_t viewport = ctx.r3.u32;
  liberty_scene_update_matrices(GuestPointer(base, viewport & ~15u));
  ctx.r3.u64 = viewport + 512u;
  if (viewport != LoadU32(base, scene_models::kViewState)) return;
  ctx.r3.u64 = viewport;
  if (LoadU32(base, 0x831C23D0)) return;

  // Active viewport publishes c0..c15 as four contiguous matrices. A later
  // material may read either bank before the next world transform is set.
  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  const auto publish = [&](bool pixel) {
    const uint32_t bank = device + (pixel ? 0x1780u : 0x780u);
    std::memmove(GuestPointer(base, bank & ~15u), GuestPointer(base, viewport + 128), 16 * 16);
    const uint32_t dirty = device + (pixel ? 8u : 0u);
    StoreU64(base, dirty, LoadU64(base, dirty) | 0xF000000000000000ull);
    FloatRegistersChanged(base, device, pixel, 0, 16);
  };
  publish(false);
  if (LoadU8(base, 0x82B09D08)) publish(true);
  ctx.r3.u64 = device;
}


extern "C" void sub_822CD0E0(PPCContext& ctx, uint8_t* base) {
  static std::atomic<uint32_t> trace_counter{0};
  const uint32_t trace = BeginCloudGuestTrace(trace_counter);
  CloudGuestStateSnapshot before{};
  if (trace) {
    before = CaptureCloudGuestState(base);
  }
  __imp__sub_822CD0E0(ctx, base);
  if (trace) {
    const CloudGuestStateSnapshot after = CaptureCloudGuestState(base);
    REXLOG_WARN("gta4-native-cloud: point=guest-publish seq={} before=[{}] after=[{}]", trace,
                FormatCloudGuestState(before), FormatCloudGuestState(after));
  }
}

extern "C" void sub_82521D10(PPCContext& ctx, uint8_t* base) {
  static std::atomic<uint32_t> trace_counter{0};
  const uint32_t trace = BeginCloudGuestTrace(trace_counter);
  CloudGuestStateSnapshot before{};
  std::array<uint32_t, kCloudClockGlobals.size()> clock{};
  if (trace) {
    before = CaptureCloudGuestState(base);
    for (uint32_t index = 0; index < clock.size(); ++index) {
      clock[index] = LoadU32(base, kCloudClockGlobals[index]);
    }
  }
  __imp__sub_82521D10(ctx, base);
  if (trace) {
    const CloudGuestStateSnapshot after = CaptureCloudGuestState(base);
    REXLOG_WARN(
        "gta4-native-cloud: point=guest-phase seq={} "
        "clock={:08X},{:08X},{:08X},{:08X},{:08X},{:08X} "
        "before=[{}] after=[{}]",
        trace, clock[0], clock[1], clock[2], clock[3], clock[4], clock[5],
        FormatCloudGuestState(before), FormatCloudGuestState(after));
  }
}

extern "C" void sub_8266F7D8(PPCContext& ctx, uint8_t* base) {
  static std::atomic<uint32_t> trace_counter{0};
  const uint32_t trace = BeginCloudGuestTrace(trace_counter);
  const float time_of_day = float(ctx.f1.f64);
  const uint32_t argument_4 = ctx.r4.u32;
  const uint32_t argument_5 = ctx.r5.u32;
  const uint32_t argument_6 = ctx.r6.u32;
  CloudGuestStateSnapshot before{};
  CloudProceduralSnapshot procedural_before{};
  if (trace) {
    before = CaptureCloudGuestState(base);
    procedural_before = CaptureCloudProceduralState(base);
  }
  __imp__sub_8266F7D8(ctx, base);
  if (trace) {
    const CloudGuestStateSnapshot after = CaptureCloudGuestState(base);
    const CloudProceduralSnapshot procedural_after = CaptureCloudProceduralState(base);
    REXLOG_WARN(
        "gta4-native-cloud: point=guest-exec seq={} tod={:.9g} args={},{},{} "
        "before=[{}] after=[{}] proc-before=[{}] proc-after=[{}]",
        trace, time_of_day, argument_4, argument_5, argument_6, FormatCloudGuestState(before),
        FormatCloudGuestState(after), FormatCloudProceduralState(procedural_before),
        FormatCloudProceduralState(procedural_after));
  }
}

extern "C" void sub_82670840(PPCContext& ctx, uint8_t* base) {
  const uint32_t sky = ctx.r3.u32;
  const uint32_t render_context = ctx.r4.u32;
  __imp__sub_82670840(ctx, base);
  if (!IsNativeMode() || !sky) return;
  CapturedSunPayload captured{};
  captured.direction_valid =
      LoadFiniteGuestFloats(base, sky + kSkySunDirectionOffset, captured.direction);
  captured.color_valid =
      LoadFiniteGuestFloats(base, sky + kSkySunColorOffset, captured.color);
  if (captured.direction_valid) {
    // Sky shader coordinates are Y-up; viewport/world coordinates are Z-up.
    captured.direction = {captured.direction[0], -captured.direction[2],
                          captured.direction[1], 0.0f};
  }
  captured.color[3] = std::bit_cast<float>(LoadU32(base, sky + 0x40));
  captured.color_valid &= std::isfinite(captured.color[3]);
  captured.sky_valid =
      LoadFiniteGuestFloats(base, sky + 0x110, captured.azimuth_color_height) &&
      LoadFiniteGuestFloats(base, sky + 0x120, captured.azimuth_east_strength) &&
      LoadFiniteGuestFloats(base, sky + 0x100, captured.sky_color_exposure);
  captured.azimuth_color_height[3] = std::bit_cast<float>(LoadU32(base, sky + 0x140));
  captured.azimuth_east_strength[3] = std::bit_cast<float>(LoadU32(base, sky + 0x144));
  captured.sky_color_exposure[3] = std::bit_cast<float>(LoadU32(base, sky + 0x30));
  captured.sky_valid &= std::isfinite(captured.azimuth_color_height[3]) &&
      std::isfinite(captured.azimuth_east_strength[3]) &&
      std::isfinite(captured.sky_color_exposure[3]);
  g_captured_sun_payload = captured;
  // Publish before deferred fog, rather than waiting until the final composite.
  if (render_context) SubmitEnvironmentalData(base, LoadU32(base, render_context + 24), 0);
}

// sub_822CC388 interpolates the base cycle; sub_822CC940 then applies the
// title's per-view far-clip modifiers. FusionFix's default baseline is 4500.
extern "C" void sub_822CC388(PPCContext& ctx, uint8_t* base) {
  const uint32_t cycle = ctx.r3.u32;
  __imp__sub_822CC388(ctx, base);
  if (IsNativeMode() && cycle && REXCVAR_GET(gta4_modern_shaders))
    StoreU32(base, cycle + 68, std::bit_cast<uint32_t>(4500.0f));
}

extern "C" void sub_822CC940(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) { __imp__sub_822CC940(ctx, base); return; }
  FusionCycleCapture capture;
  capture.destination = ctx.r5.u32;
  const int32_t hour_override = int32_t(LoadU32(base, 0x82DF3928));
  const int32_t minute_override = int32_t(LoadU32(base, 0x82DF3920));
  const float hour = float(hour_override == -1 ? LoadU32(base, 0x82DF3924) : hour_override);
  const float minute = float(minute_override == -1 ? LoadU32(base, 0x82DF391C) : minute_override);
  const float second = float(LoadU32(base, 0x82DF3918));
  capture.valid = SampleFusionTimecycle(hour + minute / 60.0f + second / 3600.0f,
      LoadU32(base, 0x82FEFD6C), LoadU32(base, 0x82FEFD68),
      std::bit_cast<float>(LoadU32(base, 0x82FEFD58)), capture.values);
  auto* previous = g_fusion_cycle_capture;
  g_fusion_cycle_capture = &capture;
  __imp__sub_822CC940(ctx, base);
  g_fusion_cycle_capture = previous;
  if (capture.destination >= kCloudDoubleBufferBase) {
    const uint32_t relative = capture.destination - kCloudDoubleBufferBase;
    const uint32_t index = relative / kCloudDoubleBufferStride;
    if (relative % kCloudDoubleBufferStride == 0 && index < g_fusion_cycles.size()) {
      std::lock_guard lock(g_fusion_cycle_mutex);
      g_fusion_cycles[index] = {capture.values, capture.valid};
    }
  }
}

extern "C" void sub_822C7A08(PPCContext& ctx, uint8_t* base) {
  if (g_fusion_cycle_capture && g_fusion_cycle_capture->valid)
    g_fusion_cycle_capture->temporary_modifiers[ctx.r3.u32] = g_fusion_cycle_capture->values;
  __imp__sub_822C7A08(ctx, base);
}

extern "C" void sub_822C7C00(PPCContext& ctx, uint8_t* base) {
  if (g_fusion_cycle_capture && g_fusion_cycle_capture->valid) {
    const auto* modifier = CapturedFusionModifier(base, ctx.r4.u32);
    auto it = g_fusion_cycle_capture->temporary_modifiers.find(ctx.r3.u32);
    if (modifier && it != g_fusion_cycle_capture->temporary_modifiers.end())
      ApplyFusionModifier(it->second, *modifier, float(ctx.f1.f64));
  }
  __imp__sub_822C7C00(ctx, base);
}

extern "C" void sub_822C89D0(PPCContext& ctx, uint8_t* base) {
  if (g_fusion_cycle_capture && g_fusion_cycle_capture->valid &&
      ctx.r3.u32 == g_fusion_cycle_capture->destination) {
    if (const auto* modifier = CapturedFusionModifier(base, ctx.r4.u32))
      ApplyFusionModifier(g_fusion_cycle_capture->values, *modifier, float(ctx.f1.f64));
  }
  __imp__sub_822C89D0(ctx, base);
}

extern "C" void sub_821F1670(PPCContext& ctx, uint8_t* base) {
  const uint32_t rectangle = ctx.r3.u32;
  if (!IsNativeMode() || !REXCVAR_GET(gta4_native_pixel_snap_fonts) || !rectangle) {
    __imp__sub_821F1670(ctx, base);
    return;
  }

  uint32_t width = LoadU32(base, kPrimaryVideoWidthGlobal);
  uint32_t height = LoadU32(base, kPrimaryVideoHeightGlobal);
  if (!width || !height) {
    width = LoadU32(base, kSecondaryVideoWidthGlobal);
    height = LoadU32(base, kSecondaryVideoHeightGlobal);
  }
  if (!width || !height) {
    __imp__sub_821F1670(ctx, base);
    return;
  }

  constexpr std::array<uint32_t, 4> kCoordinateOffsets = {0, 4, 8, 12};
  std::array<uint32_t, 4> original{};
  std::array<uint32_t, 4> snapped{};
  for (size_t index = 0; index < kCoordinateOffsets.size(); ++index) {
    const uint32_t offset = kCoordinateOffsets[index];
    original[index] = LoadU32(base, rectangle + offset);
    const uint32_t extent = (index & 1) == 0 ? width : height;
    StoreF32(base, rectangle + offset,
             SnapFontCoordinate(std::bit_cast<float>(original[index]), extent));
    snapped[index] = LoadU32(base, rectangle + offset);
  }

  __imp__sub_821F1670(ctx, base);

  if (rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace) &&
      g_vector_font_rectangle_trace_count.load(std::memory_order_relaxed) < 32 &&
      REXCVAR_QUERY(bool, gta4_trace_vector_fonts)) {
    const uint64_t trace = ++g_vector_font_rectangle_trace_count;
    if (trace <= 32) {
      REXLOG_INFO(
          "gta4-native-font-debug: rectangle #{} object={:08X} lr={:08X} extent={}x{} "
          "input={:08X},{:08X},{:08X},{:08X} snapped={:08X},{:08X},{:08X},{:08X} "
          "retail-output={:08X},{:08X},{:08X},{:08X}",
          trace, rectangle, uint32_t(ctx.lr), width, height, original[0], original[1], original[2],
          original[3], snapped[0], snapped[1], snapped[2], snapped[3], LoadU32(base, rectangle),
          LoadU32(base, rectangle + 4), LoadU32(base, rectangle + 8),
          LoadU32(base, rectangle + 12));
    }
  }

  for (size_t index = 0; index < kCoordinateOffsets.size(); ++index) {
    StoreU32(base, rectangle + kCoordinateOffsets[index], original[index]);
  }
}

extern "C" void sub_82270A08(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode() || ctx.r3.u32 != kOriginalShadowMapBaseSize) {
    __imp__sub_82270A08(ctx, base);
    return;
  }

  const uint32_t configured_base_size = REXCVAR_GET(gta4_shadow_map_base_size);
  uint32_t effective_base_size = configured_base_size;
  DeviceCapabilitiesResult capabilities{};
  if (QueryNativeDeviceCapabilities(capabilities)) {
    const uint32_t maximum_base_size =
        capabilities.max_image_dimension_2d / kPointShadowCacheBaseMultiplier;
    effective_base_size = std::min(effective_base_size, maximum_base_size);
    effective_base_size = std::max(effective_base_size, kOriginalShadowMapBaseSize);
  } else {
    effective_base_size = kOriginalShadowMapBaseSize;
    REXLOG_WARN(
        "gta4-native-quality: unable to query Vulkan image limits; using stock shadow base {}",
        effective_base_size);
  }
  ctx.r3.u32 = effective_base_size;

  static std::atomic<uint64_t> override_count{0};
  const uint64_t override = NextNativeHookDiagnosticCall(override_count);
  if (ShouldLogNativeHookCall(override)) {
    REXLOG_INFO(
        "gta4-native-quality: shadow map base #{} stock={} configured={} effective={} "
        "maxImageDimension2D={}",
        override, kOriginalShadowMapBaseSize, configured_base_size, effective_base_size,
        capabilities.max_image_dimension_2d);
  }

  __imp__sub_82270A08(ctx, base);
  ApplyShadowDistanceScale(base);
}

extern "C" void sub_824F3418(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode() || !REXCVAR_GET(gta4_force_highest_lod) || !ctx.r4.u32) {
    __imp__sub_824F3418(ctx, base);
    return;
  }

  const bool highest_lod_resident = LoadU32(base, ctx.r4.u32 + kHighestLodDrawableOffset) != 0;
  if (!highest_lod_resident) {
    __imp__sub_824F3418(ctx, base);
    static std::atomic<uint64_t> fallback_count{0};
    const uint64_t fallback = NextNativeHookDiagnosticCall(fallback_count);
    if (ShouldLogNativeHookCall(fallback)) {
      REXLOG_INFO(
          "gta4-native-quality: highest LOD unavailable #{} drawable={:08X}; "
          "preserving the game's resident fallback",
          fallback, ctx.r4.u32);
    }
    return;
  }

  // Retail's FORCE_HIGH_LOD branch writes this exact result, but the original
  // selector checks the middle-LOD pointer before it consults that flag. Write
  // the forced result directly so a resident LOD0 is selected even when the
  // middle slot is absent, without mutating the script-owned global.
  StoreU32(base, ctx.r5.u32, 0);
  StoreU32(base, ctx.r6.u32, 0);
  StoreU32(base, ctx.r7.u32, LoadU32(base, kDefaultLodBlendGlobal));

  static std::atomic<uint64_t> forced_count{0};
  const uint64_t forced = NextNativeHookDiagnosticCall(forced_count);
  if (ShouldLogNativeHookCall(forced)) {
    REXLOG_INFO("gta4-native-quality: selected highest resident LOD #{} drawable={:08X}", forced,
                ctx.r4.u32);
  }
}

// Complete local lifts keep the stock 300-unit remapping boundary in step
// with the distance input. No shared guest constant is modified.
#include "gta4_draw_distance_guest.inc"

extern "C" void sub_821DFFE8(PPCContext& ctx, uint8_t* base) {
  const double configured_scale = REXCVAR_GET(gta4_draw_distance_scale);
  if (!IsNativeMode()) {
    __imp__sub_821DFFE8(ctx, base);
    return;
  }

  const float effective_scale = gta4::draw_distance::ResolveEngineScale(configured_scale);
  StoreU32(base, kDistanceScaleInputGlobal, std::bit_cast<uint32_t>(effective_scale));
  __imp__sub_821DFFE8(ctx, base);

  static std::atomic<uint64_t> override_count{0};
  const uint64_t override = NextNativeHookDiagnosticCall(override_count);
  if (ShouldLogNativeHookCall(override)) {
    REXLOG_INFO("gta4-native-quality: draw distance #{} configured={} engine-input={} published={}",
                override, configured_scale, effective_scale,
                std::bit_cast<float>(LoadU32(base, kDistanceScaleOutputGlobal)));
  }
}

extern "C" void sub_8247E4C0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_8247E4C0(ctx, base);
    return;
  }

  const uint32_t configured_limit = REXCVAR_GET(gta4_drawable_reference_limit);
  ctx.r4.u32 = configured_limit;

  static std::atomic<uint64_t> override_count{0};
  const uint64_t override = NextNativeHookDiagnosticCall(override_count);
  if (ShouldLogNativeHookCall(override)) {
    REXLOG_INFO("gta4-native-quality: drawable reference limit #{} {} -> {}", override,
                kOriginalDrawableReferenceLimit, configured_limit);
  }

  __imp__sub_8247E3B8(ctx, base);
}

extern "C" void sub_828C01E0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_828C01E0(ctx, base);
    return;
  }

  if (g_active_native_capture.active) {
    REXLOG_WARN("gta4-native-cache: replacing unfinished build object={:08X} commands={}",
                g_active_native_capture.build_object, g_active_native_capture.commands.size());
  }
  g_active_native_capture = {};
  g_active_native_capture.active = true;
  g_active_native_capture.base = base;
  g_active_native_capture.build_object = ctx.r3.u32;
  __imp__sub_828C01E0(ctx, base);
}

extern "C" void sub_828BF880(PPCContext& ctx, uint8_t* base) {
  if (IsNativeMode() && g_active_native_capture.active) {
    g_active_native_capture.selector_mask = ctx.r4.u32;
  }
  __imp__sub_828BF880(ctx, base);
}

extern "C" void sub_828C0338(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode() || !g_active_native_capture.active) {
    __imp__sub_828C0338(ctx, base);
    return;
  }

  const uint32_t output = ctx.r3.u32;
  const uint32_t build_object = g_active_native_capture.build_object;
  __imp__sub_828C0338(ctx, base);

  const uint32_t command_list = output ? LoadU32(base, output) : 0;
  std::vector<CapturedNativeCommand> commands = std::move(g_active_native_capture.commands);
  g_active_native_capture = {};

  if (command_list) {
    const size_t command_count = commands.size();
    PublishCachedNativeCommandList(command_list, std::move(commands));
    static std::atomic<uint64_t> publish_count{0};
    const uint64_t publish = NextNativeHookDiagnosticCall(publish_count);
    if (ShouldLogNativeHookCall(publish)) {
      REXLOG_INFO("gta4-native-cache: publish #{} build={:08X} command-list={:08X} commands={}",
                  publish, build_object, command_list, command_count);
    }
  } else {
    REXLOG_WARN("gta4-native-cache: build={:08X} finalized without command-list; commands={}",
                build_object, commands.size());
  }
}

extern "C" void sub_82A47E28(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A47E28(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  const uint32_t command_list = ctx.r4.u32;
  const uint32_t replay_mask = ctx.r5.u32;
  if (!device || !command_list) {
    return;
  }

  const uint32_t live_fence = LoadU32(base, device + kLiveResourceFenceOffset);
  StoreU32(base, command_list + kResourceFenceOffset, live_fence);
  const uint32_t selector_tree = LoadU32(base, command_list + 112);
  if (selector_tree) {
    InvokeGuest(ctx, base, __imp__sub_82A46EA8, live_fence, selector_tree, replay_mask);
  }

  // Unlike the original GPU-list prefix, native replay has not consumed the
  // inherited CPU changes here. Keep them pending, including restoration from
  // a previous replay. An empty or selector-filtered list must not erase them.
  for (uint32_t word = 0; word < NativeDirtyState{}.words.size(); ++word) {
    const uint32_t dirty_address = device + word * sizeof(uint64_t);
    StoreU64(base, dirty_address,
             LoadU64(base, dirty_address) |
                 ~LoadU64(base, command_list + 64 + word * sizeof(uint64_t)));
  }

  uint64_t selected_count = 0;
  uint64_t submitted_count = 0;
  const bool found = ReplayCachedNativeCommandList(ctx, base, device, command_list, replay_mask,
                                                   selected_count, submitted_count);
  static std::atomic<uint64_t> replay_count{0};
  const uint64_t replay = NextNativeHookDiagnosticCall(replay_count);
  if (ShouldLogNativeHookCall(replay) || !found || selected_count != submitted_count) {
    REXLOG_INFO(
        "gta4-native-cache: replay #{} command-list={:08X} device={:08X} mask={:08X} "
        "found={} selected={} submitted={} capture={}",
        replay, command_list, device, replay_mask, found, selected_count, submitted_count,
        g_active_native_capture.active);
  }
}

extern "C" void CCommandBuffer_Destroy(PPCContext& ctx, uint8_t* base) {
  if (IsNativeMode()) {
    EraseCachedNativeCommandList(ctx.r3.u32);
  }
  __imp__CCommandBuffer_Destroy(ctx, base);
}

extern "C" void sub_82A41520(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A41520(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  StoreU8(base, device + 10941, LoadU8(base, device + 10941) & uint8_t(0xFB));
}

extern "C" void sub_82A416B8(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A416B8(ctx, base);
    return;
  }

  const uint32_t mode = ctx.r4.u32;
  uint32_t behavior = ctx.r6.u32;
  const uint32_t presentation = ctx.r7.u32;
  const uint32_t output = ctx.r8.u32;
  if (output) {
    StoreU32(base, output, 0);
  }

  const uint32_t device = InvokeGuest(ctx, base, D3D_MemAllocAligned, kGuestDeviceSize, 128).r3.u32;
  if (!device) {
    ctx.r3.u32 = kOutOfMemory;
    return;
  }

  if (!InvokeGuest(ctx, base, sub_82A50820, device).r3.u32) {
    FreeNativeDeviceAllocation(ctx, base, device);
    ctx.r3.u32 = kOutOfMemory;
    return;
  }
  InitializeNativeCommandScratch(base, device);

  bool initialized = false;
  if (mode == 2) {
    initialized = InitializeSecondaryCpuState(ctx, base, device);
  } else {
    if (!(behavior & 0x100) && !(behavior & 0x3F000000)) {
      behavior |= 0x0C000000;
    }
    StoreU32(base, device + 22280, behavior);
    initialized = presentation && InitializePrimaryCpuState(ctx, base, device, presentation);
  }

  if (!initialized) {
    FreeNativeDeviceAllocation(ctx, base, device);
    ctx.r3.u32 = kOutOfMemory;
    return;
  }

  if (output) {
    StoreU32(base, output, device);
  }
  DeviceCommand command{{sizeof(DeviceCommand), CommandType::kDeviceCreated}, device, mode};
  SubmitNativeCommand(command);
  if (scene::UsesSceneBackend()) gta4::scene_producer::InitializeResourceBindings(base, device);
  ctx.r3.u32 = 0;
}

extern "C" void sub_82A4F7E0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A4F7E0(ctx, base);
    return;
  }
  ApplyDeviceCpuPrefix(base, ctx.r3.u32);
  if (scene::UsesSceneBackend()) gta4::scene_producer::ShaderDefaultsChanged(base, ctx.r3.u32);
}

extern "C" void sub_82A3BAA8(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3BAA8(ctx, base);
    return;
  }
  StoreAllDirty(base, ctx.r3.u32);
}

extern "C" void sub_82A3F268(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3F268(ctx, base);
    return;
  }
  const uint32_t device = ctx.r3.u32;
  uint32_t value = LoadU32(base, device + 10916);
  value = (value & ~uint32_t(0x3000)) | (std::rotl(ctx.r4.u32, 12) & 0x3000);
  StoreU32(base, device + 10916, value);
}

extern "C" void sub_82A42AC0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A42AC0(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  uint32_t first = ctx.r5.u32;
  uint32_t second = ctx.r6.u32;
  if (!first && !second) {
    first = 64;
    second = 64;
  }

  uint32_t value = 0;
  if (!(ctx.r4.u32 & 1)) {
    second = (second & ~uint32_t(0x7F00)) | (std::rotl(first, 8) & 0x7F00);
    value = LoadU32(base, device + 10920);
    value = (value & ~uint32_t(0x7F0)) | (std::rotl(second, 4) & 0x7F0);
    value = (value & ~uint32_t(0x7F000)) | (std::rotl(second, 4) & 0x7F000);
  }
  StoreU32(base, device + 10920, value);
  ApplyNativeDirtyDefaults(base, device);
}

extern "C" void sub_82A3B540(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3B540(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  const uint32_t rectangle = ctx.r4.u32;
  const int32_t viewport_x =
      TruncateViewportCoordinate(std::bit_cast<float>(LoadU32(base, device + 12640)));
  const int32_t viewport_y =
      TruncateViewportCoordinate(std::bit_cast<float>(LoadU32(base, device + 12644)));
  const int32_t viewport_width =
      TruncateViewportCoordinate(std::bit_cast<float>(LoadU32(base, device + 12648)));
  const int32_t viewport_height =
      TruncateViewportCoordinate(std::bit_cast<float>(LoadU32(base, device + 12652)));

  const int32_t left = int32_t(LoadU32(base, rectangle));
  const int32_t top = int32_t(LoadU32(base, rectangle + 4));
  const int32_t right = int32_t(LoadU32(base, rectangle + 8));
  const int32_t bottom = int32_t(LoadU32(base, rectangle + 12));
  StoreU32(base, device + 12668, uint32_t(left));
  StoreU32(base, device + 12672, uint32_t(top));
  StoreU32(base, device + 12676, uint32_t(right));
  StoreU32(base, device + 12680, uint32_t(bottom));

  int32_t clipped_left = viewport_x;
  int32_t clipped_top = viewport_y;
  int32_t clipped_right = std::bit_cast<int32_t>(uint32_t(viewport_x) + uint32_t(viewport_width));
  int32_t clipped_bottom = std::bit_cast<int32_t>(uint32_t(viewport_y) + uint32_t(viewport_height));
  if (int32_t(LoadU32(base, device + 11848))) {
    clipped_left = std::max(clipped_left, left);
    clipped_top = std::max(clipped_top, top);
    clipped_right = std::min(clipped_right, right);
    clipped_bottom = std::min(clipped_bottom, bottom);
  }

  uint32_t packed_top_left = LoadU32(base, device + 10436);
  packed_top_left = (packed_top_left & 0x8000FFFF) | ((uint32_t(clipped_top) << 16) & 0x7FFF0000);
  packed_top_left = (packed_top_left & 0xFFFF8000) | (uint32_t(clipped_left) & 0x00007FFF);
  uint32_t packed_bottom_right = LoadU32(base, device + 10440);
  packed_bottom_right =
      (packed_bottom_right & 0x8000FFFF) | ((uint32_t(clipped_bottom) << 16) & 0x7FFF0000);
  packed_bottom_right = (packed_bottom_right & 0xFFFF8000) | (uint32_t(clipped_right) & 0x00007FFF);
  StoreU32(base, device + 10436, packed_top_left);
  StoreU32(base, device + 10440, packed_bottom_right);
  if (scene::UsesSceneBackend())
    gta4::scene_producer::RasterChanged(base, device, gta4::scene_producer::RasterGroup::kScissor);
}

extern "C" void sub_82A3BF50(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3BF50(ctx, base);
    return;
  }
  const uint32_t device = ctx.r3.u32;
  const uint32_t index = ctx.r4.u32;
  const uint32_t surface = ctx.r5.u32;
  __imp__sub_82A3BF50(ctx, base);
  if (scene::UsesSceneBackend() && index < kRenderTargetCount) {
    gta4::scene_producer::RecordColorHandle(device, index, LoadU32(base, device + (kRenderTargetBase + index) * sizeof(uint32_t)));
    gta4::scene_producer::RasterChanged(base, device, gta4::scene_producer::RasterGroup::kColor);
  }
  SetRenderTargetCommand command{};
  command.device = device;
  command.index = index;
  command.surface = CaptureSurfaceDescriptor(base, surface);
  SubmitNativeCommand(command);
}

extern "C" void sub_828DA250(PPCContext& ctx, uint8_t* base) {
  scene_postfx::Bind(base,ctx.r3.u32,ctx.r4.u32,ctx.r5.u32,uint32_t(ctx.lr));
  if (!IsNativeMode()) {
    __imp__sub_828DA250(ctx, base);
    return;
  }

  const uint32_t owner = ctx.r3.u32;
  const uint32_t slot = ctx.r4.u32;
  const uint32_t color_wrapper = ctx.r5.u32;
  const uint32_t depth_wrapper = ctx.r6.u32;
  const uint32_t subresource = ctx.r7.u32;
  const bool depth_enabled = ctx.r8.u8 != 0;
  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t color_surface =
      color_wrapper ? LoadU32(base, color_wrapper + kDeferredWrapperSurfaceOffset) : 0;
  const uint32_t depth_surface = depth_wrapper && depth_enabled
                                     ? LoadU32(base, depth_wrapper + kDeferredWrapperSurfaceOffset)
                                     : 0;

  __imp__sub_828DA250(ctx, base);

  if (rex::diagnostics::IsEnabled(rex::diagnostics::Category::kGuestHooks) && slot == 0 &&
      (depth_wrapper != g_last_title_depth_wrapper ||
       depth_surface != g_last_title_depth_surface)) {
    static std::atomic<uint64_t> transition_count{0};
    const uint64_t transition = NextNativeHookDiagnosticCall(transition_count);
    REXLOG_INFO(
        "gta4-native-architecture: point=title-target-bind transition={} caller={:08X} "
        "owner={:08X} slot={} color-wrapper={:08X} color-role={} color-surface={:08X} "
        "depth-enabled={} depth-wrapper={:08X} depth-role={} depth-surface={:08X} "
        "subresource={} retained-depth-wrapper={:08X}",
        transition, caller, owner, slot, color_wrapper,
        IdentifyDeferredWrapperRole(base, color_wrapper), color_surface, depth_enabled,
        depth_wrapper, IdentifyDeferredWrapperRole(base, depth_wrapper), depth_surface, subresource,
        LoadU32(base, owner + 56));
    g_last_title_depth_wrapper = depth_wrapper;
    g_last_title_depth_surface = depth_surface;
  }
}

extern "C" void sub_82A3C2B8(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3C2B8(ctx, base);
    return;
  }
  const uint32_t device = ctx.r3.u32;
  const uint32_t surface = ctx.r4.u32;
  __imp__sub_82A3C2B8(ctx, base);
  if (scene::UsesSceneBackend()) {
    gta4::scene_producer::RecordDepthHandle(device, LoadU32(base, device + kDepthStencilOffset));
    gta4::scene_producer::RasterChanged(base, device, gta4::scene_producer::RasterGroup::kDepth);
  }
  SetDepthStencilCommand command{};
  command.device = device;
  command.surface = CaptureSurfaceDescriptor(base, surface);
  command.trace_wrapper = surface;
  command.trace_caller = uint32_t(ctx.lr);
  SubmitNativeCommand(command);
}

namespace {
void UpdateStreamBinding(uint8_t* base, uint32_t device, uint32_t stream, uint32_t buffer,
                         uint32_t offset, uint32_t stride, uint64_t dirty_mask) {
  if (buffer) {
    const uint32_t resource_address = LoadU32(base, buffer + 24) + offset;
    const uint32_t full_resource_size = LoadU32(base, buffer + 28) & kResourceSizeMask;
    const uint32_t resource_size = offset < full_resource_size ? full_resource_size - offset : 0;
    StoreU32(base, device + kStreamSizeBase - stream * 8, resource_size);
    StoreU32(base, device + kStreamFetchBase - stream * 8,
             EncodeNativeFetchAddress(resource_address));
    StoreU64(base, device + 24, LoadU64(base, device + 24) | dirty_mask);
  }

  const uint32_t slot = device + kStreamBufferBase + stream * 4;
  RetireNativeBoundResource(base, device, LoadU32(base, slot));
  StoreU32(base, slot, buffer);
  const uint32_t stride_words = (stride >> 2) & 0xFF;
  StoreU8(base, device + 12520 + stream, uint8_t(stride_words));
  if (stride_words && stride_words != LoadU8(base, device + 11824 + stream)) {
    StoreU64(base, device + 16, LoadU64(base, device + 16) | uint64_t(0x00080000));
  }
}

void scene_geometry::PublishIndexedGeometry(uint8_t* base, uint32_t device, uint32_t declaration,
                                           uint32_t vertex, uint32_t indices, uint32_t topology,
                                           uint32_t count) {
  if (declaration && declaration != LoadU32(base, kCachedDeclaration)) {
    StoreU32(base, kCachedDeclaration, declaration);
    const uint32_t layout = LoadU32(base, declaration);
    StoreU32(base, device + kVertexDeclarationOffset, layout);
    StoreU64(base, device + 16, LoadU64(base, device + 16) | uint64_t(0x00080000));
    SubmitNativeVertexDeclaration(base, device, layout);
    gta4::scene_producer::BindLayout(device, layout);
  }
  const uint32_t index_buffer = LoadU32(base, indices + 12);
  RetireNativeBoundResource(base, device, LoadU32(base, device + kIndexBufferOffset));
  StoreU32(base, device + kIndexBufferOffset, index_buffer);
  const uint32_t stream = LoadU32(base, vertex + 28);
  const uint32_t stride = LoadU32(base, vertex + 12);
  StoreU32(base, kCachedStreamWrapper, vertex);
  UpdateStreamBinding(base, device, 0, stream, 0, stride, 1);
  const gta4::scene_producer::IndexedMesh mesh{{stream, 0, stride}, index_buffer};

  scene::PrimitiveInput primitive;
  primitive.source = scene::PrimitiveInput::Source::kIndexed;
  primitive.count = count;
  primitive.topology = topology;
  primitive.restart = (LoadU32(base, device + 10568) & uint32_t(1u << 21)) != 0;
  primitive.restart_index = LoadU32(base, device + 10444) & 0x00FFFFFF;
  ConsumeNativeDrawDirtyState(base, device);
  temporal_host::Draw(base, device);
  gta4::scene_producer::DrawMesh(base, device, mesh, primitive, GetNativeLightingContext());
}
}  // namespace

namespace {
bool PublishPrimitiveRange(PPCContext& ctx, uint8_t* base, bool indexed) {
  if (!scene::UsesSceneBackend() || g_active_native_capture.active ||
      PhoneCaptureActive() || TvDetailActive()) return false;

  // RAGE range entry points take a title primitive type, first element, and
  // element count. The retail primitive counter also handles incomplete lists.
  const uint32_t topology = LoadU32(base, scene_geometry::kPrimitiveTable +
                                             ctx.r3.u32 * sizeof(uint32_t));
  const uint32_t first = ctx.r4.u32;
  const auto count = InvokeGuest(ctx, base, sub_828BFCC0, ctx.r3.u32, ctx.r5.u32).r3.u32;
  constexpr uint32_t kTopologyRanges = 0x820B8DC0;
  const uint32_t range = kTopologyRanges + topology * 2 * sizeof(uint32_t);
  scene::PrimitiveInput primitive;
  primitive.first = first;
  primitive.topology = topology;
  primitive.count = count * LoadU32(base, range) + LoadU32(base, range + sizeof(uint32_t));
  const uint32_t device = LoadU32(base, scene_geometry::kDevice);
  if (indexed) {
    primitive.source = scene::PrimitiveInput::Source::kIndexed;
    primitive.restart = (LoadU32(base, device + 10568) & uint32_t(1u << 21)) != 0;
    primitive.restart_index = LoadU32(base, device + 10444) & 0x00FFFFFF;
  }
  ConsumeNativeDrawDirtyState(base, device);
  temporal_host::Draw(base, device);
  gta4::scene_producer::Draw(base, device, primitive, GetNativeLightingContext(),
                             gta4::scene_producer::DrawOwner::kRange);
  ctx.r3.u64 = device;
  return true;
}
}  // namespace

extern "C" void sub_828BFD68(PPCContext& ctx, uint8_t* base) {
  if (!PublishPrimitiveRange(ctx, base, true)) __imp__sub_828BFD68(ctx, base);
}

extern "C" void sub_828BFDD8(PPCContext& ctx, uint8_t* base) {
  if (!PublishPrimitiveRange(ctx, base, false)) __imp__sub_828BFDD8(ctx, base);
}

extern "C" void sub_82A3B690(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3B690(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  LogKnownOffscreenTransformBoundary("offscreen-boundary-vertex-stream", ctx, base, ctx.r5.u32,
                                     device);
  const uint32_t stream = ctx.r4.u32;
  const uint32_t buffer = ctx.r5.u32;
  const uint32_t offset = ctx.r6.u32;
  const uint32_t stride = ctx.r7.u32;
  const uint64_t dirty_mask = ctx.r8.u64;
  if (stream >= kVertexStreamCount) {
    return;
  }

  UpdateStreamBinding(base, device, stream, buffer, offset, stride, dirty_mask);

  if (scene::UsesSceneBackend()) {
    if (!g_active_native_capture.active) {
      gta4::scene_producer::BindStream(device,stream,buffer,offset,stride);
      return;
    }
    gta4::scene_producer::RecordStreamHandle(device,stream,buffer);
  }
  SetVertexStreamCommand command{};
  command.device = device;
  command.stream = stream;
  command.buffer = buffer;
  command.offset = offset;
  command.stride = stride;
  command.stride_words = (stride >> 2) & 0xFF;
  SubmitNativeCommand(command);
}

extern "C" void sub_82A3B7B0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3B7B0(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  LogKnownOffscreenTransformBoundary("offscreen-boundary-index-buffer", ctx, base, ctx.r4.u32,
                                     device);
  const uint32_t buffer = ctx.r4.u32;
  const uint32_t slot = device + kIndexBufferOffset;
  RetireNativeBoundResource(base, device, LoadU32(base, slot));
  StoreU32(base, slot, buffer);

  if (scene::UsesSceneBackend()) {
    if (!g_active_native_capture.active) {
      gta4::scene_producer::BindIndices(device,buffer);
      return;
    }
    gta4::scene_producer::RecordIndexHandle(device,buffer);
  }
  SetIndexBufferCommand command{};
  command.device = device;
  command.buffer = buffer;
  SubmitNativeCommand(command);
}

extern "C" void sub_82A44168(PPCContext& ctx, uint8_t* base) {
  const uint32_t texture = ctx.r3.u32;
  if (IsNativeMode() && texture && ctx.r8.u32 == 0) {
    TextureLockCommand command;
    command.texture = texture;
    command.array_index = ctx.r4.u32;
    command.level = ctx.r5.u32;
    command.flags = ctx.r8.u32;
    command.dimension = TextureLockDimension::k2D;
    TextureLockResult result{};
    ExecuteNativeCommand(command, result);
  }
  __imp__sub_82A44168(ctx, base);
}

extern "C" void sub_82A441F8(PPCContext& ctx, uint8_t* base) {
  const uint32_t texture = ctx.r3.u32;
  if (IsNativeMode() && texture && ctx.r7.u32 == 0) {
    TextureLockCommand command;
    command.texture = texture;
    command.array_index = 0;
    command.level = ctx.r4.u32;
    command.flags = ctx.r7.u32;
    command.dimension = TextureLockDimension::k3D;
    TextureLockResult result{};
    ExecuteNativeCommand(command, result);
  }
  __imp__sub_82A441F8(ctx, base);
}

extern "C" void D3DResource_Release(PPCContext& ctx, uint8_t* base) {
  const bool native_mode = IsNativeMode();
  const uint32_t resource = ctx.r3.u32;
  __imp__D3DResource_Release(ctx, base);

  // The generated implementation returns zero only after the guest reference
  // count reaches zero and the resource destructor has run. Notify the native
  // renderer at that exact ownership boundary. Previously its handle caches
  // retained the final shared_ptr forever, which also kept the corresponding
  // MoltenVK image and device memory alive.
  if (native_mode && resource && ctx.r3.u32 == 0) {
    {
      std::lock_guard lock(g_native_resource_lock_mutex);
      g_native_resource_locks.erase(resource);
    }
    ReleaseResourceCommand command;
    command.resource = resource;
    SubmitNativeCommand(command);
  }
}

extern "C" void sub_82A4A3C8(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A4A3C8(ctx, base);
    return;
  }

  const uint32_t resource = ctx.r3.u32;
  if (!resource) {
    ctx.r3.u32 = 0;
    return;
  }
  const uint32_t secondary_selector = ctx.r5.u32;
  const uint32_t primary_base = ctx.r6.u32;
  const uint32_t secondary_base = ctx.r7.u32;
  const uint32_t pointer = ctx.r8.u32;
  const uint32_t size = ctx.r9.u32;
  const uint32_t flags = ctx.r10.u32;
  const uint32_t range_base = secondary_selector && secondary_base ? secondary_base : primary_base;

  UpdateGuestDirtyRange(base, resource, secondary_selector, primary_base, secondary_base, pointer,
                        size, flags);
  RecordNativeResourceLock(resource, range_base, pointer, size, flags, ctx.lr);
  UpdateResourceLockCount(base, resource, 256);

  if (flags & 0x10u) {
    const uint32_t page = std::rotl(pointer, 12) & 0xFFFu;
    const uint32_t bank = (page + 512u) & 0x1000u;
    ctx.r3.u32 = bank + (pointer & 0x1FFFFFFFu) - 0x40000000u;
  } else {
    ctx.r3.u32 = pointer;
  }
}

extern "C" void sub_82A4A600(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A4A600(ctx, base);
    return;
  }

  const uint32_t resource = ctx.r3.u32;
  if (!resource) {
    return;
  }
  const uint32_t previous = UpdateResourceLockCount(base, resource, -256);
  const bool outermost = (previous & 0xF00) == 0x100;
  const NativeResourceLockState lock_state = ConsumeNativeResourceLock(resource, outermost);
  if (outermost) {
    if (LoadU32(base, resource + 20) != 0xFFFF0000) {
      StoreU32(base, resource + 20, 0xFFFF0000);
    }
    if (ctx.r5.u32 && LoadU32(base, resource + 24) != 0xFFFF0000) {
      StoreU32(base, resource + 24, 0xFFFF0000);
    }
  }

  if (outermost) {
    if (lock_state.guest_write) gta4::scene_resources::PublishResourceWrite(resource);
    ResourceUnlockCommand command;
    command.resource = resource;
    command.access = lock_state.guest_write ? ResourceUnlockAccess::kGuestWrite
                                            : ResourceUnlockAccess::kNoDirtyUpdate;
    command.flags = lock_state.flags;
    command.range_offset = lock_state.minimum_offset == UINT32_MAX ? 0 : lock_state.minimum_offset;
    command.range_length = lock_state.maximum_end >= command.range_offset
                               ? lock_state.maximum_end - command.range_offset
                               : 0;
    command.lock_caller = lock_state.lock_caller;
    command.unlock_caller = ctx.lr;
    SubmitNativeCommand(command);
  }
}

extern "C" void sub_828E0048(PPCContext& ctx, uint8_t* base) {
  const uint32_t resource_owner = ctx.r4.u32;
  const uint32_t logical_font_id =
      IsNativeMode() ? IdentifyVectorFontOwner(base, resource_owner) : 0;
  ScopedVectorFontBinding binding(logical_font_id, resource_owner, ctx.r3.u32);

  if (rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace) && logical_font_id &&
      g_vector_font_owner_trace_count.load(std::memory_order_relaxed) < 64 &&
      REXCVAR_QUERY(bool, gta4_trace_vector_fonts)) {
    const uint64_t trace = ++g_vector_font_owner_trace_count;
    if (trace <= 64) {
      REXLOG_INFO(
          "gta4-native-font-debug: owner-bind #{} font={} outer-stage={} owner={:08X} "
          "lr={:08X} live-slots=font1:{:08X},font3:{:08X},font2:{:08X}",
          trace, logical_font_id, ctx.r3.u32, resource_owner, uint32_t(ctx.lr),
          LoadU32(base, kVectorFontOwnerBindings[0].owner_slot),
          LoadU32(base, kVectorFontOwnerBindings[1].owner_slot),
          LoadU32(base, kVectorFontOwnerBindings[2].owner_slot));
    }
  }

  if (scene::UsesSceneBackend()) scene_materials::BindTextureOwner(ctx, base);
  else __imp__sub_828E0048(ctx, base);
}

extern "C" void sub_82A44B78(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A44B78(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  const uint32_t stage = ctx.r4.u32;
  const uint32_t texture = ctx.r5.u32;
  const uint64_t dirty_mask = ctx.r6.u64;
  if (stage >= kTextureStageCount) {
    return;
  }

  const uint32_t slot = device + kTextureHandleBase + stage * 4;
  const uint32_t previous = LoadU32(base, slot);
  std::array<uint32_t, 6> source_descriptor{};
  std::array<uint32_t, 6> final_fetch{};
  if (texture) {
    const uint32_t fetch = device + kTextureFetchBase + stage * 24;
    for (size_t index = 0; index < source_descriptor.size(); ++index) {
      source_descriptor[index] = LoadU32(base, texture + 28 + uint32_t(index) * 4);
    }
    uint32_t word0 = source_descriptor[0];
    uint32_t word4 = EncodeNativeFetchAddress(source_descriptor[1]);
    const uint32_t word8 = source_descriptor[2];
    uint32_t word12 = source_descriptor[3];
    uint32_t word16 = source_descriptor[4];
    uint32_t word20 = EncodeNativeFetchAddress(source_descriptor[5]);
    word0 = (word0 & 0xFFC003FF) | (LoadU32(base, fetch) & 0x003FFC00);
    word4 = (word4 & 0xFFFFF7FF) | (LoadU32(base, fetch + 4) & 0x00000800);
    word12 = (word12 & 0x8007FFFF) | (LoadU32(base, fetch + 12) & 0x7FF80000);
    word16 = (word16 & 0x000003FC) | (LoadU32(base, fetch + 16) & 0xFFFFFC03);

    uint32_t lower_mip = std::rotl(LoadU32(base, texture + 44), 30) & 0xF;
    lower_mip = std::max<uint32_t>(lower_mip, LoadU8(base, device + 11942 + stage));
    word16 = (word16 & 0xFFFFFFC3) | ((lower_mip << 2) & 0x3C);
    uint32_t upper_mip = std::rotl(LoadU32(base, texture + 44), 26) & 0xF;
    upper_mip = std::min<uint32_t>(upper_mip, LoadU8(base, device + 11968 + stage));
    word16 = (word16 & 0xFFFFFC3F) | ((upper_mip << 6) & 0x3C0);
    word20 = (word20 & 0xFFFFFE00) | (LoadU32(base, fetch + 20) & 0x000001FF);

    StoreU32(base, fetch, word0);
    StoreU32(base, fetch + 4, word4);
    StoreU32(base, fetch + 8, word8);
    StoreU32(base, fetch + 12, word12);
    StoreU32(base, fetch + 16, word16);
    StoreU32(base, fetch + 20, word20);
    final_fetch = {word0, word4, word8, word12, word16, word20};
    StoreU64(base, device + 24, LoadU64(base, device + 24) | dirty_mask);
  }

  if (rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace) && g_vector_font_id &&
      g_vector_font_texture_trace_count.load(std::memory_order_relaxed) < 64 &&
      REXCVAR_QUERY(bool, gta4_trace_vector_fonts)) {
    const uint64_t trace = ++g_vector_font_texture_trace_count;
    if (trace <= 64) {
      REXLOG_INFO(
          "gta4-native-font-debug: texture-bind #{} font={} owner={:08X} "
          "outer-stage={} device={:08X} stage={} texture={:08X} previous={:08X} "
          "descriptor={:08X},{:08X},{:08X},{:08X},{:08X},{:08X} "
          "fetch={:08X},{:08X},{:08X},{:08X},{:08X},{:08X} dirty={:016X}",
          trace, g_vector_font_id, g_vector_font_owner, g_vector_font_outer_stage, device, stage,
          texture, previous, source_descriptor[0], source_descriptor[1], source_descriptor[2],
          source_descriptor[3], source_descriptor[4], source_descriptor[5], final_fetch[0],
          final_fetch[1], final_fetch[2], final_fetch[3], final_fetch[4], final_fetch[5],
          dirty_mask);
    }
  }

  StoreU32(base, slot, texture);
  if (scene::UsesSceneBackend()) gta4::scene_producer::RecordTextureBinding(base, device, stage, texture);
  RetireNativeBoundResource(base, device, previous);
  SetTextureCommand command{};
  command.device = device;
  command.stage = stage;
  command.texture = texture;
  command.vector_font_id = g_vector_font_id;
  GTA4_FontSelectionTraceBinding(g_vector_font_id, g_vector_font_owner, texture, stage);
  SubmitNativeCommand(command);
}

extern "C" void sub_82A46FB0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A46FB0(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  const uint32_t scratch = LoadU32(base, device + 16712);
  if (!scratch) {
    ctx.r3.u32 = 0;
    return;
  }
  StoreU32(base, device + kCommandScratchWriteOffset, scratch);
  StoreU32(base, device + kCommandScratchEndOffset, scratch + kCommandScratchSize);
  ctx.r3.u32 = scratch;
}

extern "C" void sub_82A424A8(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A424A8(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  const uint32_t shader = ctx.r4.u32;
  ApplyNativeShaderState(ctx, base, __imp__sub_82A424A8);
  TrackNativeShaderBinding(device, ShaderStage::kPixel, shader);
  if (rex::graphics::gta4_native::scene::UsesSceneBackend() && !g_active_native_capture.active) {gta4::scene_producer::BindProgram(device,false,shader);return;}
  SetShaderCommand command{
      {sizeof(SetShaderCommand), CommandType::kSetPixelShader}, device, shader};
  SubmitNativeCommand(command);
}

extern "C" void sub_82A42BA8(PPCContext& ctx, uint8_t* base) {
  RegisterNativeShader(ctx, base, __imp__sub_82A42BA8, ShaderStage::kPixel);
}

extern "C" void sub_82A42CB8(PPCContext& ctx, uint8_t* base) {
  RegisterNativeShader(ctx, base, __imp__sub_82A42CB8, ShaderStage::kVertex);
}

extern "C" void sub_82A42760(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A42760(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  LogKnownOffscreenTransformBoundary("offscreen-boundary-vertex-shader", ctx, base, ctx.r4.u32,
                                     device);
  const uint32_t shader = ctx.r4.u32;
  ApplyNativeShaderState(ctx, base, __imp__sub_82A42760);
  TrackNativeShaderBinding(device, ShaderStage::kVertex, shader);
  if (rex::graphics::gta4_native::scene::UsesSceneBackend() && !g_active_native_capture.active) {gta4::scene_producer::BindProgram(device,true,shader);return;}
  SetShaderCommand command{
      {sizeof(SetShaderCommand), CommandType::kSetVertexShader}, device, shader};
  SubmitNativeCommand(command);
}

extern "C" void sub_82A42930(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A42930(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  LogKnownOffscreenTransformBoundary("offscreen-boundary-vertex-declaration", ctx, base, ctx.r4.u32,
                                     device);
  const uint32_t declaration = ctx.r4.u32;
  StoreU32(base, device + kVertexDeclarationOffset, declaration);
  StoreU64(base, device + 16, LoadU64(base, device + 16) | uint64_t(0x00080000));

  SubmitNativeVertexDeclaration(base, device, declaration);

  if (rex::graphics::gta4_native::scene::UsesSceneBackend() && !g_active_native_capture.active) {gta4::scene_producer::BindLayout(device,declaration);return;}
  SetVertexDeclarationCommand command{};
  command.device = device;
  command.declaration = declaration;
  SubmitNativeCommand(command);
}

extern "C" void sub_82A3A890(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3A890(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  const uint32_t declaration = ctx.r4.u32;
  StoreU32(base, device + kLegacyVertexDeclarationOffset, declaration);
  StoreU64(base, device + 16, LoadU64(base, device + 16) | uint64_t(0x4000000000));

  SubmitNativeVertexDeclaration(base, device, declaration);
  if (rex::graphics::gta4_native::scene::UsesSceneBackend() && !g_active_native_capture.active) {gta4::scene_producer::BindLayout(device,declaration);return;}
  SetVertexDeclarationCommand command{};
  command.device = device;
  command.declaration = declaration;
  SubmitNativeCommand(command);
}

static uint32_t BeginInlineVertices(PPCContext& ctx, uint8_t* base, uint32_t device,
                                    uint32_t primitive_type, uint32_t vertex_count, uint32_t stride) {
  if (g_pending_draw_primitive_up.vertex_data) {
    FreeAlignedGuestAllocation(ctx, base, g_pending_draw_primitive_up.vertex_data);
    g_pending_draw_primitive_up = {};
  }

  const uint64_t vertex_data_size_64 = uint64_t(vertex_count) * uint64_t(stride);
  if (!vertex_data_size_64 || vertex_data_size_64 > UINT32_MAX) {
    return 0;
  }
  const uint32_t vertex_data_size = uint32_t(vertex_data_size_64);
  const uint32_t vertex_data =
      InvokeGuest(ctx, base, D3D_MemAllocAligned, vertex_data_size, 16).r3.u32;
  if (!vertex_data) {
    return 0;
  }

  const NativeDirtyState dirty_state = ConsumeNativeDrawDirtyState(base, device);
  StoreU32(base, device + kUpCommandWriteOffset, LoadU32(base, device + 48));
  StoreU32(base, device + kUpVertexDataOffset, vertex_data);
  StoreU32(base, device + kUpVertexWordCountOffset, vertex_data_size >> 2);
  g_pending_draw_primitive_up.device = device;
  g_pending_draw_primitive_up.primitive_type = primitive_type;
  g_pending_draw_primitive_up.vertex_count = vertex_count;
  g_pending_draw_primitive_up.stride = stride;
  g_pending_draw_primitive_up.vertex_data = vertex_data;
  g_pending_draw_primitive_up.vertex_data_size = vertex_data_size;
  g_pending_draw_primitive_up.dirty_state = dirty_state;
  return vertex_data;
}

extern "C" void sub_82A3DAB0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3DAB0(ctx, base);
    return;
  }

  const uint64_t call = g_indexed_draw_invocation_id.fetch_add(1, std::memory_order_relaxed) + 1;
  if (ShouldLogNativeHookCall(call)) {
    REXLOG_INFO(
        "gta4-native-hook: DrawPrimitiveUPBegin #{} lr={:08X} device={:08X} primitive={} "
        "vertices={} stride={}",
        call, ctx.lr, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  }

  ctx.r3.u32 = BeginInlineVertices(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
}

static void PublishSceneInlineVertices(PPCContext& ctx, uint8_t* base, uint32_t device,
                                     gta4::scene_producer::DrawOwner owner, const scene::MaterialDispatch* fullscreen = nullptr) {
  const auto& pending = g_pending_draw_primitive_up;
  scene::PrimitiveInput primitive;
  primitive.source = scene::PrimitiveInput::Source::kInline;
  primitive.topology = pending.primitive_type;
  primitive.count = pending.vertex_count;
  primitive.inline_stride = pending.stride;
  primitive.inline_vertices = {base + pending.vertex_data, pending.vertex_data_size};
  ConsumeNativeDrawDirtyState(base, device);
  temporal_host::Draw(base, device);
  gta4::scene_producer::Draw(base, device, primitive, GetNativeLightingContext(), owner, fullscreen);
  FreeAlignedGuestAllocation(ctx, base, pending.vertex_data);
  g_pending_draw_primitive_up = {};
}

#include "gta4_scene_rectangles.inc"

namespace {
constexpr uint32_t kImmediateVertices = 0x831C2D28;
constexpr uint32_t kImmediatePrimitive = 0x831C2D30;
constexpr uint32_t kImmediateCount = 0x831C2D38;
constexpr uint32_t kImmediateCursor = 0x831C2D3C;

bool UsesSceneInlineWriter() {
  return scene::UsesSceneBackend() && !g_active_native_capture.active &&
         !PhoneCaptureActive() && !TvDetailActive();
}

uint32_t BeginRageInline(PPCContext& ctx, uint8_t* base, uint32_t primitive,
                         uint32_t count, uint32_t stride) {
  const uint32_t topology = LoadU32(base, 0x82B0B530u + primitive * uint32_t(sizeof(uint32_t)));
  const uint32_t device = LoadU32(base, scene_geometry::kDevice);
  const uint32_t vertices = BeginInlineVertices(ctx, base, device, topology, count, stride);
  g_pending_draw_primitive_up.rage_inline = vertices != 0;
  return vertices;
}

bool CommitRageInline(PPCContext& ctx, uint8_t* base, const scene::MaterialDispatch* fullscreen = nullptr) {
  const uint32_t device = LoadU32(base, scene_geometry::kDevice);
  const auto& pending = g_pending_draw_primitive_up;
  if (!pending.rage_inline || pending.device != device) return false;
  ctx.r3.u64 = device;
  StoreU32(base, device + 48, LoadU32(base, device + kUpCommandWriteOffset));
  auto owner = gta4::scene_producer::DrawOwner::kImmediate;
  if (fullscreen) owner = fullscreen->kind == scene::PassSource::kProcedure ?
      gta4::scene_producer::DrawOwner::kProcedure : gta4::scene_producer::DrawOwner::kFullscreen;
  PublishSceneInlineVertices(ctx, base, device, owner, fullscreen);
  return true;
}
}

namespace scene_triangles {
// All three renderer methods build 52-byte vertices in a triangle list. The
// batch can be split during a single effect or finished by the enclosing group.
void BeginTriangles(PPCContext& ctx, uint8_t* base) {
  ctx.r3.u32 = BeginInlineVertices(ctx, base, ctx.r3.u32, 4, ctx.r5.u32, 52);
}
void CommitTriangles(PPCContext& ctx, uint8_t* base) {
  const uint32_t device = ctx.r3.u32;
  StoreU32(base, device + 48, LoadU32(base, device + kUpCommandWriteOffset));
  if (g_pending_draw_primitive_up.device == device && g_pending_draw_primitive_up.vertex_data)
    PublishSceneInlineVertices(ctx, base, device, gta4::scene_producer::DrawOwner::kTriangleBatch);
}
#include "gta4_scene_triangle_writers.inc"
}  // namespace scene_triangles

extern "C" void sub_8231FD20(PPCContext& ctx, uint8_t* base) {
  if (UsesSceneInlineWriter()) scene_triangles::DrawTriangles(ctx, base);
  else __imp__sub_8231FD20(ctx, base);
}
extern "C" void sub_8233ED88(PPCContext& ctx, uint8_t* base) {
  if (UsesSceneInlineWriter()) scene_triangles::AppendTriangles(ctx, base);
  else __imp__sub_8233ED88(ctx, base);
}
extern "C" void sub_8233F608(PPCContext& ctx, uint8_t* base) {
  if (UsesSceneInlineWriter()) scene_triangles::DrawTriangleGroups(ctx, base);
  else __imp__sub_8233F608(ctx, base);
}

extern "C" void sub_828BF248(PPCContext& ctx, uint8_t* base) {
  if (!UsesSceneInlineWriter()) { __imp__sub_828BF248(ctx, base); return; }
  ctx.r3.u32 = BeginRageInline(ctx, base, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32);
}

static void SelectImmediateLayout(PPCContext& ctx, uint8_t* base) {
  if (!LoadU32(base, 0x831C3DDC) && !LoadU32(base, 0x831C3DE4)) {
    ctx.r3.u64 = 1;
    ctx.lr = 0x828C2228;
    sub_828C20B0(ctx, base);
    ctx.r3.u64 = ctx.r3.u32 != 0;
    ctx.r4.u64 = 0;
    ctx.lr = 0x828C223C;
    sub_828C00B0(ctx, base);
  }
  ctx.r3.u64 = LoadU32(base, 0x831C2298);
  ctx.lr = 0x828C2248;
  sub_828BF1F8(ctx, base);
}

// RAGE exposes this buffer to multiple vertex writers between begin and end.
// The cursor, primitive and capacity remain guest-visible until commit.
extern "C" void sub_828C21D0(PPCContext& ctx, uint8_t* base) {
  if (!UsesSceneInlineWriter()) {
    __imp__sub_828C21D0(ctx, base);
    return;
  }
  const uint32_t primitive = ctx.r3.u32, count = ctx.r4.u32;
  scene_geometry::GeometryFrame frame(ctx, base);
  ctx.r31.u32 = primitive;
  ctx.r30.u32 = count;
  SelectImmediateLayout(ctx, base);
  ctx.lr = 0x828C2258;
  ctx.r3.u64 = BeginRageInline(ctx, base, primitive, count, 36);
  StoreU32(base, kImmediateVertices, ctx.r3.u32);
  StoreU32(base, kImmediatePrimitive, primitive);
  StoreU32(base, kImmediateCursor, 0);
  StoreU32(base, kImmediateCount, count);
}

static bool VerifyScenePasses() {
  static const bool enabled = [] {
    const char* value = std::getenv("LIBERTY_SCENE_VERIFY_PASSES");
    return value && std::strcmp(value, "1") == 0;
  }();
  return enabled;
}

static void EndImmediate(PPCContext& ctx, uint8_t* base, const scene::MaterialDispatch* fullscreen) {
  // sub_828C2290 advances the guest write pointer after each vertex. The
  // pending allocation retains the original address needed for submission.
  if (LoadU32(base, kImmediateVertices)) {
    if (!fullscreen && VerifyScenePasses()) {
      static thread_local std::unordered_map<uint32_t, uint64_t> calls;
      const auto count = ++calls[uint32_t(ctx.lr)];
      if (std::has_single_bit(count))
        REXLOG_INFO("gta4-scene-immediate: caller={:08X} count={} phase={}", uint32_t(ctx.lr), count, gta4::gpu_pass::current.retail_phase);
    }
    const uint32_t stack = ctx.r1.u32;
    StoreU32(base, stack - 8, uint32_t(ctx.lr));
    StoreU64(base, stack - 16, ctx.r31.u64);
    ctx.r1.u32 = stack - 96;
    StoreU32(base, ctx.r1.u32, stack);
    ctx.r31.u64 = kImmediateCount;
    ctx.lr = 0x828C2328;
    if (!CommitRageInline(ctx, base, fullscreen)) sub_828BF270(ctx, base);
    ctx.r1.u32 = stack;
    ctx.r31.u64 = LoadU64(base, stack - 16);
    ctx.lr = LoadU32(base, stack - 8);
    StoreU32(base, kImmediateVertices, 0);
  }
  StoreU32(base, kImmediateCount, 0);
}

extern "C" void sub_828C2300(PPCContext& ctx, uint8_t* base) {
  if (UsesSceneInlineWriter()) EndImmediate(ctx, base, nullptr);
  else __imp__sub_828C2300(ctx, base);
}

#include "gta4_scene_screen_layers.inc"
#include "gta4_scene_procedures.inc"

void gta4::scene_producer::ExecuteRadarCommand(PPCContext& ctx, uint8_t* base) {
  scene_procedures::Execute<0x821BD138>(ctx, base);
}
void gta4::scene_producer::ExecuteRadarSection(PPCContext& ctx, uint8_t* base) {
  scene_procedures::Execute<0x821BD238>(ctx, base);
}

#include "gta4_scene_fullscreen.inc"

void gta4::scene_producer::ExecuteFullscreen(PPCContext& ctx, uint8_t* base) {
  if (!UsesSceneInlineWriter()) return __imp__sub_822CF300(ctx, base);
  scene_fullscreen::Render(ctx,base,[](PPCContext& call,uint8_t* memory,uint32_t postfx,
                                       uint32_t target,uint32_t technique,uint32_t pass) {
    const scene::MaterialDispatch fullscreen{postfx,target,technique,pass,scene::PassSource::kPostProcess};
    EndImmediate(call,memory,&fullscreen);
  });
}

extern "C" void sub_827BEFF0(PPCContext& ctx, uint8_t* base) {
  if (!UsesSceneInlineWriter()) {
    __imp__sub_827BEFF0(ctx, base);
    return;
  }
  scene_materials::GuestFrame frame(ctx, base, 112, 0x827BEFF8, __savegprlr_29, __restgprlr_29);
  ctx.r31.u64 = ctx.r3.u64;
  ctx.r29.u64 = ctx.r4.u64;
  ctx.r30.u64 = ctx.r5.u64;
  if (!ctx.r30.u32) { ctx.r3.u64 = 0; return; }
  if (!LoadU32(base, ctx.r31.u32)) {
    ctx.lr = 0x827BF030;
    sub_827BE6C0(ctx, base);
  }
  ctx.r3.u64 = LoadU32(base, ctx.r31.u32);
  ctx.lr = 0x827BF038;
  sub_828BF1F8(ctx, base);
  ctx.lr = 0x827BF048;
  ctx.r3.u64 = BeginRageInline(ctx, base, ctx.r29.u32, ctx.r30.u32, 16);
  if (ctx.r3.u32) StoreU32(base, ctx.r31.u32 + 4, ctx.r3.u32 + ctx.r30.u32 * 16);
}

namespace {
void BeginInlineGrid(PPCContext& ctx, uint8_t* base, bool strip) {
  const uint32_t stack = ctx.r1.u32;
  StoreU32(base, stack - 8, uint32_t(ctx.lr));
  StoreU64(base, stack - 16, ctx.r31.u64);
  if (strip) StoreU64(base, stack - 24, ctx.r30.u64);
  ctx.r1.u32 = stack - (strip ? 112 : 96);
  StoreU32(base, ctx.r1.u32, stack);
  ctx.r31.u64 = ctx.r3.u64;
  if (strip) ctx.r30.u64 = ctx.r4.u64;
  ctx.r3.u64 = LoadU32(base, 0x8318FF60);
  ctx.lr = strip ? 0x827EF768 : 0x827EF710;
  sub_828BF1F8(ctx, base);
  const uint32_t count = strip ? 2 * (ctx.r30.u32 + 1) * ctx.r31.u32 : 4 * ctx.r31.u32;
  ctx.lr = strip ? 0x827EF780 : 0x827EF720;
  ctx.r3.u64 = BeginRageInline(ctx, base, strip ? 4 : 6, count, 108);
  StoreU32(base, 0x8318FF58, ctx.r3.u32);
  ctx.r1.u32 = stack;
  ctx.lr = LoadU32(base, stack - 8);
  ctx.r31.u64 = LoadU64(base, stack - 16);
  if (strip) ctx.r30.u64 = LoadU64(base, stack - 24);
}
}

extern "C" void sub_827EF6F0(PPCContext& ctx, uint8_t* base) {
  if (UsesSceneInlineWriter()) BeginInlineGrid(ctx, base, false);
  else __imp__sub_827EF6F0(ctx, base);
}

extern "C" void sub_827EF740(PPCContext& ctx, uint8_t* base) {
  if (UsesSceneInlineWriter()) BeginInlineGrid(ctx, base, true);
  else __imp__sub_827EF740(ctx, base);
}

extern "C" void sub_828BF270(PPCContext& ctx, uint8_t* base) {
  if (!UsesSceneInlineWriter() || !CommitRageInline(ctx, base)) __imp__sub_828BF270(ctx, base);
}

extern "C" void sub_82A3DF50(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3DF50(ctx, base);
    return;
  }

  static std::atomic<uint64_t> call_count{0};
  const uint64_t call = NextNativeHookDiagnosticCall(call_count);
  if (ShouldLogNativeHookCall(call)) {
    REXLOG_INFO(
        "gta4-native-hook: DrawPrimitiveUPCommit #{} lr={:08X} device={:08X} "
        "pending-device={:08X} pending-data={:08X}",
        call, ctx.lr, ctx.r3.u32, g_pending_draw_primitive_up.device,
        g_pending_draw_primitive_up.vertex_data);
  }

  const uint32_t device = ctx.r3.u32;
  StoreU32(base, device + 48, LoadU32(base, device + kUpCommandWriteOffset));
  if (g_pending_draw_primitive_up.device != device || !g_pending_draw_primitive_up.vertex_data) {
    return;
  }

  if (rex::graphics::gta4_native::scene::UsesSceneBackend() && !g_active_native_capture.active && !PhoneCaptureActive() && !TvDetailActive()) {
    PublishSceneInlineVertices(ctx, base, device, gta4::scene_producer::DrawOwner::kDevice);
    return;
  }
  DrawPrimitiveUpCommand command{};
  command.device = device;
  ApplyDrawLightingContext(command, GetNativeLightingContext());
  command.primitive_type = g_pending_draw_primitive_up.primitive_type;
  command.vertex_count = g_pending_draw_primitive_up.vertex_count;
  command.stride = g_pending_draw_primitive_up.stride;
  command.vertex_data = g_pending_draw_primitive_up.vertex_data;
  command.vertex_data_size = g_pending_draw_primitive_up.vertex_data_size;
  command.dirty_state = g_pending_draw_primitive_up.dirty_state;
  const NativeDirtyState commit_dirty_state = ConsumeNativeDrawDirtyState(base, device);
  for (size_t index = 0; index < command.dirty_state.words.size(); ++index) {
    command.dirty_state.words[index] |= commit_dirty_state.words[index];
  }
  temporal_host::Draw(base,command.device);
  SubmitNativeCommand(command);
  FreeAlignedGuestAllocation(ctx, base, g_pending_draw_primitive_up.vertex_data);
  g_pending_draw_primitive_up = {};
}

extern "C" void sub_82A3DF60(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3DF60(ctx, base);
    return;
  }

  static std::atomic<uint64_t> call_count{0};
  const uint64_t call = NextNativeHookDiagnosticCall(call_count);
  if (ShouldLogNativeHookCall(call)) {
    REXLOG_INFO(
        "gta4-native-hook: DrawPrimitive #{} lr={:08X} device={:08X} primitive={} "
        "start={} vertices={}",
        call, ctx.lr, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  }

  const uint32_t device = ctx.r3.u32;
  if (rex::graphics::gta4_native::scene::UsesSceneBackend() && !g_active_native_capture.active && !PhoneCaptureActive() && !TvDetailActive()) {
    rex::graphics::gta4_native::scene::PrimitiveInput primitive;
    primitive.topology=ctx.r4.u32;primitive.first=ctx.r5.u32;primitive.count=ctx.r6.u32;
    ConsumeNativeDrawDirtyState(base,device);
    temporal_host::Draw(base,device);
    gta4::scene_producer::Draw(base,device,primitive,GetNativeLightingContext());
    return;
  }
  DrawPrimitiveCommand command{};
  command.device = device;
  ApplyDrawLightingContext(command, GetNativeLightingContext());
  command.primitive_type = ctx.r4.u32;
  command.start_vertex = ctx.r5.u32;
  command.vertex_count = ctx.r6.u32;
  command.dirty_state = ConsumeNativeDrawDirtyState(base, device);
  temporal_host::Draw(base,command.device);
  SubmitNativeCommand(command);
}

bool DirectSceneAttachment() {
  return scene::UsesSceneBackend() && !g_active_native_capture.active &&
         !PhoneCaptureActive() && !TvDetailActive() && !g_fire_context.occurrence;
}

enum class AttachmentSource { kRagePass, kDevice };
struct {
  std::atomic<uint64_t> pass_clears{0}, pass_resolves{0}, device_clears{0}, device_resolves{0},
                        adapter_clears{0}, adapter_resolves{0};
} attachment_counts;

template <class Command>
bool SubmitAttachment(const Command& command, const gta4::scene_producer::AttachmentState* state,
                      AttachmentSource source) {
  if (!state) return SubmitNativeCommand(command);
  const scene::AttachmentPass pass{state->view, command, scene::executing_command, gta4::gpu_pass::current};
  auto* graphics = GetNativeGraphicsSystem();
  const bool accepted = state->view && graphics && graphics->SubmitTitleAttachmentPass(kTitleId, pass);
  GTA4_HelpTraceNativeSubmission(uint32_t(command.header.type), command.device, accepted, false);
  if (accepted) {
    const bool pass_owned = source == AttachmentSource::kRagePass;
    if constexpr (std::is_same_v<Command, ClearCommand>)
      (pass_owned ? attachment_counts.pass_clears : attachment_counts.device_clears).fetch_add(1,std::memory_order_relaxed);
    else {
      (pass_owned ? attachment_counts.pass_resolves : attachment_counts.device_resolves).fetch_add(1,std::memory_order_relaxed);
      if (!pass_owned) {
        static thread_local std::unordered_set<uint32_t> seen;
        if (seen.insert(command.trace_caller).second)
          REXLOG_INFO("gta4-scene-attachment: device resolve caller={:08X} origin={}",command.trace_caller,command.trace_origin);
      }
    }
  }
  if (!accepted) REXLOG_ERROR("gta4-scene-source: attachment rejected type={} device={:08X}",
                              uint32_t(command.header.type), command.device);
  return accepted;
}

void SubmitNativeResolve(AttachmentSource source, uint8_t* base, uint32_t device, uint32_t flags,
                         const ResolveRectangle* source_rectangle, uint32_t destination_texture,
                         const ResolvePoint* destination_point, uint32_t destination_level,
                         uint32_t destination_slice_or_face, const uint32_t* clear_color_bits,
                         double clear_depth, uint32_t clear_stencil, uint32_t parameters,
                         uint32_t trace_origin, uint32_t trace_caller, uint32_t trace_owner,
                         uint32_t trace_source_wrapper = 0) {
  if (source == AttachmentSource::kRagePass && trace_origin == 1) {
    if (g_tv_final_path_active) ++g_tv_final_resolve_count;
    if (trace_caller == kScriptRtResolveCaller && g_tv_watching.load(std::memory_order_relaxed) &&
        (!TvTraceConfig().enabled || destination_texture == TvDetailScriptTexture()) && ConsumeTvEventTraceBudget()) {
      REXLOG_INFO("gta4-tv-script-rt-resolve: session={} final={} movie={} rect={} bink={}:{} "
                  "caller={:08X} device={:08X} flags={:08X} destination={:08X} level={} slice={}",
          g_tv_session_id.load(std::memory_order_relaxed), g_tv_final_sequence,
          g_tv_last_movie_sequence.load(std::memory_order_relaxed), g_tv_last_rect_sequence.load(std::memory_order_relaxed),
          g_tv_last_bink_sequence.load(std::memory_order_relaxed), g_tv_last_bink_result.load(std::memory_order_relaxed),
          trace_caller, device, flags, destination_texture, destination_level, destination_slice_or_face);
    }
  }
  if (!device || !destination_texture) {
    return;
  }

  ResolveCommand command{};
  command.device = device;
  command.flags = flags;
  const uint32_t source_index = flags & 7;
  const bool direct = DirectSceneAttachment();
  gta4::scene_producer::AttachmentState attachment;
  if (direct) {
    attachment = gta4::scene_producer::AttachmentFor(base, device);
    if (attachment.view) {
      if (source_index == 4) command.source = attachment.view->depth;
      else if (source_index < kRenderTargetCount) command.source = attachment.view->colors[source_index];
    }
  } else {
    uint32_t source_surface = 0;
    if (source_index == 4) source_surface = LoadU32(base, device + kDepthStencilOffset);
    else if (source_index < kRenderTargetCount)
      source_surface = LoadU32(base, device + (kRenderTargetBase + source_index) * sizeof(uint32_t));
    command.source = CaptureSurfaceDescriptor(base, source_surface);
  }
  command.flags = NormalizeResolveSampleFlags(command.flags, command.source.sample_type);

  command.source_rectangle_valid = source_rectangle != nullptr;
  if (source_rectangle) {
    command.source_rectangle = *source_rectangle;
  }

  command.destination_texture = destination_texture;
  command.trace_origin = trace_origin;
  command.trace_caller = trace_caller;
  command.trace_owner = trace_owner;
  command.trace_source_wrapper = trace_source_wrapper;
  if (!g_active_native_capture.active) scene_postfx::Apply(command);
  for (uint32_t index = 0; index < 6; ++index) {
    command.destination_fetch[index] =
        LoadU32(base, destination_texture + 28 + index * sizeof(uint32_t));
  }
  if (rex::diagnostics::IsEnabled(rex::diagnostics::Category::kGuestHooks) &&
      (flags & 0x04000000u)) {
    std::fprintf(
        stderr,
        "[ResolveOriginTrace] origin=%s caller=%08X device=%08X flags=%08X "
        "source=%08X/%08X source-size=%ux%u destination=%08X "
        "fetch=%08X,%08X,%08X,%08X,%08X,%08X rect=%u:%d,%d,%d,%d "
        "point=%u:%d,%d level=%u slice=%u\n",
        trace_origin == 1   ? "direct"
        : trace_origin == 2 ? "batch"
        : trace_origin == 3 ? "deferred-full-frame"
                            : "unknown",
        trace_caller, device, flags, command.source.handle, command.source.address,
        command.source.width, command.source.height, destination_texture,
        command.destination_fetch[0], command.destination_fetch[1], command.destination_fetch[2],
        command.destination_fetch[3], command.destination_fetch[4], command.destination_fetch[5],
        unsigned(source_rectangle != nullptr), source_rectangle ? source_rectangle->left : 0,
        source_rectangle ? source_rectangle->top : 0,
        source_rectangle ? source_rectangle->right : 0,
        source_rectangle ? source_rectangle->bottom : 0, unsigned(destination_point != nullptr),
        destination_point ? destination_point->x : 0, destination_point ? destination_point->y : 0,
        destination_level, destination_slice_or_face);
    std::fflush(stderr);
  }
  command.destination_point_valid = destination_point != nullptr;
  if (destination_point) {
    command.destination_point = *destination_point;
  }
  command.destination_level = destination_level;
  command.destination_slice_or_face = destination_slice_or_face;
  if (clear_color_bits) {
    for (uint32_t index = 0; index < 4; ++index) {
      command.clear_color_bits[index] = clear_color_bits[index];
    }
  } else {
    // sub_82A3CC68 loads the same float into all four lanes at 0x82A3CCF8.
    std::fill(std::begin(command.clear_color_bits), std::end(command.clear_color_bits),
              LoadU32(base, kRetailNullClearColorGlobal));
  }
  command.clear_depth_bits = std::bit_cast<uint64_t>(clear_depth);
  command.clear_stencil = clear_stencil;
  command.parameters_valid = parameters != 0;
  if (parameters) {
    command.color_format = LoadU32(base, parameters);
    command.color_exp_bias = int32_t(LoadU32(base, parameters + 4));
    command.depth_format = LoadU32(base, parameters + 8);
  }
  temporal_host::Draw(base,command.device);
  SubmitAttachment(command, direct ? &attachment : nullptr, source);
  RetireNativeBoundResource(base, device, destination_texture);
}

#include "gta4_scene_target_resolve.inc"

extern "C" void sub_828DA540(PPCContext& ctx, uint8_t* base) {
  const uint32_t wrapper = ctx.r3.u32;
  scene_postfx::Resolve(base, wrapper, uint32_t(ctx.lr));
  if (!DirectSceneAttachment())
    return __imp__sub_828DA540(ctx, base);
  const auto pass = scene_target::Evaluate(base, wrapper, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  if (!pass) return;
  SubmitNativeResolve(AttachmentSource::kRagePass, base, pass->device, pass->flags, &pass->extent, pass->texture,
      pass->point ? &*pass->point : nullptr, 0, pass->slice,
      pass->color ? pass->color->data() : nullptr, pass->depth, pass->stencil, 0, 1,
      pass->caller, wrapper);
  ctx.r3.u64 = pass->device;
}

ResolveRectangle LoadResolveRectangle(uint8_t* base, uint32_t address) {
  return {int32_t(LoadU32(base, address)), int32_t(LoadU32(base, address + 4)),
          int32_t(LoadU32(base, address + 8)), int32_t(LoadU32(base, address + 12))};
}

ResolvePoint LoadResolvePoint(uint8_t* base, uint32_t address) {
  return {int32_t(LoadU32(base, address)), int32_t(LoadU32(base, address + 4))};
}

void FinalizeNativeResolveBatchState(uint8_t* base, uint32_t device) {
  uint8_t control_flags = LoadU8(base, device + 10940) & uint8_t(0xDF);
  StoreU8(base, device + 10943, LoadU8(base, device + 10943) & uint8_t(0xCF));

  bool render_targets_compatible = false;
  if (!(control_flags & uint8_t(0x0C)) && !LoadU8(base, device + 12179)) {
    if (control_flags & uint8_t(0x10)) {
      render_targets_compatible = true;
    } else if (control_flags & uint8_t(0x20)) {
      render_targets_compatible = true;
      for (uint32_t index = 0; index < 5; ++index) {
        const uint32_t current = LoadU32(base, device + 12432 + index * sizeof(uint32_t));
        const uint32_t cached = LoadU32(base, device + 12720 + index * sizeof(uint32_t));
        if (current && current != cached) {
          render_targets_compatible = false;
          break;
        }
      }
    }
  }

  control_flags =
      uint8_t((control_flags & uint8_t(0xFE)) | uint8_t(render_targets_compatible ? 1 : 0));
  StoreU8(base, device + 10940, control_flags);
  StoreU32(base, device + 12716, 0);
  StoreU32(base, device + 12708, 0);
  StoreU32(base, device + 12704, 0);
  StoreU32(base, device + 10932, 0);
  StoreU32(base, device + 10936, 0);
  StoreU32(base, device + 12700, UINT32_MAX);
}

extern "C" void sub_82A44850(PPCContext& ctx, uint8_t* base) {
  const uint32_t requested_width = ctx.r3.u32;
  const uint32_t requested_height = ctx.r4.u32;
  const uint32_t return_address = ctx.lr;
  if (!ShouldUseNativeDisplayBacking(ctx, requested_width, requested_height)) {
    __imp__sub_82A44850(ctx, base);
    return;
  }

  ctx.r3.u32 = std::min(requested_width, kNativeBackingWidth);
  ctx.r4.u32 = std::min(requested_height, kNativeBackingHeight);
  __imp__sub_82A44850(ctx, base);
  PatchNativeDisplayResourceDimensions(base, ctx.r3.u32, requested_width, requested_height,
                                       return_address, "texture", true);
}

extern "C" void sub_82A44970(PPCContext& ctx, uint8_t* base) {
  const uint32_t requested_width = ctx.r3.u32;
  const uint32_t requested_height = ctx.r4.u32;
  const uint32_t return_address = ctx.lr;
  if (!ShouldUseNativeDisplayBacking(ctx, requested_width, requested_height)) {
    __imp__sub_82A44970(ctx, base);
    return;
  }

  ctx.r3.u32 = std::min(requested_width, kNativeBackingWidth);
  ctx.r4.u32 = std::min(requested_height, kNativeBackingHeight);
  __imp__sub_82A44970(ctx, base);
  PatchNativeDisplayResourceDimensions(base, ctx.r3.u32, requested_width, requested_height,
                                       return_address, "surface", false);
}

extern "C" void sub_828C0160(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode() || ctx.lr != kVideoGlobalsReadyReturnAddress) {
    __imp__sub_828C0160(ctx, base);
    return;
  }

  const uint32_t requested_width = LoadU32(base, kPrimaryVideoWidthGlobal);
  const uint32_t requested_height = LoadU32(base, kPrimaryVideoHeightGlobal);
  const NativeResolutionOverride resolution =
      GetNativeResolutionOverride(requested_width, requested_height);
  if (resolution.active()) {
    StoreU32(base, kPrimaryVideoWidthGlobal, resolution.width);
    StoreU32(base, kPrimaryVideoHeightGlobal, resolution.height);
    StoreU32(base, kSecondaryVideoWidthGlobal, resolution.width);
    StoreU32(base, kSecondaryVideoHeightGlobal, resolution.height);

    static std::atomic<uint64_t> override_count{0};
    const uint64_t override = NextNativeHookDiagnosticCall(override_count);
    if (ShouldLogNativeHookCall(override)) {
      REXLOG_INFO(
          "gta4-native-resolution: video globals #{} requested={}x{} configured={}x{} "
          "display={}x{} fsr1={} explicit-width={} explicit-height={} automatic-display={}",
          override, requested_width, requested_height, resolution.width, resolution.height,
          resolution.display_width, resolution.display_height, resolution.fsr1_active,
          resolution.override_width && !resolution.automatic_display,
          resolution.override_height && !resolution.automatic_display,
          resolution.automatic_display);
    }
  }

  __imp__sub_828C0160(ctx, base);
}

extern "C" void sub_824F4730(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode() || !ctx.r3.u32 || ctx.lr != kDeferredResolutionSetupReturnAddress) {
    __imp__sub_824F4730(ctx, base);
    return;
  }

  const uint32_t mode = ctx.r3.u32;
  const uint32_t setup_caller = ctx.lr;
  static std::atomic<uint64_t> alias_trace_setup_count{0};
  const uint64_t alias_trace_setup =
      IsNativeLightProvenanceTraceEnabled()
          ? alias_trace_setup_count.fetch_add(1, std::memory_order_relaxed) + 1
          : 0;
  const uint32_t requested_width = ctx.r4.u32;
  const uint32_t requested_height = ctx.r5.u32;
  const NativeResolutionOverride resolution =
      GetNativeResolutionOverride(requested_width, requested_height);

  // Build the guest-owned wrappers and allocation identities at the API-valid
  // minimum. The generated setup otherwise allocates a page for every 32x32
  // block of the host resolution (30,081,024 bytes at 3456x2160) from the
  // 512 MiB physical heap. No deferred backing pixels are read in native mode;
  // the host Vulkan images are sized from the descriptors patched below.
  const uint32_t construction_width = kNativeBackingWidth;
  const uint32_t construction_height = kNativeBackingHeight;
  const uint32_t previous_target_width = g_native_deferred_target_width;
  const uint32_t previous_target_height = g_native_deferred_target_height;
  g_native_deferred_target_width = resolution.width;
  g_native_deferred_target_height = resolution.height;
  ctx.r4.u32 = construction_width;
  ctx.r5.u32 = construction_height;
  __imp__sub_824F4730(ctx, base);
  g_native_deferred_target_width = previous_target_width;
  g_native_deferred_target_height = previous_target_height;

  TraceNativePackedDepthAliasSetup(base, alias_trace_setup, "before-native-resize", setup_caller,
                                  mode, resolution.width, resolution.height);
  StoreU32(base, kDeferredWidthGlobal, resolution.width);
  StoreU32(base, kDeferredHeightGlobal, resolution.height);

  uint32_t patched_full_size_wrappers = 0;
  for (uint32_t wrapper_global : kDeferredFullSizeWrapperGlobals) {
    const uint32_t wrapper = LoadU32(base, wrapper_global);
    if (PatchDeferredWrapperDimensions(base, wrapper, resolution.width, resolution.height,
                                       ctx.lr)) {
      ++patched_full_size_wrappers;
    }
  }

  const uint32_t hiz_width = (resolution.width + 1) / 2;
  const uint32_t hiz_height = (resolution.height + 1) / 2;
  const uint32_t hiz_wrapper = LoadU32(base, kDeferredHizRestoreWrapperGlobal);
  const bool patched_hiz =
      PatchDeferredWrapperDimensions(base, hiz_wrapper, hiz_width, hiz_height, ctx.lr);

  const bool patched_gbuffer_alias = PatchNativePackedDepthAlias(
      base, 0x83016B50, LoadU32(base, 0x83016B30), setup_caller);
  // sub_828D9260(0) returns factory+64: a different RT wrapper from GBufferZ.
  const uint32_t target_factory = LoadU32(base, 0x831C2DA8);
  const bool patched_custom_alias = target_factory && PatchNativePackedDepthAlias(
      base, 0x83016B54, LoadU32(base, target_factory + 64), setup_caller);
  REXLOG_INFO("gta4-native-resolution: packed-depth-aliases gbuffer={} custom={}",
              patched_gbuffer_alias, patched_custom_alias);

  TraceNativePackedDepthAliasSetup(base, alias_trace_setup, "after-native-resize", setup_caller,
                                  mode, resolution.width, resolution.height);
  static std::atomic<uint64_t> override_count{0};
  const uint64_t override_index = NextNativeHookDiagnosticCall(override_count);
  if (ShouldLogNativeHookCall(override_index)) {
    REXLOG_INFO(
        "gta4-native-resolution: graph setup #{} mode={} requested={}x{} construction={}x{} "
        "target={}x{} display={}x{} fsr1={} full-wrappers={}/{} hiz={}x{} "
        "hiz-patched={} explicit-width={} "
        "explicit-height={} automatic-display={}",
        override_index, mode, requested_width, requested_height, construction_width,
        construction_height, resolution.width, resolution.height, resolution.display_width,
        resolution.display_height, resolution.fsr1_active, patched_full_size_wrappers,
        kDeferredFullSizeWrapperGlobals.size(), hiz_width, hiz_height, patched_hiz,
        resolution.override_width && !resolution.automatic_display,
        resolution.override_height && !resolution.automatic_display, resolution.automatic_display);
  }
  if (patched_full_size_wrappers != kDeferredFullSizeWrapperGlobals.size() || !patched_hiz) {
    REXLOG_ERROR(
        "gta4-native-resolution: incomplete deferred descriptor normalization "
        "full-wrappers={}/{} hiz-wrapper={:08X} hiz-patched={}",
        patched_full_size_wrappers, kDeferredFullSizeWrapperGlobals.size(), hiz_wrapper,
        patched_hiz);
  }
}

extern "C" void sub_828DC7F0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_828DC7F0(ctx, base);
    return;
  }

  const uint32_t name = ctx.r4.u32;
  const uint32_t requested_width = ctx.r6.u32;
  const uint32_t requested_height = ctx.r7.u32;
  ReflectionResourceName reflection{};
  if (GetReflectionResourceName(base, name, reflection)) {
    if (requested_width != reflection.logical_width ||
        requested_height != reflection.logical_height) {
      REXLOG_ERROR(
          "gta4-native-reflection: rejected unexpected logical size name={} requested={}x{} "
          "expected={}x{}",
          reflection.name, requested_width, requested_height, reflection.logical_width,
          reflection.logical_height);
      __imp__sub_828DC7F0(ctx, base);
      return;
    }

    __imp__sub_828DC7F0(ctx, base);
    const uint32_t wrapper = ctx.r3.u32;
    if (!wrapper) {
      REXLOG_ERROR("gta4-native-reflection: allocation failed name={}", reflection.name);
      return;
    }

    const auto [physical_width, physical_height] = GetReflectionPhysicalExtent(reflection);
    RegisterReflectionTargetCommand command{};
    command.family = reflection.family;
    command.role = reflection.role;
    command.wrapper = wrapper;
    command.surface = LoadU32(base, wrapper + kDeferredWrapperSurfaceOffset);
    command.texture = LoadU32(base, wrapper + kDeferredWrapperTextureOffset);
    command.logical_width = requested_width;
    command.logical_height = requested_height;
    command.physical_width = physical_width;
    command.physical_height = physical_height;
    command.sample_count_override = GetReflectionSampleCountOverride();
    const bool texture_required = reflection.role == ReflectionRole::kColor;
    if (!command.surface || (texture_required && !command.texture) ||
        !SubmitNativeCommand(command)) {
      REXLOG_ERROR(
          "gta4-native-reflection: registration failed name={} wrapper={:08X} surface={:08X} "
          "texture={:08X}",
          reflection.name, wrapper, command.surface, command.texture);
      return;
    }

    REXLOG_INFO(
        "gta4-native-reflection: registered name={} family={} role={} logical={}x{} "
        "physical={}x{} sample-override={} wrapper={:08X} surface={:08X} texture={:08X}",
        reflection.name, uint32_t(reflection.family), uint32_t(reflection.role), requested_width,
        requested_height, physical_width, physical_height, command.sample_count_override, wrapper,
        command.surface, command.texture);
    return;
  }

  if (!IsDeferredAaResourceName(base, name)) {
    __imp__sub_828DC7F0(ctx, base);
    const uint32_t wrapper = ctx.r3.u32;
    if (wrapper) {
      const bool registered = RegisterNativeRenderTargetWrapper(base, wrapper, requested_width,
                                                                requested_height, ctx.lr);
      IdentifyTvTarget(base, name, wrapper);
      REXLOG_INFO(
          "gta4-native-architecture: point=title-target-created name={:08X} "
          "wrapper={:08X} surface={:08X} texture={:08X} requested={}x{} "
          "physical={}x{} domain=logical registered={}",
          name, wrapper, LoadU32(base, wrapper + kDeferredWrapperSurfaceOffset),
          LoadU32(base, wrapper + kDeferredWrapperTextureOffset), requested_width, requested_height,
          requested_width, requested_height, registered);
    }
    return;
  }

  const uint32_t target_width =
      g_native_deferred_target_width ? g_native_deferred_target_width : requested_width;
  const uint32_t target_height = g_native_deferred_target_height
                                     ? g_native_deferred_target_height
                                     : LoadU32(base, kDeferredHeightGlobal);

  ctx.r6.u32 = kNativeBackingWidth;
  ctx.r7.u32 = kNativeBackingHeight;
  __imp__sub_828DC7F0(ctx, base);
  const uint32_t wrapper = ctx.r3.u32;

  static std::atomic<uint64_t> override_count{0};
  const uint64_t override_index = NextNativeHookDiagnosticCall(override_count);
  if (ShouldLogNativeHookCall(override_index)) {
    REXLOG_INFO(
        "gta4-native-notile: deferred AA allocation #{} name={:08X} requested={}x{} "
        "backing={}x{} target={}x{} wrapper={:08X} normalization=deferred",
        override_index, name, requested_width, requested_height, kNativeBackingWidth,
        kNativeBackingHeight, target_width, target_height, wrapper);
  }
  if (!wrapper) {
    REXLOG_ERROR(
        "gta4-native-notile: deferred AA backing construction failed name={:08X} "
        "wrapper={:08X} target={}x{}",
        name, wrapper, target_width, target_height);
  }
}

extern "C" void sub_828BE580(PPCContext& ctx, uint8_t* base) {
  if (IsNativeMode() && ctx.lr == kExteriorReflectionProjectionReturnAddress) {
    const double distance = GetExteriorReflectionCaptureDistance();
    ctx.f4.f64 = distance;
    static std::atomic<uint64_t> capture_count{0};
    const uint64_t count = NextNativeHookDiagnosticCall(capture_count);
    if (ShouldLogNativeHookCall(count)) {
      REXLOG_INFO("gta4-native-reflection: exterior capture #{} fov={} near={} far={}", count,
                  ctx.f1.f64, ctx.f3.f64, distance);
    }
  }
  __imp__sub_828BE580(ctx, base);
}

extern "C" void sub_828C8A50(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode() || ctx.lr != kEaaParameterUploadReturnAddress || ctx.r7.u32 != 16 ||
      ctx.r8.u32 != 1 || !ctx.r6.u32) {
    __imp__sub_828C8A50(ctx, base);
    return;
  }

  // sub_822CFC00 uploads EAA_PARAMS2 at this unique call site. Preserve the
  // shader parameter handle and replace only its value, so the remainder of
  // GTACompositePostFx (tone mapping, DOF, bloom and motion blur) remains
  // structurally intact. The native presentation shader performs AA instead.
  const uint32_t parameter_data = ctx.r6.u32;
  std::array<uint32_t, 4> saved{};
  for (size_t index = 0; index < saved.size(); ++index) {
    saved[index] = LoadU32(base, parameter_data + uint32_t(index * sizeof(uint32_t)));
    StoreU32(base, parameter_data + uint32_t(index * sizeof(uint32_t)), 0);
  }
  __imp__sub_828C8A50(ctx, base);
  for (size_t index = 0; index < saved.size(); ++index) {
    StoreU32(base, parameter_data + uint32_t(index * sizeof(uint32_t)), saved[index]);
  }

  static std::atomic<uint64_t> disabled_upload_count{0};
  const uint64_t count = NextNativeHookDiagnosticCall(disabled_upload_count);
  if (ShouldLogNativeHookCall(count)) {
    REXLOG_INFO("gta4-native-aa: neutralized EAA_PARAMS2 upload #{} handle={} source={:08X}", count,
                ctx.r5.u32, parameter_data);
  }
}

extern "C" void sub_822D1710(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_822D1710(ctx, base);
    return;
  }

  // GTACompositePostFx clears its private texture stages and executes the
  // complete stock tone-map/DOF/bloom/motion-blur draw inside this wrapper.
  // Keep the typed phase balanced across the original call.
  const uint32_t postfx = ctx.r3.u32;
  // postfx+108 is the effect object; its +24 is material metadata, not a
  // device. The generated target bind/resolve helpers use this device global.
  const uint32_t device = LoadU32(base,kDeferredDeviceGlobal);
  const uint32_t caller = ctx.lr;

  const scene_postfx::Scope postfx_scope(base,postfx,device);
  SubmitEnvironmentalData(base, device, postfx);
  ScopedNativeLightingExecution lighting_scope(
      base, 0x822D1710, RenderExecutionStage::kCompositePostFx, LightPassRole::kNone);
  // sub_822D10C0 allocates postfx+12 at width/2 and height/2. Retail
  // sub_828E0048 obtains its D3D handle through grcTexture's vtable+60.
  uint32_t half_scene_texture = 0;
  const uint32_t half_scene = postfx ? LoadU32(base, postfx + 12) : 0;
  if (half_scene) {
    const uint32_t vtable = LoadU32(base, half_scene);
    const uint32_t accessor = vtable ? LoadU32(base, vtable + 60) : 0;
    if (accessor) {
      const PPCContext saved = ctx;
      ctx.r3.u64 = half_scene;
      REX_CALL_INDIRECT_FUNC(accessor);
      half_scene_texture = ctx.r3.u32;
      ctx = saved;
    }
  }
  ScopedRenderPhaseMarker phase_scope(device, RenderPhase::kCompositePostFx, postfx, caller,
                                     half_scene_texture);

  temporal_host::Event(base, device, TemporalEvent::kBeforePostFx);
  __imp__sub_822D1710(ctx, base);
  temporal_host::Event(base, device, TemporalEvent::kAfterPostFx);
}

extern "C" void sub_821BD0A0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    scene_procedures::Execute<0x821BD0A0>(ctx, base);
    return;
  }

  const uint32_t radar_map_section = ctx.r3.u32;
  const uint32_t caller = ctx.lr;
  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  ScopedNativeLightingExecution lighting_scope(
      base, 0x821BD0A0, RenderExecutionStage::kRadarMap, LightPassRole::kNone);
  ScopedRenderPhaseMarker phase_scope(device, RenderPhase::kRadarMap, radar_map_section, caller);
  gta4::aspect::DrawRadarSection(ctx, base, scene_procedures::Execute<0x821BD0A0>);
}

namespace scene_phases { void SceneToGBuffer(PPCContext&, uint8_t*); }
extern "C" void sub_8267D528(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_8267D528(ctx, base);
    return;
  }

  const uint32_t phase_object = ctx.r3.u32;
  const uint32_t caller = ctx.lr;
  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  temporal_host::Begin(base,device,phase_object+176);
  ScopedNativeLightingExecution lighting_scope(
      base, 0x8267D528, RenderExecutionStage::kSceneToGBuffer, LightPassRole::kNone);
  ScopedRenderPhaseMarker phase_scope(device, RenderPhase::kSceneToGBuffer, phase_object, caller);
  if (scene::UsesSceneBackend()) scene_phases::SceneToGBuffer(ctx, base);
  else __imp__sub_8267D528(ctx, base);
}

extern "C" void sub_8267D750(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_8267D750(ctx, base);
    return;
  }

  const uint32_t phase_object = ctx.r3.u32;
  const uint32_t caller = ctx.lr;
  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  ScopedNativeLightingExecution lighting_scope(
      base, 0x8267D750, RenderExecutionStage::kDeferredLighting, LightPassRole::kNone);
  ScopedRenderPhaseMarker phase_scope(device, RenderPhase::kLightsToScreen, phase_object, caller);
  __imp__sub_8267D750(ctx, base);
}

// Shared original-call path: the bulb observer wraps this without duplicating
// the existing world-light provenance scope or invoking the game twice.
void CallBulbSourceOriginalWithProvenance(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeLightProvenanceTraceEnabled()) {
    __imp__sub_822077D8(ctx, base);
    return;
  }
  ScopedNativeWorldLightProducerTrace producer_scope(ctx);
  __imp__sub_822077D8(ctx, base);
}

extern "C" void sub_822AC8D0(PPCContext& ctx, uint8_t* base) {
  const bool trace = IsNativeLightProvenanceTraceEnabled();
  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t destination = ctx.r3.u32;
  const uint32_t candidate = ctx.r4.u32;
  __imp__sub_822AC8D0(ctx, base);
  if (trace) {
    TraceNativePrimaryLightAdmission(base, caller, destination, candidate);
  }
}

extern "C" void sub_822B2B50(PPCContext& ctx, uint8_t* base) {
  ScopedNativeLightSubmissionTrace submission_scope(base, ctx);
  bool apartment_bulb_x890 = false;
  const uint32_t position_pointer = ctx.r8.u32;
  if (IsNativeMode() && position_pointer) {
    const std::array<uint32_t, 3> position_bits = {LoadU32(base, position_pointer),
                                                   LoadU32(base, position_pointer + 4),
                                                   LoadU32(base, position_pointer + 8)};
    apartment_bulb_x890 = position_bits[0] == 0x445EA085u && position_bits[1] == 0xC3F92482u &&
                          position_bits[2] == 0x41A8A5E7u;
  }
  if (IsNativeMode() && IsNativeLightTraceEnabled()) {
    TraceNativeApartmentBulbSource(base, ctx);
  }
  if (apartment_bulb_x890 && REXCVAR_GET(gta4_native_light_clear_x890_filler_flag) &&
      (ctx.r5.u32 & 0x10u)) {
    const uint32_t original_flags = ctx.r5.u32;
    ctx.r5.u32 &= ~0x10u;
    REXLOG_INFO(
        "gta4-native-light-source: point=filler-flag-override bulb=bulb-x890 "
        "instance=445EA085 owner={:08X} original={:08X} effective={:08X}",
        ctx.r3.u32, original_flags, ctx.r5.u32);
  }
  __imp__sub_822B2B50(ctx, base);
  submission_scope.TraceNoPrimaryCopy(base);
}

extern "C" void sub_821671F8(PPCContext& ctx, uint8_t* base) {
  const bool trace = IsNativeMode() && IsNativeLightTraceEnabled();
  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t destination = ctx.r3.u32;
  const uint32_t light_type = ctx.r4.u32;
  const uint32_t flags = ctx.r5.u32;
  // sub_821671F8 copies r6/r7/r8/r9 to record offsets 0/16/32/48.
  // sub_822AF3D0/sub_824F5D60 consume those slots as direction, tangent,
  // world position, and RGB respectively; intensity is the separate f1 value.
  const uint32_t direction_pointer = ctx.r6.u32;
  const uint32_t tangent_pointer = ctx.r7.u32;
  const uint32_t position_pointer = ctx.r8.u32;
  const uint32_t color_pointer = ctx.r9.u32;
  const std::array<uint32_t, 10> preserved_registers = {
      ctx.r22.u32, ctx.r23.u32, ctx.r24.u32, ctx.r25.u32, ctx.r26.u32,
      ctx.r27.u32, ctx.r28.u32, ctx.r29.u32, ctx.r30.u32, ctx.r31.u32,
  };
  __imp__sub_821671F8(ctx, base);
  if (trace) {
    TraceNativeApartmentBulbConstruction(base, caller, destination, light_type, flags,
                                         position_pointer, direction_pointer, tangent_pointer,
                                         color_pointer, preserved_registers);
  }
}

#include "gta4_bulb_source_trace.inc"

extern "C" void sub_822072D0(PPCContext& ctx, uint8_t* base) {
  ScopedNativeLightingExecution lighting_scope(
      base, 0x822072D0, RenderExecutionStage::kDeferredLighting, LightPassRole::kCorona,
      LightSourceKind::kEffectBatch);
  ScopedNativeLocalLightLoop trace(NativeLocalLightLoopKind::kCorona, ctx, base);
  const auto bulb_corona_event = BeginBulbCoronaBatch(base);
  scene_procedures::Execute<0x822072D0>(ctx, base);
  TraceBulbCoronaBatch(base, "after-original", bulb_corona_event);
}

extern "C" void sub_822B0B90(PPCContext& ctx, uint8_t* base) {
  ScopedNativeLightingExecution lighting_scope(
      base, 0x822B0B90, RenderExecutionStage::kDeferredLighting, LightPassRole::kNone);
  ScopedNativeLocalLightLoop trace(NativeLocalLightLoopKind::kTypeThree, ctx, base);
  __imp__sub_822B0B90(ctx, base);
}

extern "C" void sub_822B0F08(PPCContext& ctx, uint8_t* base) {
  ScopedNativeLightingExecution lighting_scope(
      base, 0x822B0F08, RenderExecutionStage::kDeferredLighting, LightPassRole::kNone);
  ScopedNativeLocalLightLoop trace(NativeLocalLightLoopKind::kPointSpot, ctx, base);
  __imp__sub_822B0F08(ctx, base);
}

extern "C" void sub_822B4640(PPCContext& ctx, uint8_t* base) {
  ScopedNativeLightingExecution lighting_scope(
      base, 0x822B4640, RenderExecutionStage::kDeferredLighting, LightPassRole::kNone);
  ScopedNativeLocalLightLoop trace(NativeLocalLightLoopKind::kShaft, ctx, base);
  __imp__sub_822B4640(ctx, base);
}

extern "C" void sub_8234A600(PPCContext& ctx, uint8_t* base) {
  ScopedNativeLightingExecution lighting_scope(
      base, 0x8234A600, RenderExecutionStage::kDeferredLighting, LightPassRole::kWaterFx,
      LightSourceKind::kEffectBatch);
  ScopedNativeLocalLightLoop trace(NativeLocalLightLoopKind::kWaterFx, ctx, base);
  scene_procedures::Execute<0x8234A600>(ctx, base);
}

extern "C" void sub_824F7328(PPCContext& ctx, uint8_t* base) {
  ScopedNativeLightingExecution lighting_scope(
      base, 0x824F7328, RenderExecutionStage::kDeferredLighting, LightPassRole::kDepthCopy);
  ScopedNativeLocalLightLoop trace(NativeLocalLightLoopKind::kGlobalStencil, ctx, base);
  scene_procedures::Execute<0x824F7328>(ctx, base);
}

extern "C" void sub_827A9A20(PPCContext& ctx, uint8_t* base) {
  const bool trace = IsNativeMode() && IsNativeLightLoopTraceEnabled();
  const uint32_t caller = uint32_t(ctx.lr);
  __imp__sub_827A9A20(ctx, base);
  if (trace && !ctx.r3.u32) {
    // 0x822B104C stores the optional cookie in r18 and continues at 0x822B1058.
    // This result does not reject the local-light record.
    const NativeLocalLightTechniqueSite site = ResolveNativeLocalLightBranchSite(base, ctx, caller);
    if (site.kind != NativeLocalLightLoopKind::kNone && site.instance) {
      if (auto* frame = FindNativeLocalLightLoopFrame(site.kind)) {
        ++frame->cookie_fallbacks;
      }
      REXLOG_INFO(
          "gta4-native-local-light: point=branch frame={} loop={} instance={:08X} "
          "caller={:08X} result=cookie-unavailable-fallback",
          GetNativeLightSubmittedFrame(base), NativeLocalLightLoopName(site.kind), site.instance,
          caller);
    }
  }
}

extern "C" void sub_828BD310(PPCContext& ctx, uint8_t* base) {
  const bool trace = IsNativeMode() && IsNativeLightLoopTraceEnabled();
  const uint32_t caller = uint32_t(ctx.lr);
  __imp__sub_828BD310(ctx, base);
  if (trace && !ctx.r3.u32) {
    MarkNativeLocalLightBranch(base, ctx, caller, NativeLocalLightOutcome::kVisibilityRejected,
                               "visibility-rejected");
  }
}

extern "C" void sub_82271FF8(PPCContext& ctx, uint8_t* base) {
  const bool trace = IsNativeMode() && IsNativeLightLoopTraceEnabled();
  const uint32_t caller = uint32_t(ctx.lr);
  __imp__sub_82271FF8(ctx, base);
  if (trace && ctx.r3.s32 == -1) {
    TraceNativeLocalLightShadowUnavailable(base, ctx, caller);
  }
}

extern "C" void sub_824F6208(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_824F6208(ctx, base);
    return;
  }
  if (IsNativeLightTraceEnabled()) {
    TraceNativeApartmentBulbClassifier(base, ctx);
    TraceNativeLocalLightTechniqueBegin(base, ctx);
  }
  BeginNativeLightingSelector(CaptureNativeLightingSelection(base, ctx));
  ScopedNativeDeferredSelectorTrace selector_trace;
  __imp__sub_824F6208(ctx, base);
}

extern "C" void sub_824F6478(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_824F6478(ctx, base);
    return;
  }

  const uint32_t caller = uint32_t(ctx.lr);
  __imp__sub_824F6478(ctx, base);
  EndNativeLightingSelector();
  if (IsNativeLightTraceEnabled()) {
    TraceNativeLocalLightTechniqueEnd(base, caller);
  }
}

extern "C" void sub_821BC690(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_821BC690(ctx, base);
    return;
  }

  const uint32_t light = ctx.r3.u32;
  const uint32_t instance = light;
  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  ScopedNativeLightingExecution lighting_scope(
      base, 0x821BC690, RenderExecutionStage::kDeferredLighting,
      LightPassRole::kGlobalParameterUpload, LightSourceKind::kGlobalCommand, light);
  TraceNativeTitleLightSetup(base, light, caller, device);
  if (const uint64_t record = AcquireNativeLightTraceRecord(); record) {
    REXLOG_INFO(
        "gta4-native-light-trace: record={} point=title-setup instance={:08X} object={:08X} "
        "caller={:08X} device={:08X} technique={:08X} flags={:08X} radius-bits={:08X} "
        "intensity-bits={:08X} data0={:08X} data1={:08X} data2={:08X} data3={:08X}",
        record, instance, light, caller, device, LoadU32(base, light + 80),
        LoadU32(base, light + 96), LoadU32(base, light + 84), LoadU32(base, light + 88),
        LoadU32(base, light + 16), LoadU32(base, light + 32), LoadU32(base, light + 48),
        LoadU32(base, light + 64));
  }
  __imp__sub_821BC690(ctx, base);
}

extern "C" void sub_821BC5B0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_821BC5B0(ctx, base);
    return;
  }

  const uint32_t light = ctx.r3.u32;
  const uint32_t instance = light;
  const uint32_t caller = uint32_t(ctx.lr);
  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  ScopedNativeLightingExecution lighting_scope(
      base, 0x821BC5B0, RenderExecutionStage::kDeferredLighting,
      LightPassRole::kGlobalContribution, LightSourceKind::kGlobalCommand, light);
  TraceNativeTitleLightDraw(base, light, caller, device);
  if (const uint64_t record = AcquireNativeLightTraceRecord(); record) {
    REXLOG_INFO(
        "gta4-native-light-trace: record={} point=title-draw instance={:08X} object={:08X} "
        "caller={:08X} device={:08X} setup={:08X} technique={:08X} data0={:08X} "
        "data1={:08X} data2={:08X} data3={:08X}",
        record, instance, light, caller, device, LoadU32(base, light + 24),
        LoadU32(base, light + 28), LoadU32(base, light + 8), LoadU32(base, light + 12),
        LoadU32(base, light + 16), LoadU32(base, light + 20));
  }
  __imp__sub_821BC5B0(ctx, base);
}

static void PublishClear(uint8_t*, ClearCommand, const ResolveRectangle&, const gta4::scene_producer::AttachmentState*, AttachmentSource);
static void ClearGBuffer(PPCContext& ctx, uint8_t* base) {
  if (!DirectSceneAttachment()) return sub_82A457B0(ctx, base);
  ClearCommand clear;
  clear.device = ctx.r3.u32; clear.flags = ctx.r4.u32; clear.stencil = ctx.r8.u32;
  clear.depth_bits = std::bit_cast<uint64_t>(ctx.f1.f64);
  for (size_t i = 0; i < std::size(clear.color_bits); ++i)
    clear.color_bits[i] = LoadU32(base, ctx.r6.u32 + i*sizeof(uint32_t));
  const auto state = gta4::scene_producer::AttachmentFor(base, clear.device);
  PublishClear(base,clear,LoadResolveRectangle(base,ctx.r5.u32),&state,AttachmentSource::kRagePass);
}

#include "gta4_scene_deferred.inc"

extern "C" void sub_824F50F0(PPCContext& ctx, uint8_t* base) {
  if (scene::UsesSceneBackend()) return scene_deferred::Begin(ctx, base);
  __imp__sub_824F50F0(ctx, base);
}

extern "C" void sub_82A3E910(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode() || ctx.lr != kDeferredPhaseBeginReturnAddress) {
    __imp__sub_82A3E910(ctx, base);
    return;
  }

  const uint32_t rectangles = ctx.r6.u32;
  const uint32_t width = LoadU32(base, kDeferredWidthGlobal);
  const uint32_t height = LoadU32(base, kDeferredHeightGlobal);
  const bool expected = ctx.r5.u32 == kDeferredOriginalRectangleCount && rectangles && width &&
                        height && LoadU32(base, rectangles) == 0 &&
                        LoadU32(base, rectangles + 4) == 0 &&
                        LoadU32(base, rectangles + 8) == width;
  if (!expected) {
    static std::atomic<uint64_t> mismatch_count{0};
    const uint64_t mismatch = NextNativeHookDiagnosticCall(mismatch_count);
    if (ShouldLogNativeHookCall(mismatch)) {
      REXLOG_ERROR(
          "gta4-native-notile: deferred phase begin invariant mismatch lr={:08X} count={} "
          "rectangles={:08X} size={}x{}",
          ctx.lr, ctx.r5.u32, rectangles, width, height);
    }
    __imp__sub_82A3E910(ctx, base);
    return;
  }

  const std::array<uint32_t, 4> saved_rectangle = {
      LoadU32(base, rectangles), LoadU32(base, rectangles + 4), LoadU32(base, rectangles + 8),
      LoadU32(base, rectangles + 12)};
  StoreU32(base, rectangles, 0);
  StoreU32(base, rectangles + 4, 0);
  StoreU32(base, rectangles + 8, width);
  StoreU32(base, rectangles + 12, height);
  ctx.r5.u32 = kDeferredNativeRectangleCount;

  static std::atomic<uint64_t> begin_count{0};
  const uint64_t begin = NextNativeHookDiagnosticCall(begin_count);
  if (ShouldLogNativeHookCall(begin)) {
    REXLOG_INFO("gta4-native-notile: deferred phase begin #{} rectangles={}->{} size={}x{}", begin,
                kDeferredOriginalRectangleCount, kDeferredNativeRectangleCount, width, height);
  }

  __imp__sub_82A3E910(ctx, base);
  StoreU32(base, rectangles, saved_rectangle[0]);
  StoreU32(base, rectangles + 4, saved_rectangle[1]);
  StoreU32(base, rectangles + 8, saved_rectangle[2]);
  StoreU32(base, rectangles + 12, saved_rectangle[3]);
}

static void CloseTileBatch(PPCContext& ctx, uint8_t* base) {
  const uint32_t device = ctx.r3.u32;
  if (!device) return;
  InvokeGuest(ctx, base, sub_82A3AA08, device, 2);
  FinalizeNativeResolveBatchState(base, device);
  if (scene::UsesSceneBackend()) {
    StoreU32(base, device + 13216, 0);
    StoreU32(base, device + 13220, 0);
  }
  InvokeGuest(ctx, base, sub_82A3BE18, device, 0x820B0314);
  ctx.r3.u32 = 0;
}

extern "C" void sub_824F6AF0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_824F6AF0(ctx, base);
    return;
  }

  const uint32_t device = LoadU32(base, kDeferredDeviceGlobal);
  const uint32_t width = LoadU32(base, kDeferredWidthGlobal);
  const uint32_t height = LoadU32(base, kDeferredHeightGlobal);
  std::array<uint32_t, 4> outputs{};
  for (size_t index = 0; index < outputs.size(); ++index) {
    outputs[index] = LoadU32(base, kDeferredOutputsGlobal + uint32_t(index * sizeof(uint32_t)));
  }
  const uint32_t alias = LoadU32(base, kDeferredAliasGlobal);
  const uint32_t primary_depth_surface = LoadU32(base, kPrimaryDepthSurfaceGlobal);
  const uint32_t deferred_depth_wrapper = LoadU32(base, kDeferredDepthAaWrapperGlobal);
  const uint32_t deferred_depth_surface =
      deferred_depth_wrapper ? LoadU32(base, deferred_depth_wrapper + kDeferredWrapperSurfaceOffset)
                             : 0;

  bool resources_valid =
      device && width && height && alias && primary_depth_surface && deferred_depth_surface;
  for (uint32_t output : outputs) {
    resources_valid = resources_valid && output;
  }
  if (!resources_valid) {
    static std::atomic<uint64_t> fallback_count{0};
    const uint64_t fallback = NextNativeHookDiagnosticCall(fallback_count);
    if (ShouldLogNativeHookCall(fallback)) {
      REXLOG_ERROR(
          "gta4-native-notile: deferred phase end invariant mismatch device={:08X} size={}x{} "
          "outputs={:08X},{:08X},{:08X},{:08X} alias={:08X} "
          "deferred-depth={:08X} primary-depth={:08X}; "
          "using generated path",
          device, width, height, outputs[0], outputs[1], outputs[2], outputs[3], alias,
          deferred_depth_surface, primary_depth_surface);
    }
    __imp__sub_824F6AF0(ctx, base);
    return;
  }

  static std::atomic<uint64_t> object_snapshot_count{0};
  const uint64_t object_snapshot = NextNativeHookDiagnosticCall(object_snapshot_count);
  if (ShouldLogNativeHookCall(object_snapshot)) {
    std::array<uint32_t, 10> wrappers{};
    for (size_t index = 0; index < kDeferredFullSizeWrapperGlobals.size(); ++index) {
      wrappers[index] = LoadU32(base, kDeferredFullSizeWrapperGlobals[index]);
    }
    wrappers.back() = alias;
    constexpr std::array<const char*, 10> roles = {
        "gbuffer-0",    "gbuffer-1",    "gbuffer-2",    "gbuffer-z",   "gbuffer-0-aa",
        "gbuffer-1-aa", "gbuffer-2-aa", "gbuffer-z-aa", "depth-alias", "gbuffer-2-alias"};
    for (size_t index = 0; index < wrappers.size(); ++index) {
      const uint32_t wrapper = wrappers[index];
      REXLOG_INFO(
          "gta4-native-architecture: point=deferred-wrapper-pair snapshot={} "
          "role={} wrapper={:08X} surface={:08X} texture={:08X} "
          "physical={}x{} logical={}x{}",
          object_snapshot, roles[index], wrapper,
          LoadU32(base, wrapper + kDeferredWrapperSurfaceOffset),
          LoadU32(base, wrapper + kDeferredWrapperTextureOffset),
          LoadU16(base, wrapper + kDeferredWrapperPhysicalWidthOffset),
          LoadU16(base, wrapper + kDeferredWrapperPhysicalHeightOffset),
          LoadU16(base, wrapper + kDeferredWrapperLogicalWidthOffset),
          LoadU16(base, wrapper + kDeferredWrapperLogicalHeightOffset));
    }
  }

  InvokeGuest(ctx, base, sub_824F5230);
  const auto invoke_phase_marker = [&](uint32_t marker_global) {
    const uint32_t marker = LoadU32(base, marker_global);
    InvokeGuest(ctx, base, sub_828BFBE8, marker, kDeferredPhaseMarkerLimit - marker);
  };
  invoke_phase_marker(kDeferredPhaseMarkerEndGlobal);

  const ResolveRectangle full_rectangle{0, 0, int32_t(width), int32_t(height)};
  const ResolvePoint origin{0, 0};
  const uint32_t clear_color_bits[4]{};
  const auto get_surface = [&](uint32_t resource) {
    return InvokeGuest(ctx, base, sub_828D9608, resource).r3.u32;
  };

  const uint32_t depth_output = get_surface(outputs[3]);
  if (IsNativeLightProvenanceTraceEnabled()) {
  REXLOG_WARN(
      "gta4-native-cause: point=deferred-depth-lifecycle-submit "
      "attachment-wrapper={:08X} attachment-surface={:08X} "
      "resolved-wrapper={:08X} resolved-texture={:08X} "
      "forward-wrapper={:08X} forward-surface={:08X} caller={:08X}",
      deferred_depth_wrapper, deferred_depth_surface, outputs[3], depth_output,
      primary_depth_surface, primary_depth_surface, uint32_t(ctx.lr));
  }
  SubmitNativeResolve(AttachmentSource::kRagePass, base, device, 20, &full_rectangle, depth_output, &origin, 0, 0,
                      clear_color_bits, 0.0, 0, 0, 3, uint32_t(ctx.lr), outputs[3],
                      deferred_depth_wrapper);
  const uint32_t color_output = get_surface(outputs[0]);
  SubmitNativeResolve(AttachmentSource::kRagePass, base, device, 16, &full_rectangle, color_output, &origin, 0, 0,
                      clear_color_bits, 0.0, 0, 0, 3, uint32_t(ctx.lr), outputs[0]);
  const uint32_t alias_output = get_surface(alias);
  SubmitNativeResolve(AttachmentSource::kRagePass, base, device, 768, &full_rectangle, alias_output, &origin, 0, 0,
                      clear_color_bits, 0.0, 0, 0, 3, uint32_t(ctx.lr), alias);
  InvokeGuest(ctx, base, sub_824F56F8, outputs[0], alias);
  const uint32_t second_output = get_surface(outputs[1]);
  SubmitNativeResolve(AttachmentSource::kRagePass, base, device, 273, &full_rectangle, second_output, &origin, 0, 0,
                      clear_color_bits, 0.0, 0, 0, 3, uint32_t(ctx.lr), outputs[1]);
  const uint32_t third_output = get_surface(outputs[2]);
  SubmitNativeResolve(AttachmentSource::kRagePass, base, device, 274, &full_rectangle, third_output, &origin, 0, 0,
                      clear_color_bits, 0.0, 0, 0, 3, uint32_t(ctx.lr), outputs[2]);

  DepthSurfaceHandoffCommand depth_handoff{};
  depth_handoff.device = device;
  depth_handoff.source = CaptureSurfaceDescriptor(base, deferred_depth_surface);
  depth_handoff.destination = CaptureSurfaceDescriptor(base, primary_depth_surface);
  depth_handoff.source_wrapper = deferred_depth_wrapper;
  depth_handoff.destination_wrapper = primary_depth_surface;
  depth_handoff.source_texture = depth_output;
  depth_handoff.trace_caller = uint32_t(ctx.lr);
  // Replace the scene depth-copy alias contract explicitly: PS_depthCopy0
  // generates forward coverage from packed depth, never last frame's UI mask.
  depth_handoff.stencil_policy = ForwardStencilHandoffPolicy::kRebuildSceneCoverage;
  if (!SubmitNativeCommand(depth_handoff)) {
    REXLOG_ERROR(
        "gta4-native-cause: point=explicit-depth-handoff-submit result=rejected "
        "source-wrapper={:08X} source={:08X} destination-wrapper={:08X} "
        "destination={:08X}",
        depth_handoff.source_wrapper, depth_handoff.source.handle,
        depth_handoff.destination_wrapper, depth_handoff.destination.handle);
  }

  invoke_phase_marker(kDeferredPhaseMarkerBeginGlobal);
  PPCContext finalizer = ctx;
  finalizer.r3.u32 = device;
  finalizer.r4.u32 = 0;
  finalizer.r5.u32 = 0;
  finalizer.r6.u32 = 0;
  finalizer.r7.u32 = 0;
  finalizer.r8.u32 = 0;
  finalizer.r9.u32 = 0;
  finalizer.r10.u32 = 0;
  finalizer.f1.f64 = 1.0;
  CloseTileBatch(finalizer, base);
  InvokeGuest(ctx, base, sub_824F4E88);
  const PPCContext tail =
      InvokeGuest(ctx, base, sub_822CF200, LoadU32(base, kDeferredPhaseTailGlobal));
  ctx.r3 = tail.r3;

  static std::atomic<uint64_t> phase_count{0};
  const uint64_t phase = NextNativeHookDiagnosticCall(phase_count);
  if (ShouldLogNativeHookCall(phase)) {
    REXLOG_INFO("gta4-native-notile: deferred phase end #{} size={}x{} resolves=5 predicates=0",
                phase, width, height);
  }
}

extern "C" void sub_82A3CC68(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3CC68(ctx, base);
    return;
  }

  if (g_tv_final_path_active) {
    ++g_tv_final_resolve_count;
  }
  if (g_tv_watching.load(std::memory_order_relaxed) && ctx.lr == kScriptRtResolveCaller &&
      (!TvTraceConfig().enabled || ctx.r6.u32 == TvDetailScriptTexture()) &&
      ConsumeTvEventTraceBudget()) {
    REXLOG_INFO(
        "gta4-tv-script-rt-resolve: session={} final={} movie={} rect={} bink={}:{} "
        "caller={:08X} device={:08X} flags={:08X} source-rect={:08X} "
        "destination={:08X} point={:08X} level={} slice={}",
        g_tv_session_id.load(std::memory_order_relaxed), g_tv_final_sequence,
        g_tv_last_movie_sequence.load(std::memory_order_relaxed),
        g_tv_last_rect_sequence.load(std::memory_order_relaxed),
        g_tv_last_bink_sequence.load(std::memory_order_relaxed),
        g_tv_last_bink_result.load(std::memory_order_relaxed), uint32_t(ctx.lr), ctx.r3.u32,
        ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32, ctx.r9.u32);
  }

  static std::atomic<uint64_t> call_count{0};
  const uint64_t call = NextNativeHookDiagnosticCall(call_count);
  if (ShouldLogNativeHookCall(call)) {
    REXLOG_INFO(
        "gta4-native-hook: Resolve #{} lr={:08X} device={:08X} flags={:08X} "
        "source-rect={:08X} destination={:08X}",
        call, ctx.lr, ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  }

  ResolveRectangle source_rectangle{};
  ResolvePoint destination_point{};
  uint32_t clear_color_bits[4]{};
  const ResolveRectangle* source_rectangle_pointer = nullptr;
  const ResolvePoint* destination_point_pointer = nullptr;
  const uint32_t* clear_color_pointer = nullptr;
  if (ctx.r5.u32) {
    source_rectangle = LoadResolveRectangle(base, ctx.r5.u32);
    source_rectangle_pointer = &source_rectangle;
  }
  if (ctx.r7.u32) {
    destination_point = LoadResolvePoint(base, ctx.r7.u32);
    destination_point_pointer = &destination_point;
  }
  if (ctx.r10.u32) {
    for (uint32_t index = 0; index < 4; ++index) {
      clear_color_bits[index] = LoadU32(base, ctx.r10.u32 + index * sizeof(uint32_t));
    }
    clear_color_pointer = clear_color_bits;
  }

  const uint32_t known_frontbuffer = g_last_present_frontbuffer.load(std::memory_order_relaxed);
  if (rex::diagnostics::IsEnabled(rex::diagnostics::Category::kGuestHooks) && known_frontbuffer &&
      ctx.r6.u32 == known_frontbuffer) {
    std::array<uint32_t, kRenderTargetCount> render_targets{};
    for (uint32_t index = 0; index < kRenderTargetCount; ++index) {
      render_targets[index] =
          LoadU32(base, ctx.r3.u32 + (kRenderTargetBase + index) * sizeof(uint32_t));
    }
    std::fprintf(stderr,
                 "[GuestResolveTrace] origin=direct caller=%08X device=%08X flags=%08X "
                 "destination=%08X rt=%08X,%08X,%08X,%08X depth=%08X\n",
                 uint32_t(ctx.lr), ctx.r3.u32, ctx.r4.u32, ctx.r6.u32, render_targets[0],
                 render_targets[1], render_targets[2], render_targets[3],
                 LoadU32(base, ctx.r3.u32 + kDepthStencilOffset));
    std::fflush(stderr);
  }

  SubmitNativeResolve(AttachmentSource::kDevice, base, ctx.r3.u32, ctx.r4.u32, source_rectangle_pointer, ctx.r6.u32,
                      destination_point_pointer, ctx.r8.u32, ctx.r9.u32, clear_color_pointer,
                      ctx.f1.f64, LoadU32(base, ctx.r1.u32 + 92), LoadU32(base, ctx.r1.u32 + 100),
                      1, uint32_t(ctx.lr), 0);
}

extern "C" void sub_82A3EDA8(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3EDA8(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  const uint32_t base_flags = ctx.r4.u32;
  uint32_t resolve_records = ctx.r5.u32;
  const uint32_t destination_texture = ctx.r6.u32;
  const uint32_t final_clear_color = ctx.r7.u32;
  const double final_clear_depth = ctx.f1.f64;
  const uint32_t final_clear_stencil = ctx.r9.u32;
  const uint32_t final_parameters = ctx.r10.u32;
  const uint32_t resolve_count = device ? LoadU32(base, device + 12740) : 0;

  if (!device) {
    ctx.r3.u32 = 0;
    return;
  }

  static std::atomic<uint64_t> call_count{0};
  const uint64_t call = NextNativeHookDiagnosticCall(call_count);
  if (ShouldLogNativeHookCall(call)) {
    REXLOG_INFO(
        "gta4-native-hook: ResolveBatch #{} lr={:08X} device={:08X} flags={:08X} "
        "records={:08X} count={} destination={:08X}",
        call, ctx.lr, device, base_flags, resolve_records, resolve_count, destination_texture);
  }

  if (!resolve_records && destination_texture) {
    resolve_records = device + 12744;
  }

  const uint32_t source_surface = device ? LoadU32(base, device + 12716) : 0;
  const uint32_t known_frontbuffer = g_last_present_frontbuffer.load(std::memory_order_relaxed);
  if (rex::diagnostics::IsEnabled(rex::diagnostics::Category::kGuestHooks) && known_frontbuffer &&
      destination_texture == known_frontbuffer) {
    std::fprintf(stderr,
                 "[GuestResolveTrace] origin=batch caller=%08X device=%08X flags=%08X "
                 "destination=%08X source=%08X records=%08X count=%u\n",
                 uint32_t(ctx.lr), device, base_flags, destination_texture, source_surface,
                 resolve_records, resolve_count);
    std::fflush(stderr);
  }
  if (destination_texture && resolve_count && source_surface) {
    const uint32_t packed_dimensions = LoadU32(base, source_surface + 36);
    const uint32_t surface_width = (std::rotl(packed_dimensions, 14) & 0x3FFF) + 1;
    const uint32_t surface_height = (std::rotl(packed_dimensions, 29) & 0x7FFF) + 1;

    for (uint32_t index = 0; index < resolve_count; ++index) {
      const uint32_t record = resolve_records + index * 16;
      ResolveRectangle source_rectangle = LoadResolveRectangle(base, record);
      const ResolvePoint destination_point = LoadResolvePoint(base, record);
      if (uint32_t(source_rectangle.right) == surface_width) {
        source_rectangle.right = int32_t((uint32_t(source_rectangle.right) + 7) & ~uint32_t(7));
      }
      if (uint32_t(source_rectangle.bottom) == surface_height) {
        source_rectangle.bottom = int32_t((uint32_t(source_rectangle.bottom) + 7) & ~uint32_t(7));
      }

      uint32_t flags = base_flags;
      uint32_t clear_color_bits[4]{};
      const uint32_t* clear_color_pointer = nullptr;
      double clear_depth = final_clear_depth;
      uint32_t clear_stencil = final_clear_stencil;
      uint32_t parameters = final_parameters;
      if (index + 1 < resolve_count) {
        if (LoadU32(base, device + 12432)) {
          flags |= 0x100;
        }
        if (LoadU32(base, device + 12448)) {
          flags |= 0x200;
        }
        for (uint32_t color_index = 0; color_index < 4; ++color_index) {
          clear_color_bits[color_index] =
              LoadU32(base, device + 13184 + color_index * sizeof(uint32_t));
        }
        clear_color_pointer = clear_color_bits;
        clear_depth = double(std::bit_cast<float>(LoadU32(base, device + 13200)));
        clear_stencil = LoadU32(base, device + 13204);
        parameters = 0;
      } else if (final_clear_color) {
        for (uint32_t color_index = 0; color_index < 4; ++color_index) {
          clear_color_bits[color_index] =
              LoadU32(base, final_clear_color + color_index * sizeof(uint32_t));
        }
        clear_color_pointer = clear_color_bits;
      }

      SubmitNativeResolve(AttachmentSource::kDevice, base, device, flags, &source_rectangle, destination_texture,
                          &destination_point, 0, 0, clear_color_pointer, clear_depth, clear_stencil,
                          parameters, 2, uint32_t(ctx.lr), 0);
    }
  } else if (destination_texture && resolve_count) {
    REXLOG_ERROR(
        "gta4-native-hook: ResolveBatch #{} missing source surface device={:08X} count={} "
        "destination={:08X}",
        call, device, resolve_count, destination_texture);
  }

  ctx.r3.u32 = device;
  CloseTileBatch(ctx, base);
}

extern "C" void sub_82A3E348(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A3E348(ctx, base);
    return;
  }

  static std::atomic<uint64_t> call_count{0};
  const uint64_t call = NextNativeHookDiagnosticCall(call_count);
  if (ShouldLogNativeHookCall(call)) {
    REXLOG_INFO(
        "gta4-native-hook: DrawIndexedPrimitive #{} lr={:08X} device={:08X} primitive={} "
        "base={} start={} indices={}",
        call, ctx.lr, ctx.r3.u32, ctx.r4.u32, ctx.r5.s32, ctx.r6.u32, ctx.r7.u32);
  }

  const uint32_t device = ctx.r3.u32;
  if (rex::graphics::gta4_native::scene::UsesSceneBackend() && !g_active_native_capture.active && !PhoneCaptureActive() && !TvDetailActive()) {
    rex::graphics::gta4_native::scene::PrimitiveInput primitive;primitive.source=rex::graphics::gta4_native::scene::PrimitiveInput::Source::kIndexed;
    primitive.topology=ctx.r4.u32;primitive.base_vertex=ctx.r5.s32;
    primitive.first=ctx.r6.u32;primitive.count=ctx.r7.u32;
    primitive.restart=(LoadU32(base,device+10568)&uint32_t(1u<<21))!=0;
    primitive.restart_index=LoadU32(base,device+10444)&0x00FFFFFF;
    ConsumeNativeDrawDirtyState(base,device);
    temporal_host::Draw(base,device);
    gta4::scene_producer::Draw(base,device,primitive,GetNativeLightingContext());
    return;
  }
  DrawIndexedPrimitiveCommand command{};
  command.device = device;
  ApplyDrawLightingContext(command, GetNativeLightingContext());
  command.primitive_type = ctx.r4.u32;
  command.base_vertex = ctx.r5.s32;
  command.start_index = ctx.r6.u32;
  command.index_count = ctx.r7.u32;
  command.primitive_restart_enabled = (LoadU32(base, device + 10568) & uint32_t(1u << 21)) != 0;
  command.primitive_restart_index = LoadU32(base, device + 10444) & 0x00FFFFFF;
  command.caller = static_cast<uint32_t>(ctx.lr);
  command.origin_flags = kDrawCommandOriginDirect;
  command.command_list = 0;
  command.draw_id = call;

  const bool trace_gbuffer_submission =
      rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace) &&
      (command.index_count == 5961 || command.index_count == 1056);
  uint64_t constants_hash_before = 0;
  uint64_t transform_hash_before = 0;
  std::array<uint64_t, 5> dirty_before{};
  std::array<uint32_t, 16> transform_before{};
  NativeShaderBindingDiagnosticState shader_bindings{};
  if (trace_gbuffer_submission) {
    constants_hash_before = XXH3_64bits(GuestPointer(base, device + kReplayShaderConstantsOffset),
                                        kReplayShaderConstantsSize);
    transform_hash_before =
        XXH3_64bits(GuestPointer(base, device + kReplayVertexTransformConstantsOffset),
                    kReplayVertexTransformConstantsSize);
    for (uint32_t index = 0; index < dirty_before.size(); ++index) {
      dirty_before[index] = LoadU64(base, device + index * sizeof(uint64_t));
    }
    for (uint32_t index = 0; index < transform_before.size(); ++index) {
      transform_before[index] =
          LoadU32(base, device + kReplayVertexTransformConstantsOffset + index * sizeof(uint32_t));
    }
    shader_bindings = CaptureNativeShaderBindings(device);
  }
  command.dirty_state = ConsumeNativeDrawDirtyState(base, device);

  if (trace_gbuffer_submission) {
    const uint64_t constants_hash_after = XXH3_64bits(
        GuestPointer(base, device + kReplayShaderConstantsOffset), kReplayShaderConstantsSize);
    const uint64_t transform_hash_after =
        XXH3_64bits(GuestPointer(base, device + kReplayVertexTransformConstantsOffset),
                    kReplayVertexTransformConstantsSize);
    std::array<uint64_t, 5> dirty_after{};
    for (uint32_t index = 0; index < dirty_after.size(); ++index) {
      dirty_after[index] = LoadU64(base, device + index * sizeof(uint64_t));
    }
    const uint32_t submitted_frame = LoadU32(base, device + kSubmittedFrameOffset);
    REXLOG_INFO(
        "gta4-native-cause: point=gbuffer-title-submit frame={} draw={} "
        "caller={:08X} device={:08X} primitive={} base={} start={} indices={} "
        "vs-handle={:08X} ps-handle={:08X} vdecl={:08X} ib={:08X} "
        "constants={:016X}->{:016X}:{} transform={:016X}->{:016X}:{} "
        "dirty={:016X},{:016X},{:016X},{:016X},{:016X}->"
        "{:016X},{:016X},{:016X},{:016X},{:016X} "
        "c8={:08X},{:08X},{:08X},{:08X} "
        "c9={:08X},{:08X},{:08X},{:08X} "
        "c10={:08X},{:08X},{:08X},{:08X} "
        "c11={:08X},{:08X},{:08X},{:08X}",
        submitted_frame, call, command.caller, device, command.primitive_type, command.base_vertex,
        command.start_index, command.index_count, shader_bindings.vertex_shader,
        shader_bindings.pixel_shader, LoadU32(base, device + kVertexDeclarationOffset),
        LoadU32(base, device + kIndexBufferOffset), constants_hash_before, constants_hash_after,
        constants_hash_before == constants_hash_after, transform_hash_before, transform_hash_after,
        transform_hash_before == transform_hash_after, dirty_before[0], dirty_before[1],
        dirty_before[2], dirty_before[3], dirty_before[4], dirty_after[0], dirty_after[1],
        dirty_after[2], dirty_after[3], dirty_after[4], transform_before[0], transform_before[1],
        transform_before[2], transform_before[3], transform_before[4], transform_before[5],
        transform_before[6], transform_before[7], transform_before[8], transform_before[9],
        transform_before[10], transform_before[11], transform_before[12], transform_before[13],
        transform_before[14], transform_before[15]);
  }
  temporal_host::Draw(base,command.device);
  SubmitNativeCommand(command);
}

#include "gta4_scene_clear.inc"

static void PublishClear(uint8_t* base, ClearCommand command, const ResolveRectangle& rectangle,
                         const gta4::scene_producer::AttachmentState* state, AttachmentSource source) {
  const auto device = command.device;
  if (state ? !state->view || !state->view->depth.handle : !LoadU32(base, device + kDepthStencilOffset))
    command.flags &= ~uint32_t(0x30);
  if (!command.flags) return;
  const auto coordinate = [&](size_t lane, uint32_t offset) {
    return TruncateViewportCoordinate(std::bit_cast<float>(state ? state->viewport[lane] : LoadU32(base, device + offset)));
  };
  const int32_t viewport_x = coordinate(0, 12640);
  const int32_t viewport_y = coordinate(1, 12644);
  const int32_t viewport_width = coordinate(2, 12648);
  const int32_t viewport_height = coordinate(3, 12652);

  int32_t left = std::max(rectangle.left, viewport_x);
  int32_t top = std::max(rectangle.top, viewport_y);
  int32_t right = std::min(rectangle.right, int32_t(uint32_t(viewport_x) + uint32_t(viewport_width)));
  int32_t bottom = std::min(rectangle.bottom, int32_t(uint32_t(viewport_y) + uint32_t(viewport_height)));
  if (state ? state->scissor_enabled : LoadU32(base, device + 11848) != 0) {
    left = std::max(left, state ? state->scissor[0] : int32_t(LoadU32(base, device + 12668)));
    top = std::max(top, state ? state->scissor[1] : int32_t(LoadU32(base, device + 12672)));
    right = std::min(right, state ? state->scissor[2] : int32_t(LoadU32(base, device + 12676)));
    bottom = std::min(bottom, state ? state->scissor[3] : int32_t(LoadU32(base, device + 12680)));
  }
  if (right <= left || bottom <= top) {
    return;
  }

  command.left = left;
  command.top = top;
  command.right = right;
  command.bottom = bottom;
  command.dirty_state = ConsumeNativeDrawDirtyState(base, device);
  SubmitAttachment(command,state,source);
  StoreU8(base, device + 10941, LoadU8(base, device + 10941) | uint8_t(4));
  StoreU64(base, device + 16, LoadU64(base, device + 16) | uint64_t(0x00020000));
}

static void ClearRagePass(PPCContext& ctx,uint8_t* base,bool rectangular) {
  const auto request=scene_clear::Read(ctx,base,rectangular);
  const auto state=gta4::scene_producer::AttachmentFor(base,request.device);
  if (state.view) {
    ClearCommand command;
    command.device=request.device; command.flags=request.flags;
    command.depth_bits=std::bit_cast<uint64_t>(request.depth); command.stencil=request.stencil;
    std::copy(request.color.begin(),request.color.end(),command.color_bits);
    const auto rect=request.rectangle?*request.rectangle:scene_clear::Extent(base,request.device,*state.view);
    PublishClear(base,command,rect,&state,AttachmentSource::kRagePass);
  } else REXLOG_ERROR("gta4-scene-source: clear without a published view device={:08X}",request.device);
  ctx.r3.u64=request.device;
  ctx.f1.f64=request.depth;
}

extern "C" void sub_828BF120(PPCContext& ctx,uint8_t* base) {
  if (DirectSceneAttachment()) ClearRagePass(ctx,base,false);
  else __imp__sub_828BF120(ctx,base);
}
extern "C" void sub_828BF930(PPCContext& ctx,uint8_t* base) {
  if (DirectSceneAttachment()) ClearRagePass(ctx,base,true);
  else __imp__sub_828BF930(ctx,base);
}

extern "C" void sub_82A457B0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) return __imp__sub_82A457B0(ctx,base);
  const uint32_t device=ctx.r3.u32, rectangle=ctx.r5.u32, color=ctx.r6.u32;
  if (!device || !rectangle) return;
  ClearCommand command;
  command.device=device; command.flags=ctx.r4.u32; command.stencil=ctx.r8.u32;
  command.depth_bits=std::bit_cast<uint64_t>(ctx.f1.f64);
  for (size_t i=0;i<std::size(command.color_bits);++i)
    command.color_bits[i]=LoadU32(base,color ? color+i*sizeof(uint32_t) : kRetailNullClearColorGlobal);
  const bool direct=DirectSceneAttachment();
  gta4::scene_producer::AttachmentState state;
  if(direct) state=gta4::scene_producer::AttachmentFor(base,device);
  PublishClear(base,command,LoadResolveRectangle(base,rectangle),direct?&state:nullptr,AttachmentSource::kDevice);
}

// sub_828BF420 (generated gta4_recomp.65.cpp:27837) caps the title at two
// queued swaps by re-polling sub_82A46D70 (QueryBufferStatus, .81.cpp:19346:
// status+8 = device+16544 - device+16552) in a tight loop at 0x828BF474-0x828BF488
// until the value drops below 2. device+16552 (swaps retired) is advanced by the
// guest interrupt-side swap retirement (sub_82A46098, .81.cpp:17462-17468) and by
// the Metal scene worker after it consumes a title frame (gta4_metal
// scene_runtime.mm), both on other threads, so the retail loop busy-spins the
// render thread. For that loop's re-poll call only (lr 0x828BF480), block in the
// kernel on the guest word with os_sync_wait_on_address until it changes; both
// writers wake it. The stores and returned status are those of the unmodified
// function, and each call is bounded so the retail loop still re-polls.
namespace {
constexpr uint32_t kSwapsRetiredOffset = 16552;
// One wait never outlasts this; a write without a wake costs at most one slice.
constexpr uint64_t kSwapWaitSliceNs = 1'000'000;
constexpr auto kSwapWaitCallBound = std::chrono::milliseconds(8);

// Wait on / wake a 4-byte-aligned word. WaitOnWord returns 0 when woken or when
// the word no longer holds `expected`, and -1 with errno set otherwise
// (ETIMEDOUT and EINTR are the expected failures).
#if defined(__APPLE__)
void WakeAllOnWord(void* word) {
  os_sync_wake_by_address_all(word, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
}

int WaitOnWord(uint32_t* word, uint32_t expected, uint64_t timeout_ns) {
  return os_sync_wait_on_address_with_timeout(word, expected, sizeof(expected),
                                              OS_SYNC_WAIT_ON_ADDRESS_NONE,
                                              OS_CLOCK_MACH_ABSOLUTE_TIME, timeout_ns) < 0
             ? -1
             : 0;
}
#elif defined(__linux__)
// Shared (non-private) futex operations: guest memory is a shared mapping, and
// a shared futex is keyed by the backing page rather than the virtual address.
void WakeAllOnWord(void* word) {
  syscall(SYS_futex, word, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

int WaitOnWord(uint32_t* word, uint32_t expected, uint64_t timeout_ns) {
  const timespec timeout{static_cast<time_t>(timeout_ns / 1'000'000'000),
                         static_cast<long>(timeout_ns % 1'000'000'000)};
  if (syscall(SYS_futex, word, FUTEX_WAIT, expected, &timeout, nullptr, 0) == 0) return 0;
  return errno == EAGAIN ? 0 : -1;  // EAGAIN: the word already changed
}
#else
#error "WaitOnWord/WakeAllOnWord need a platform implementation"
#endif

void WakeSwapRetirementWaiters(uint8_t* base, uint32_t device) {
  void* word = GuestPointer(base, device + kSwapsRetiredOffset);
  if (reinterpret_cast<uintptr_t>(word) % sizeof(uint32_t) == 0)
    WakeAllOnWord(word);
}

void WaitForSwapRetirement(uint8_t* base, uint32_t device) {
  auto* word = reinterpret_cast<uint32_t*>(GuestPointer(base, device + kSwapsRetiredOffset));
  if (reinterpret_cast<uintptr_t>(word) % sizeof(uint32_t) != 0) {
    std::this_thread::sleep_for(std::chrono::microseconds(100));
    return;
  }
  const auto deadline = std::chrono::steady_clock::now() + kSwapWaitCallBound;
  for (;;) {
    // Sample the raw (big-endian) word once: the kernel compares against
    // exactly this value, so a write between the check and the wait is never
    // lost; it just makes the wait return immediately.
    const uint32_t raw = __atomic_load_n(word, __ATOMIC_ACQUIRE);
    if (LoadU32(base, device + 16544) - __builtin_bswap32(raw) < 2) return;
    if (std::chrono::steady_clock::now() >= deadline) return;
    if (WaitOnWord(word, raw, kSwapWaitSliceNs) < 0 && errno != ETIMEDOUT && errno != EINTR)
      std::this_thread::sleep_for(std::chrono::microseconds(100));  // never degrade to a spin
  }
}
}  // namespace

extern "C" void sub_82A46D70(PPCContext& ctx, uint8_t* base) {
  if (ctx.lr == 0x828BF480)
    WaitForSwapRetirement(base, ctx.r3.u32);
  __imp__sub_82A46D70(ctx, base);
}

// Guest swap retirement (r3 = device): runs unmodified, then wakes any render
// thread blocked above on device+16552.
extern "C" void sub_82A46098(PPCContext& ctx, uint8_t* base) {
  const uint32_t device = ctx.r3.u32;
  __imp__sub_82A46098(ctx, base);
  WakeSwapRetirementWaiters(base, device);
}

// The command-buffer callback swap retirement (registered by sub_82A46330 at
// .81.cpp:17936; increments +16552 at .81.cpp:17719-17725) finds its device as
// *(*0x8200078C) (.81.cpp:17556-17562), not from r3. Wake that device's word.
extern "C" void sub_82A46198(PPCContext& ctx, uint8_t* base) {
  __imp__sub_82A46198(ctx, base);
  if (const uint32_t slot = LoadU32(base, 0x8200078C))
    if (const uint32_t device = LoadU32(base, slot)) WakeSwapRetirementWaiters(base, device);
}

extern "C" void sub_82A46DA0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A46DA0(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  uint32_t behavior = LoadU32(base, device + 22280);
  if (ctx.r4.u32) {
    behavior |= 4;
  } else {
    behavior &= ~uint32_t(4);
  }
  StoreU32(base, device + 22280, behavior);
}

extern "C" void sub_8247BD88(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_8247BD88(ctx, base);
    return;
  }

  const bool watching = g_tv_watching.load(std::memory_order_relaxed);
  const uint32_t script_context = ctx.r3.u32;
  const uint32_t arguments = script_context ? LoadU32(base, script_context + 8) : 0;
  std::array<uint32_t, 8> raw{};
  if (arguments) {
    for (uint32_t index = 0; index < raw.size(); ++index) {
      raw[index] = LoadU32(base, arguments + index * sizeof(uint32_t));
    }
  }
  const uint64_t sequence =
      watching ? g_tv_script_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
  if (watching) {
    g_tv_last_rect_sequence.store(sequence, std::memory_order_relaxed);
  }

  __imp__sub_8247BD88(ctx, base);

  if (watching && ConsumeTvEventTraceBudget()) {
    REXLOG_INFO(
        "gta4-tv-script-background: session={} sequence={} caller={:08X} "
        "context={:08X} arguments={:08X} rect-bits={:08X},{:08X},{:08X},{:08X} "
        "rgba={:08X},{:08X},{:08X},{:08X}",
        g_tv_session_id.load(std::memory_order_relaxed), sequence, uint32_t(ctx.lr), script_context,
        arguments, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7]);
  }
}

extern "C" void sub_8247BED8(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_8247BED8(ctx, base);
    return;
  }

  const bool watching = g_tv_watching.load(std::memory_order_relaxed);
  const uint32_t script_context = ctx.r3.u32;
  const uint32_t arguments = script_context ? LoadU32(base, script_context + 8) : 0;
  std::array<uint32_t, 9> raw{};
  if (arguments) {
    for (uint32_t index = 0; index < raw.size(); ++index) {
      raw[index] = LoadU32(base, arguments + index * sizeof(uint32_t));
    }
  }
  const uint64_t sequence =
      watching ? g_tv_script_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
  if (watching) {
    g_tv_last_movie_sequence.store(sequence, std::memory_order_relaxed);
  }

  __imp__sub_8247BED8(ctx, base);

  if (watching && ConsumeTvEventTraceBudget()) {
    REXLOG_INFO(
        "gta4-tv-script-draw: session={} sequence={} caller={:08X} context={:08X} "
        "arguments={:08X} rect-rotation-bits={:08X},{:08X},{:08X},{:08X},{:08X} "
        "rgba={:08X},{:08X},{:08X},{:08X}",
        g_tv_session_id.load(std::memory_order_relaxed), sequence, uint32_t(ctx.lr), script_context,
        arguments, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7], raw[8]);
  }
}

extern "C" void sub_827BB138(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_827BB138(ctx, base);
    return;
  }

  const bool watching = g_tv_watching.load(std::memory_order_relaxed);
  const uint32_t player = ctx.r3.u32;
  const uint32_t binding_caller = uint32_t(ctx.lr);
  ObserveTvBinding(base, player, binding_caller, false, 0);
  const uint32_t decoder = player ? LoadU32(base, player) : 0;
  const uint32_t frame_table = player ? LoadU32(base, player + 8) : 0;
  const uint32_t draw_parameters = player ? LoadU32(base, player + 104) : 0;
  const uint32_t plane_y = player ? LoadU32(base, player + 108) : 0;
  const uint32_t plane_cr = player ? LoadU32(base, player + 112) : 0;
  const uint32_t plane_cb = player ? LoadU32(base, player + 116) : 0;
  const uint32_t plane_a = player ? LoadU32(base, player + 120) : 0;
  const uint32_t state_96 = player ? LoadU8(base, player + 96) : 0;
  const uint32_t state_97 = player ? LoadU8(base, player + 97) : 0;
  const uint32_t state_98 = player ? LoadU8(base, player + 98) : 0;
  const uint32_t state_99 = player ? LoadU8(base, player + 99) : 0;
  const uint32_t state_100 = player ? LoadU8(base, player + 100) : 0;
  const uint64_t sequence =
      watching ? g_tv_script_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1 : 0;

  __imp__sub_827BB138(ctx, base);

  const uint32_t result = ctx.r3.u32;
  ObserveTvBinding(base, player, binding_caller, true, result);
  if (watching) {
    g_tv_last_bink_sequence.store(sequence, std::memory_order_relaxed);
    g_tv_last_bink_result.store(result, std::memory_order_relaxed);
  }
  if (watching && ConsumeTvEventTraceBudget()) {
    const char* reason = result       ? "effect-binding-applied"
                         : !player    ? "no-player"
                         : !decoder   ? "no-decoder"
                         : !state_100 ? "not-ready"
                                      : "resource-unavailable";
    REXLOG_INFO(
        "gta4-tv-bink-draw-result: session={} sequence={} movie={} caller={:08X} "
        "player={:08X} decoder={:08X} frame-table={:08X} parameters={:08X} "
        "state={},{},{},{},{} parameter-ids={:08X},{:08X},{:08X},{:08X} "
        "result={} reason={}",
        g_tv_session_id.load(std::memory_order_relaxed), sequence,
        g_tv_last_movie_sequence.load(std::memory_order_relaxed), uint32_t(ctx.lr), player, decoder,
        frame_table, draw_parameters, state_96, state_97, state_98, state_99, state_100, plane_y,
        plane_cr, plane_cb, plane_a, result, reason);
  }
}

#include "gta4_scene_target_outputs.inc"

extern "C" void sub_82272240(PPCContext& ctx, uint8_t* base) {
  if (DirectSceneAttachment()) scene_target_outputs::AtlasTile(ctx, base);
  else __imp__sub_82272240(ctx, base);
}
extern "C" void sub_824F6EA8(PPCContext& ctx, uint8_t* base) {
  if (DirectSceneAttachment()) scene_target_outputs::MipChain(ctx, base);
  else __imp__sub_824F6EA8(ctx, base);
}
extern "C" void sub_828C1228(PPCContext& ctx, uint8_t* base) {
  if (DirectSceneAttachment()) scene_target_outputs::CloseTiledTargets(ctx, base);
  else __imp__sub_828C1228(ctx, base);
}
extern "C" void sub_828DAD60(PPCContext& ctx, uint8_t* base) {
  if (DirectSceneAttachment()) scene_target_outputs::RenderTargetMip(ctx, base);
  else __imp__sub_828DAD60(ctx, base);
}
extern "C" void sub_828DB160(PPCContext& ctx, uint8_t* base) {
  if (DirectSceneAttachment()) scene_target_outputs::RenderTargetBlit(ctx, base);
  else __imp__sub_828DB160(ctx, base);
}

extern "C" void sub_828C15C8(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_828C15C8(ctx, base);
    return;
  }

  const bool watching = g_tv_watching.load(std::memory_order_relaxed);
  const uint32_t fade = ctx.r3.u32;
  const uint32_t fade_amount_bits = fade ? LoadU32(base, fade) : 0;
  const uint32_t fade_color = fade ? LoadU32(base, fade + 8) : 0;
  const uint32_t fade_flags = fade ? LoadU32(base, fade + 12) : 0;
  const bool previous_active = g_tv_final_path_active;
  const uint32_t previous_resolve_count = g_tv_final_resolve_count;
  const uint64_t previous_sequence = g_tv_final_sequence;
  const uint64_t sequence =
      watching ? g_tv_script_event_sequence.fetch_add(1, std::memory_order_relaxed) + 1 : 0;
  g_tv_final_path_active = watching;
  g_tv_final_resolve_count = 0;
  g_tv_final_sequence = sequence;

  if (DirectSceneAttachment()) scene_target_outputs::Present(ctx, base);
  else __imp__sub_828C15C8(ctx, base);

  const uint32_t resolve_count = g_tv_final_resolve_count;
  if (watching && ConsumeTvEventTraceBudget()) {
    const char* path = !resolve_count ? "direct-present"
                       : fade         ? "fade-resolve"
                                      : "ordinary-resolve";
    REXLOG_INFO(
        "gta4-tv-final-path: session={} sequence={} movie={} rect={} bink={}:{} "
        "caller={:08X} fade={:08X} fade-amount-bits={:08X} "
        "fade-color={:08X} fade-flags={:08X} resolves={} path={}",
        g_tv_session_id.load(std::memory_order_relaxed), sequence,
        g_tv_last_movie_sequence.load(std::memory_order_relaxed),
        g_tv_last_rect_sequence.load(std::memory_order_relaxed),
        g_tv_last_bink_sequence.load(std::memory_order_relaxed),
        g_tv_last_bink_result.load(std::memory_order_relaxed), uint32_t(ctx.lr), fade,
        fade_amount_bits, fade_color, fade_flags, resolve_count, path);
  }

  g_tv_final_path_active = previous_active;
  g_tv_final_resolve_count = previous_resolve_count;
  g_tv_final_sequence = previous_sequence;
}

extern "C" void sub_826273A0(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_826273A0(ctx, base);
    return;
  }

  // Complete retail behavior: this function is exactly the one-byte commit
  // used by MUTE_GAMEWORLD_AND_POSITIONED_RADIO_FOR_TV.
  const bool watching = ctx.r4.u8 != 0;
  StoreU8(base, kTvMuteGlobal, ctx.r4.u8);

  const bool was_watching = g_tv_watching.exchange(watching, std::memory_order_relaxed);
  if (watching == was_watching) {
    return;
  }
  if (watching) {
    const uint64_t session = g_tv_session_id.fetch_add(1, std::memory_order_relaxed) + 1;
    g_tv_trace_present_remaining.store(kTvTracePresentBudget, std::memory_order_relaxed);
    g_tv_trace_event_remaining.store(kTvTraceEventBudget, std::memory_order_relaxed);
    g_tv_last_movie_sequence.store(0, std::memory_order_relaxed);
    g_tv_last_rect_sequence.store(0, std::memory_order_relaxed);
    g_tv_last_bink_sequence.store(0, std::memory_order_relaxed);
    g_tv_last_bink_result.store(0, std::memory_order_relaxed);
    REXLOG_INFO(
        "gta4-tv-session: event=begin session={} guest-global={:08X} "
        "present-budget={} event-budget={}",
        session, kTvMuteGlobal, kTvTracePresentBudget, kTvTraceEventBudget);
  } else {
    const uint64_t session = g_tv_session_id.load(std::memory_order_relaxed);
    g_tv_trace_present_remaining.store(0, std::memory_order_relaxed);
    g_tv_trace_event_remaining.store(0, std::memory_order_relaxed);
    REXLOG_INFO("gta4-tv-session: event=end session={} guest-global={:08X}", session,
                kTvMuteGlobal);
  }
}

extern "C" void sub_82A467D8(PPCContext& ctx, uint8_t* base) {
  if (!IsNativeMode()) {
    __imp__sub_82A467D8(ctx, base);
    return;
  }

  const uint32_t device = ctx.r3.u32;
  const uint32_t submitted_frame = LoadU32(base, device + kSubmittedFrameOffset) + 1;
  StoreU32(base, device + kSubmittedFrameOffset, submitted_frame);
  StoreU8(base, device + 10941, LoadU8(base, device + 10941) & uint8_t(0xEF));
  StoreAllDirty(base, device);

  PresentCommand command{};
  command.device = device;
  command.frontbuffer_texture = ctx.r4.u32;
  if (command.frontbuffer_texture) {
    for (uint32_t index = 0; index < std::size(command.frontbuffer_fetch); ++index) {
      command.frontbuffer_fetch[index] =
          LoadU32(base, command.frontbuffer_texture + 28 + index * sizeof(uint32_t));
    }
  }
  command.diagnostic_present_id = g_tv_present_id.fetch_add(1, std::memory_order_relaxed) + 1;
  command.diagnostic_tv_session_id = g_tv_session_id.load(std::memory_order_relaxed);
  command.diagnostic_tv_final_sequence = g_tv_final_sequence;
  command.diagnostic_tv_movie_sequence = g_tv_last_movie_sequence.load(std::memory_order_relaxed);
  command.diagnostic_tv_rect_sequence = g_tv_last_rect_sequence.load(std::memory_order_relaxed);
  command.diagnostic_tv_bink_sequence = g_tv_last_bink_sequence.load(std::memory_order_relaxed);
  command.diagnostic_tv_bink_result = g_tv_last_bink_result.load(std::memory_order_relaxed);
  command.diagnostic_guest_caller = ctx.lr;
  command.diagnostic_origin = ctx.lr == kMainPresentCaller     ? 1
                              : ctx.lr == kWorkerPresentCaller ? 2
                                                               : 0;
  command.diagnostic_persisted_texture = device + kPersistedPresentTextureOffset;
  for (uint32_t index = 0; index < std::size(command.diagnostic_persisted_fetch); ++index) {
    command.diagnostic_persisted_fetch[index] =
        LoadU32(base, command.diagnostic_persisted_texture + 28 + index * sizeof(uint32_t));
  }
  if (command.frontbuffer_texture) {
    command.diagnostic_requested_descriptor_hash =
        XXH3_64bits(GuestPointer(base, command.frontbuffer_texture), kPresentDescriptorSize);
  }
  command.diagnostic_persisted_descriptor_hash =
      XXH3_64bits(GuestPointer(base, command.diagnostic_persisted_texture), kPresentDescriptorSize);
  command.diagnostic_descriptor_equal =
      command.frontbuffer_texture != 0 &&
      std::memcmp(GuestPointer(base, command.frontbuffer_texture),
                  GuestPointer(base, command.diagnostic_persisted_texture),
                  kPresentDescriptorSize) == 0;
  command.diagnostic_device_flag_10941 = LoadU8(base, device + kPresentFlag10941Offset);
  command.diagnostic_device_flag_10942 = LoadU8(base, device + kPresentFlag10942Offset);
  command.diagnostic_trace =
      g_tv_watching.load(std::memory_order_relaxed) && ConsumeTvPresentTraceBudget();
  command.diagnostic_force_content_probe = command.diagnostic_trace;
  {
    std::lock_guard lock(g_native_resolution_mutex);
    command.width = g_native_resolution.render_width;
    command.height = g_native_resolution.render_height;
    command.display_width = g_native_resolution.display_width;
    command.display_height = g_native_resolution.display_height;
  }
  command.submitted_frame = submitted_frame;
  if (const uint64_t dropped = GetNativeLightTraceDroppedRecords(); dropped) {
    static std::atomic<uint64_t> last_reported_drops{0};
    if (last_reported_drops.exchange(dropped, std::memory_order_relaxed) != dropped) {
      REXLOG_WARN(
          "gta4-native-light-trace: point=frame-completion frame={} dropped={} "
          "capture-complete=0",
          submitted_frame, dropped);
    }
  }
  if (command.diagnostic_trace) {
    const uint64_t requested_fetch_hash =
        XXH3_64bits(command.frontbuffer_fetch, sizeof(command.frontbuffer_fetch));
    const uint64_t persisted_fetch_hash =
        XXH3_64bits(command.diagnostic_persisted_fetch, sizeof(command.diagnostic_persisted_fetch));
    REXLOG_INFO(
        "gta4-tv-present-title: session={} present={} frame={} final={} movie={} "
        "rect={} bink={}:{} origin={} caller={:08X} "
        "device={:08X} requested={:08X} persisted={:08X} descriptor-equal={} "
        "descriptor-hash={:016X}/{:016X} fetch-hash={:016X}/{:016X} "
        "flags={:02X}/{:02X} force-probe={}",
        command.diagnostic_tv_session_id, command.diagnostic_present_id, command.submitted_frame,
        command.diagnostic_tv_final_sequence, command.diagnostic_tv_movie_sequence,
        command.diagnostic_tv_rect_sequence, command.diagnostic_tv_bink_sequence,
        command.diagnostic_tv_bink_result, TvPresentOriginName(command.diagnostic_origin),
        command.diagnostic_guest_caller, command.device, command.frontbuffer_texture,
        command.diagnostic_persisted_texture, command.diagnostic_descriptor_equal,
        command.diagnostic_requested_descriptor_hash, command.diagnostic_persisted_descriptor_hash,
        requested_fetch_hash, persisted_fetch_hash, command.diagnostic_device_flag_10941,
        command.diagnostic_device_flag_10942, command.diagnostic_force_content_probe);
  }
  g_last_present_frontbuffer.store(command.frontbuffer_texture, std::memory_order_relaxed);
  SubmitNativeCommand(command);
  ctx.r3.u32 = device;
}

#include "gta4_help_trace_hooks.inc"
#include "gta4_scene_identity.inc"
#include "gta4_scene_publication.inc"
#include "gta4_scene_resources.inc"
#include "gta4_fade_trace_hooks.inc"
#include "gta4_phone_trace_hooks.inc"

#include "gta4_scene_producer.inc"
#include "gta4_scene_state_writers.inc"
