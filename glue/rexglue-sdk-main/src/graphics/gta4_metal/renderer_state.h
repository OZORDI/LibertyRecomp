#pragma once
#include "renderer.h"
#include <optional>
#include "../gta4_native/scene/input.h"
#include "scene_capture.h"
#include "scene_renderer.h"
#include "scene_frame.h"
#include "scene_native_pass.h"
#include "scene_resource_tracking.h"
#include "resources.h"
#include "guest_state.h"
#include "../gta4_native/core/geometry.h"
#include "pass_contracts.h"
#include "post_processing.h"
#include "depth_of_field.h"
#include "sun_shafts.h"
#include "sun_lighting.h"
#include "modern_sky_probe.h"
#include "temporal/live.h"
#include "frame_work_qos.h"
#include "encoder_bindings.h"
#include "constant_upload_cache.h"
#include "profile_records.h"
#include "render_phase_stack.h"
#include "../../ui/metal/context.h"
#include "../../ui/metal/frame_ring.h"
#include "../gta4_native/modern_shader_policy.h"
#include "../gta4_native/modern_shader_diagnostics.h"
#include <rex/graphics/gta4_native/anti_aliasing_policy.h>
#include <rex/graphics/gta4_native/fire_escape_trace.h>
#include <rex/ui/presenter.h>
#include <array>
#include <condition_variable>
#include <mutex>
#include <unordered_map>
#include <vector>
#include <xxhash.h>
#include "pipeline_lookup_memo.h"

namespace rex::graphics::gta4_metal {
struct Renderer::State {
  const scene::ViewInput* operation_view = nullptr;
  SceneCapture scene_capture;
  SceneRenderer scene_renderer;
  std::shared_ptr<scene::Budget> frame_scene_budget=std::make_shared<scene::Budget>(67108864);
  std::shared_ptr<SceneFrameRecording> frame_scene;
  SceneFrameRecording::Statistics frame_scene_totals{};
  bool ConsumeScene(ScenePublicationPoint,uint64_t,std::string&);
  // Void pass-break callbacks can seal queued scene work. Latch any failure so
  // their caller cannot commit or accept more title work after a partial encode.
  std::string scene_failure;
  SceneResourceTracking scene_resource_tracking;
  uint64_t scene_occurrence = 0;
  uint64_t scene_allocation_diagnostics = 0;
  struct AuxiliaryVersion { __weak id<MTLTexture> image = nil; uint64_t serial = 0; };
  std::array<AuxiliaryVersion,64> scene_auxiliary_versions{};
  AuxiliaryVersion* SceneAuxiliary(id<MTLTexture> image) {
    for (auto& version : scene_auxiliary_versions) if (version.image == image) return &version;
    for (auto& version : scene_auxiliary_versions) if (!version.image) {
      version.image=image; version.serial=0; return &version;
    }
    return nullptr;
  }
  gta4_native::GpuPassOrigin execution_origin{};
  scene::Context scene_context{};
  struct Key {
    std::array<uint64_t,64> words{};
    bool operator==(const Key&) const = default;
  };
  struct KeyHash {
    size_t operator()(const Key& key) const { return size_t(XXH3_64bits(key.words.data(),sizeof(key.words))); }
  };
  struct Targets {
    std::array<std::shared_ptr<SurfaceResource>,gta4_native::kRenderTargetCount> colors{};
    std::shared_ptr<SurfaceResource> depth;
    uint32_t width=0,height=0,logical_width=0,logical_height=0,samples=1;
    uint32_t color_mask=0;
    bool temporal_motion=false,temporal_reactive=false,temporal_ui=false,temporal_jitter=false;
  };
  struct Pipeline {
    std::shared_ptr<ScenePipeline> request;
    ShaderMetadata vertex,pixel;
    bool has_pixel=false,temporal_variant=false;
    uint64_t variant=0;
    std::array<uint32_t,gta4_native::kVertexStreamCount> strides{};
  };
  bool cache_material_bindings=true;
  uint64_t scene_pressure_waits = 0;
  uint64_t skipped_pixel_constant_banks=0;
  std::shared_ptr<ui::metal::MetalContext> context;
  GuestMemory memory;
  ui::Presenter* presenter=nullptr;
  ResourceStore resources;
  std::shared_ptr<ShaderCache> stock,overrides,temporal_stock,temporal_overrides;
  std::shared_ptr<ScenePipelineMetrics> pipeline_metrics=std::make_shared<ScenePipelineMetrics>();
  temporal::Live temporal_scene;
  bool temporal_enabled=false,temporal_upscale=false,temporal_generation=false;
  // Last BeginScene the title actually issued; provisional scenes chain only
  // from a real one, so non-world frames never open scenes indefinitely.
  std::optional<gta4_native::TemporalCommand> last_temporal_begin;
  // A BeginScene that arrived while an earlier frame's scene was still being
  // drawn (the title's main thread runs ahead of its render thread). It opens
  // when its own frame's first draw arrives, never by cutting off the scene in
  // progress before that scene's composite.
  std::optional<gta4_native::TemporalCommand> pending_temporal_begin;
  PostProcessing post_processing;
  DepthOfField depth_of_field;
  SunShafts sun_shafts;
  SunLighting sun_lighting;
  id<MTLBuffer> fusion_tone_lut = nil;
  id<MTLBuffer> fusion_cloud_mask = nil;
  uint32_t fusion_cloud_width = 0, fusion_cloud_height = 0;
  bool fusion_cloud_ready = false;
  uint64_t fusion_cloud_serial = 0;
  uint32_t postfx_half_scene_handle = 0;
  // Width of the title's SHADOW_MAP_DIR; scales the sun-shadow PCF footprint.
  uint32_t sun_shadow_map_width = 0;
  ui::metal::FrameRing frames;
  ui::metal::FrameRing::Slot* frame=nullptr;
  id<MTLCommandBuffer> commands=nil;
  id<MTLLibrary> native_library=nil;
  std::array<id<MTLTexture>,4> fallback_textures{};
  id<MTLSamplerState> fallback_sampler=nil;
  id<MTLBuffer> default_vertex=nil;
  std::unordered_map<Key,Pipeline,KeyHash> pipelines;
  PipelineLookupMemo<Key, Pipeline> pipeline_lookup;
  bool cache_pipeline_lookup = true;
  uint64_t pipeline_lookups = 0, pipeline_lookup_hits = 0;
  std::unordered_map<Key,std::shared_ptr<SceneDepthState>,KeyHash> depth_states;
  std::unordered_map<std::string,id<MTLRenderPipelineState>> utility_pipelines;
  std::unordered_map<uint32_t,ShaderMetadata> shaders;
  std::unordered_map<uint32_t,VertexDeclaration> declarations;
  std::weak_ptr<const scene::LayoutInput> last_scene_layout;
  uint64_t last_scene_layout_identity = 0;
  std::array<gta4_native::SurfaceDescriptor,gta4_native::kRenderTargetCount> color_bindings{};
  gta4_native::SurfaceDescriptor depth_binding{};
  std::array<VertexStream,gta4_native::kVertexStreamCount> streams{};
  uint32_t vertex_shader=0,pixel_shader=0,declaration=0,index_buffer=0,device=0;
  uint64_t next_declaration=1,submitted=0,draws=0,resolves=0,clears=0;
  uint64_t declaration_definitions = 0, declaration_reuses = 0;
  // Bounded diagnostics: color slots, depth, extent, or an external pass break.
  std::array<uint64_t, 128> pass_breaks{};
  uint32_t pass_details_logged = 0;
  uint64_t frame_draws=0,frame_geometry=0,frame_resolves=0,frame_clears=0;
  struct TargetObservation {
    uint64_t draws = 0;
    uint32_t color = 0, depth = 0, width = 0, height = 0;
    uint32_t logical_width = 0, logical_height = 0, samples = 0;
    uint32_t depth_width = 0, depth_height = 0;
    std::array<float, 6> viewport{};
  };
  std::array<TargetObservation, size_t(gta4_native::RenderPhase::kCompositePostFx) + 1> target_observations{};
  bool traced_scene = false;
  uint64_t content_serial=0;
  uint64_t frame_first_content_serial=0,postfx_explicit_resolves=0;
  uint64_t resolve_skips=0, resolve_initializations_merged=0,resolve_image_exchanges=0;
  id<MTLBuffer> readback_buffer=nil;
  std::shared_ptr<TextureResource> PrepareTexture(uint32_t handle,
      const xenos::xe_gpu_texture_fetch_t&,std::string&);
  bool ResolveClears(const gta4_native::ResolveCommand&,std::string&);
  gta4_native::ModernShaderFramePolicy modern;
  gta4_native::ModernShaderDiagnostics modern_diagnostics;
  ModernSkyProbe sky_probe;
  enum class ModernProbeStage : uint8_t {
    kFogBefore, kFogAfter, kCompositeInput, kCompositeAfter, kTemporalInput,
    kTemporalOutput, kPostFxInput, kPostFxOutput, kTitleFrontbuffer, kTemporalFinal, kMailbox,
    kDofHalf, kDofDepth, kDofMask, kDofStipple, kDofBokeh, kDofTent, kDofCombine, kCount
  };
  std::array<uint32_t,size_t(ModernProbeStage::kCount)> modern_probe_counts{};
  void ProbeModernImage(id<MTLTexture>, ModernProbeStage, uint64_t shader = 0,
                        uint32_t handle = 0, uint64_t generation = 0);
  uint64_t diagnostic_command = 0;
  std::string_view diagnostic_point = "submit";
  uint32_t diagnostic_texture_stage = UINT32_MAX, diagnostic_texture_handle = 0;
  void TraceCommandFailure(std::span<const std::byte>, std::string_view);
  gta4_native::ShaderOverrideMode override_mode=gta4_native::ShaderOverrideMode::kPair;
  gta4_native::AntiAliasingMode anti_aliasing=gta4_native::AntiAliasingMode::kOff;
  gta4_native::EnvironmentalDataV2 environment{};
  RenderPhaseStack phases;
  Targets active_targets;
  bool cache_encoder_state = true;
  bool profile_enabled = false,cadence_active=false;
  uint64_t record_begin_ns=0,frame_slot_wait_ns=0,cadence_skip_reports=0;
  uint64_t profile_origin_ns = 0;
  ResolveProfile resolve_profile;
  void ProfileRead(const std::shared_ptr<TextureResource>& texture,uint32_t kind);
  void FinishResolveProfile();
  bool ready=false;
  bool capture_attempted = false, capture_active = false;
  gta4_native::FireTraceContext fire_context{};
  bool fire_active = false, fire_hud_seen = false;
  uint64_t fire_capture = 0, fire_draw = 0, fire_snapshot = 0;
  uint64_t fire_bytes = 0, fire_draw_bytes = 0, fire_disk_bytes = 0;
  uint64_t fire_material_draws = 0;
  uint64_t fire_scan = 0;
  uint32_t fire_detail_first = 0, fire_detail_last = 0;
  uint64_t fire_detail_pixel_shader = 0;
  bool fire_detail_shader_match = false;
  id<MTLComputePipelineState> fire_scan_pipeline = nil, fire_sample_pipeline = nil;
  std::string fire_request;
  Targets fire_last_targets;
  void FireAdvance(uint32_t guest_frame);
  void FireSnapshot(id<MTLTexture>, std::string_view label, uint32_t handle = 0,
                    bool per_draw = false, bool full = false);
  void FireTargets(const Targets&, std::string_view label, bool per_draw = false);
  void FireBeforeDraw(const Targets&, const FixedState&, const Pipeline&, const scene::Input&,
                      uint32_t primitive, uint32_t count, int32_t base_vertex);
  void FireAfterDraw(const Targets&);
  void FirePhase(const gta4_native::RenderPhaseMarkerCommand&);
  void FireInspect(id<MTLTexture>, std::string_view label, uint32_t handle, uint64_t draw);
  void FireInspectTargets(const Targets&, std::string_view label);
  bool FireDetailed() const;
  FrameWorkQos frame_qos;
  bool qos_announced = false;
  std::vector<std::shared_ptr<SurfaceResource>> pending_clears;
  uint64_t clear_load_folds = 0, clear_materializations = 0;
  bool MaterializePendingClears(std::string& error, const SurfaceResource* only = nullptr);
  void ConsumePendingClear(const std::shared_ptr<SurfaceResource>& surface);


  State(std::shared_ptr<ui::metal::MetalContext>,memory::Memory*,ui::Presenter*);
  bool Begin(std::string& error);
  void EndRender();
  bool Flush(bool wait,std::string& error);
  bool CaptureTargets(const scene::ViewInput&,uint32_t color_mask,bool depth,Targets&,std::string&);
  Pipeline* DrawPipeline(const Targets&,const FixedState&,const VertexDeclaration&,bool up,uint32_t stride,std::string&);
  std::shared_ptr<SceneDepthState> DescribeDepthState(const FixedState&,bool attachment,std::string&);
  id<MTLDepthStencilState> DepthState(const FixedState&,bool attachment,std::string&);
  bool CaptureSceneInput(const scene::Input&, std::string&);
  // Level 1 lean record path (scene_lean.mm); kIneligible leaves no effect.
  enum class LeanResult { kIneligible, kRecorded, kFailed };
  LeanResult RecordLeanDraw(const scene::Input&, const SceneDraw&, uint32_t requested_colors,
                            uint32_t draw_depth, const Targets&, std::string&);
  bool UseSceneLayout(const std::shared_ptr<const scene::LayoutInput>&, std::string&);
  bool CaptureLegacyDraw(const gta4_native::CommandHeader&, std::span<const std::byte>, std::string&);
  bool Clear(const gta4_native::ClearCommand&,std::string&);
  bool ClearSurface(const std::shared_ptr<SurfaceResource>&,uint32_t aspects,
      const gta4_native::ResolveRectangle&,const std::array<float,4>&,float depth,uint32_t stencil,std::string&);
  bool ResolveWithTemporal(const gta4_native::ResolveCommand&,std::string&);
  bool Resolve(const gta4_native::ResolveCommand&,std::string&);
  bool Handoff(const gta4_native::DepthSurfaceHandoffCommand&,std::string&);
  bool Present(const gta4_native::PresentCommand&,std::string&);
  bool Readback(const gta4_native::TextureLockCommand&,gta4_native::TextureLockResult&,std::string&);
  id<MTLRenderPipelineState> Utility(const char*,MTLPixelFormat,MTLPixelFormat,uint32_t,std::string&);
  bool CopyColor(id<MTLTexture>,id<MTLTexture>,std::string&);
  gta4_native::RenderPhase Phase() const {return phases.phase();}
};
}  // namespace rex::graphics::gta4_metal
