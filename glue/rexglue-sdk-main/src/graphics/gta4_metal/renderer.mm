#include "renderer_state.h"
#include <chrono>
#include <charconv>
#include "hot_cvars.h"
#include "../gta4_native/modern_shader_options.h"
#include "metal_native_library.h"
#include <rex/graphics/gta4_native/lighting_semantics.h>
#include <rex/cvar.h>
#include <rex/diagnostics/policy.h>
#include <rex/logging.h>
#include <dispatch/dispatch.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>

REXCVAR_DEFINE_UINT32(gta4_metal_profile_delay_seconds, 0, "GPU/Diagnostics", "Delay before bounded Metal scope records");
REXCVAR_DEFINE_UINT32(gta4_metal_profile_duration_seconds, 0, "GPU/Diagnostics", "Opt-in Metal scope record interval, at most thirty seconds");
REXCVAR_DEFINE_BOOL(gta4_metal_profile_stages,false,"GPU/Diagnostics","Sample native pass GPU timestamps on sparse frames in the profiling window");
REXCVAR_DEFINE_BOOL(gta4_metal_profile_cadence,false,"GPU/Diagnostics","Bounded real-frame and GPU-completion timing without per-draw profiling");
REXCVAR_DEFINE_BOOL(gta4_metal_exchange_resolve_clear,true,"GPU","Transfer a full resolve image when its original source is fully cleared");
REXCVAR_DEFINE_BOOL(gta4_metal_cache_material_bindings,true,"GPU","Reuse prepared immutable asset texture/sampler bindings");
REXCVAR_DEFINE_BOOL(gta4_metal_cache_pipeline_lookup, true, "GPU", "Reuse recent exact pipeline keys before the full cache lookup");
REXCVAR_DEFINE_BOOL(gta4_metal_cache_encoder_state, true, "GPU", "Reuse unchanged state in one Metal encoder");
REXCVAR_DEFINE_BOOL(gta4_metal_foreground_qos, true, "GPU", "Bound recording work to foreground QoS");
REXCVAR_DEFINE_BOOL(gta4_metal_fold_full_clears, true, "GPU", "Fold full clears into the next attachment use");
REXCVAR_DEFINE_BOOL(gta4_metal_async_pipelines, true, "GPU", "Overlap title pipeline creation with draw resource preparation");
REXCVAR_DEFINE_BOOL(gta4_metal_prepare_textures, true, "GPU", "Decode owned texture snapshots on bounded workers");
REXCVAR_DEFINE_STRING(gta4_metal_capture_path, "", "GPU/Diagnostics", "Optional Xcode .gputrace destination for one title submission");
REXCVAR_DEFINE_UINT32(gta4_metal_capture_delay_seconds, 60, "GPU/Diagnostics", "Delay before the opt-in Xcode Metal GPU capture");
REXCVAR_DEFINE_BOOL(gta4_metal_capture_autostart, true, "GPU/Diagnostics", "Automatically arm the optional Xcode capture after its delay");
namespace { std::atomic<bool> g_metal_capture_requested{false}; }
extern "C" __attribute__((visibility("default"))) int rex_gta4_metal_capture_start() {
  g_metal_capture_requested.store(true, std::memory_order_release); return 1;
}
namespace rex::graphics::gta4_metal {
std::atomic<float> g_shadow_softness{1.0f};
void RefreshHotCvars() {
  // Defined by the title (gta4_app.cpp) with the other shadow settings.
  const double softness = rex::cvar::Query<double>("gta4_shadow_softness");
  g_shadow_softness.store(std::isfinite(softness) && softness > 0.0 ? float(softness) : 1.0f,
                          std::memory_order_relaxed);
  const auto finite_or = [](double value, float fallback) {
    return std::isfinite(value) ? float(value) : fallback;
  };
  auto& sun = g_sun_lighting_cvars;
  const auto anisotropy = rex::cvar::GetFlagByName("gta4_anisotropic_filtering");
  uint32_t rate = 1;
  std::from_chars(anisotropy.data(), anisotropy.data() + anisotropy.size(), rate);
  sun.anisotropy.store(std::clamp(rate, 1u, 16u), std::memory_order_relaxed);
  sun.enabled.store(rex::cvar::Query<bool>("gta4_modern_sun_shadows"), std::memory_order_relaxed);
  sun.contact_shadows.store(rex::cvar::Query<bool>("gta4_contact_shadows"), std::memory_order_relaxed);
  sun.gtao.store(rex::cvar::Query<bool>("gta4_gtao"), std::memory_order_relaxed);
  sun.ao_radius.store(finite_or(rex::cvar::Query<double>("gta4_gtao_radius"), 1.5f), std::memory_order_relaxed);
  sun.ao_strength.store(finite_or(rex::cvar::Query<double>("gta4_gtao_strength"), 1.0f), std::memory_order_relaxed);
  sun.draw_distance.store(finite_or(rex::cvar::Query<double>("gta4_shadow_draw_distance"), 1000.0f),
                          std::memory_order_relaxed);
  auto& h = g_hot_cvars;
  h.prepare_textures.store(rex::cvar::Query<bool>("gta4_metal_prepare_textures"), std::memory_order_relaxed);
  h.fold_full_clears.store(rex::cvar::Query<bool>("gta4_metal_fold_full_clears"), std::memory_order_relaxed);
  h.defer_unrelated_clears.store(rex::cvar::Query<bool>("gta4_metal_defer_unrelated_clears"), std::memory_order_relaxed);
  h.exchange_resolve_clear.store(rex::cvar::Query<bool>("gta4_metal_exchange_resolve_clear"), std::memory_order_relaxed);
}
namespace {
template<class T> T Command(std::span<const std::byte> bytes) {
  T value{}; std::memcpy(&value,bytes.data(),sizeof(value)); return value;
}
}
Renderer::State::State(std::shared_ptr<ui::metal::MetalContext> c,memory::Memory* m,ui::Presenter* p)
    :context(std::move(c)),memory(m),presenter(p),resources(context,memory),
     stock(std::make_shared<ShaderCache>(context)),
     overrides(std::make_shared<ShaderCache>(context,"override_shader_archive")),
     temporal_stock(std::make_shared<ShaderCache>(context,"stock_temporal_shader_archive")),
     temporal_overrides(std::make_shared<ShaderCache>(context,"override_temporal_shader_archive")),frames(64u*1024u*1024u,
       rex::cvar::Query<uint32_t>("gta4_native_frames_in_flight")) {}
Renderer::Renderer(std::shared_ptr<ui::metal::MetalContext> context,memory::Memory* memory,ui::Presenter* presenter)
    :state_(std::make_unique<State>(std::move(context),memory,presenter)) {}
Renderer::~Renderer() {std::string error; if(!Finish(error)) REXLOG_ERROR("gta4-metal: shutdown: {}",error);}

bool Renderer::Initialize(std::string& error,const std::filesystem::path& directory) {
  @autoreleasepool {
    error.clear(); auto& s=*state_;
    if(s.ready) return true;
    if(!s.context || !s.context->device || s.context->device.argumentBuffersSupport!=MTLArgumentBuffersTier2) {
      error="Native Metal title rendering requires Tier 2 argument buffers"; return false;
    }
    if(directory.empty()) {
      if(!s.stock->Initialize(error) || !s.overrides->Initialize(error)) return false;
    } else if(!s.stock->InitializeFile((directory/"title_shader_archive.bin").string(),error) ||
              !s.overrides->InitializeFile((directory/"override_shader_archive.bin").string(),error)) return false;
    if(!s.context->pass_library) {
      NSURL* url=directory.empty() ? [[NSBundle mainBundle] URLForResource:@"passes" withExtension:@"metallib" subdirectory:@"metal"] :
          [NSURL fileURLWithPath:[NSString stringWithUTF8String:(directory/"passes.metallib").c_str()]];
      NSError* native_error=nil;
      s.context->pass_library=[s.context->device newLibraryWithURL:url error:&native_error];
      if(!s.context->pass_library) {error=ui::metal::MetalError(native_error,"Native utility library is missing"); return false;}
    }
    auto data=dispatch_data_create(kMetalNativeLibrary,sizeof(kMetalNativeLibrary),nullptr,DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    NSError* native_error=nil;
    s.native_library=[s.context->device newLibraryWithData:data error:&native_error];
    if(!s.native_library) {error=ui::metal::MetalError(native_error,"Native operation library loading failed"); return false;}
    const MTLTextureType types[]={MTLTextureType2D,MTLTextureType2DArray,MTLTextureType3D,MTLTextureTypeCube};
    const std::array<uint8_t,4> zero{};
    for(size_t i=0;i<s.fallback_textures.size();++i) {
      auto descriptor=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:1 height:1 mipmapped:NO];
      descriptor.textureType=types[i]; descriptor.storageMode=MTLStorageModeShared;
      descriptor.usage=MTLTextureUsageShaderRead;
      auto image=[s.context->device newTextureWithDescriptor:descriptor];
      if(!image) {error="Fallback texture allocation failed"; return false;}
      for(NSUInteger face=0;face<(types[i]==MTLTextureTypeCube?6:1);++face)
        [image replaceRegion:MTLRegionMake3D(0,0,0,1,1,1) mipmapLevel:0 slice:face
            withBytes:zero.data() bytesPerRow:zero.size() bytesPerImage:zero.size()];
      image.label=@"Liberty unbound texture"; s.fallback_textures[i]=image;
    }
    auto sampler=[MTLSamplerDescriptor new]; sampler.supportArgumentBuffers=YES;
    sampler.minFilter=sampler.magFilter=MTLSamplerMinMagFilterNearest;
    sampler.sAddressMode=sampler.tAddressMode=MTLSamplerAddressModeClampToEdge;
    s.fallback_sampler=[s.context->device newSamplerStateWithDescriptor:sampler];
    s.default_vertex=[s.context->device newBufferWithLength:16 options:MTLResourceStorageModeShared];
    if(!s.fallback_sampler || !s.default_vertex) {error="Default binding allocation failed"; return false;}
    std::memset(s.default_vertex.contents,0,s.default_vertex.length);
    s.override_mode=gta4_native::ParseShaderOverrideMode(rex::cvar::GetFlagByName("gta4_native_light_overrides"));
    s.anti_aliasing = gta4_native::ResolveAntiAliasingConfiguration(
        rex::cvar::GetFlagByName("gta4_native_anti_aliasing"),
        rex::cvar::GetFlagByName("gta4_native_msaa"),
        rex::cvar::Query<bool>("gta4_native_spatial_aa"),
        rex::cvar::Query<bool>("gta4_native_anti_aliasing_unified")).mode;
    s.temporal_upscale=rex::cvar::GetFlagByName("gta4_native_upscaler")=="metalfx";
    s.temporal_enabled=gta4_native::UsesTemporalAntiAliasing(s.anti_aliasing)||s.temporal_upscale;
    s.temporal_generation=s.temporal_enabled&&rex::cvar::Query<bool>("gta4_metalfx_frame_generation");
    if(s.temporal_upscale)s.anti_aliasing=gta4_native::AntiAliasingMode::kMetalFxTaa;
    if(s.temporal_enabled){
      if(directory.empty()){
        if(!s.temporal_stock->Initialize(error)||!s.temporal_overrides->Initialize(error))return false;
      }else if(!s.temporal_stock->InitializeFile((directory/"stock_temporal_shader_archive.bin").string(),error)||
               !s.temporal_overrides->InitializeFile((directory/"override_temporal_shader_archive.bin").string(),error))return false;
      if(!s.temporal_scene.Initialize(s.context,error))return false;
      REXLOG_INFO("gta4-metal-temporal: enabled method={} upscale={} frame-generation={}",gta4_native::AntiAliasingModeName(s.anti_aliasing),s.temporal_upscale,s.temporal_generation);
    }
    if (!s.post_processing.Initialize(s.context, error)) return false;
    s.ready=true;
    REXLOG_INFO("gta4-metal: scene renderer initialized; device={} bindings=direct-resource-ids primitive-owner=scene-only",s.context->device.name.UTF8String);
    return true;
  }
}

void Renderer::State::ProbeModernImage(id<MTLTexture> image,ModernProbeStage stage,
    uint64_t shader,uint32_t handle,uint64_t generation) {
  if(!gta4_native::ModernShaderGpuProbeEnabled() || !modern_diagnostics.ProbeFrame())return;
  auto& count=modern_probe_counts[size_t(stage)];
  // Independent stage budgets keep early fog draws from consuming the final
  // output samples. No work or encoder breaks occur outside a probe frame.
  if(count>=2)return;
  ++count;
  static constexpr const char* names[]={"fog-before","fog-after","composite-input","composite-after",
      "temporal-input","temporal-output","postfx-input","postfx-output","title-frontbuffer","temporal-final","mailbox",
      "dof-half-input","dof-depth-input","dof-mask-input","dof-stipple","dof-bokeh","dof-tent","dof-combine"};
  static_assert(std::size(names)==size_t(ModernProbeStage::kCount));
  const auto label=fmt::format("trace-frame={} command={} submission={} phase={} modern={} stage={} ordinal={} "
      "ps={:016X} target={:08X} generation={}",modern_diagnostics.frame(),diagnostic_command,submitted,
      uint32_t(Phase()),modern.settings().enabled,names[size_t(stage)],count,shader,handle,generation);
  EndRender();
  std::string probe_error;
  if(!sky_probe.Snapshot(context->device,commands,image,label,probe_error))
    REXLOG_WARN("gta4-modern-exec: backend=metal event=image-probe-unavailable {} reason={}",label,probe_error);
}

bool Renderer::State::Begin(std::string& error) {
  if(!scene_failure.empty()) { error=scene_failure; return false; }
  if(commands) return true;
  if(!modern.active()) {
    frame_first_content_serial=content_serial;
    modern.Begin(gta4_native::ReadModernShaderSettings()); resources.BeginFrame(); scene_capture.BeginFrame();
    modern_diagnostics.BeginFrame(gta4_native::ModernShaderTraceEnabled(), modern.settings(), "metal");
    modern_probe_counts.fill(0);
    const auto requested=gta4_native::ParseAntiAliasingMode(rex::cvar::GetFlagByName("gta4_native_anti_aliasing"));
    if(requested && gta4_native::CanApplyAntiAliasingLive(anti_aliasing,*requested)) anti_aliasing=*requested;
  }
  const bool qos_active = frame_qos.Begin(presenter && rex::cvar::Query<bool>("gta4_metal_foreground_qos"));
  if (!qos_announced && presenter) {
    qos_announced = true;
    REXLOG_INFO("gta4-metal-qos: requested=user-initiated override={} guest-priority-unchanged=true", qos_active);
  }
  const auto slot_begin_ns=ui::FramePacerNowNs();
  frame=frames.Begin(error); if(!frame) {frame_qos.End(); return false;}
  frame_slot_wait_ns=ui::FramePacerNowNs()-slot_begin_ns;
  if (!scene_renderer.CollectCompleted(error)) {
    frames.Cancel(*frame); frame=nullptr; frame_qos.End(); return false;
  }
  if (!profile_origin_ns) profile_origin_ns = ui::FramePacerNowNs();
  if (!capture_attempted) {
    const auto path = rex::cvar::GetFlagByName("gta4_metal_capture_path");
    const auto delay = uint64_t(rex::cvar::Query<uint32_t>("gta4_metal_capture_delay_seconds")) * 1'000'000'000ull;
    if (!path.empty() &&
        ((rex::cvar::Query<bool>("gta4_metal_capture_autostart") && ui::FramePacerNowNs() - profile_origin_ns >= delay) ||
         g_metal_capture_requested.exchange(false, std::memory_order_acq_rel))) {
      capture_attempted = true;
      auto manager = [MTLCaptureManager sharedCaptureManager];
      auto descriptor = [MTLCaptureDescriptor new];
      descriptor.captureObject = context->device;
      descriptor.destination = MTLCaptureDestinationGPUTraceDocument;
      descriptor.outputURL = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
      NSError* native_error = nil;
      if ([manager supportsDestination:descriptor.destination] &&
          [manager startCaptureWithDescriptor:descriptor error:&native_error]) {
        capture_active = true; REXLOG_INFO("gta4-metal-capture: started {}", path);
      } else REXLOG_ERROR("gta4-metal-capture: {}", ui::metal::MetalError(native_error,
          "GPU capture unavailable; launch with MTL_CAPTURE_ENABLED=1"));
    }
  }
  commands=[context->queue commandBuffer];
  if(!commands) {frames.Cancel(*frame); frame=nullptr; frame_qos.End(); error="Metal command buffer allocation failed"; return false;}
  commands.label=[NSString stringWithFormat:@"Liberty title batch %llu",submitted];
  try {
    SceneFrameExecution execution{commands,&frame->uploads,&scene_renderer.UploadCache(commands)};
    frame_scene=std::make_shared<SceneFrameRecording>(execution,frame_scene_budget);
  } catch (...) {
    commands=nil;frames.Cancel(*frame);frame=nullptr;frame_qos.End();
    error="Owned frame recording allocation failed";return false;
  }
  if (!profile_origin_ns) profile_origin_ns=ui::FramePacerNowNs();
  const uint64_t profile_elapsed=ui::FramePacerNowNs()-profile_origin_ns;
  const uint64_t profile_delay=uint64_t(rex::cvar::Query<uint32_t>("gta4_metal_profile_delay_seconds"))*1'000'000'000ull;
  const uint64_t profile_duration=uint64_t(std::min(30u,rex::cvar::Query<uint32_t>("gta4_metal_profile_duration_seconds")))*1'000'000'000ull;
  profile_enabled=profile_elapsed>=profile_delay && profile_elapsed-profile_delay<profile_duration &&
      rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeProfiler);
  cadence_active=profile_elapsed>=profile_delay && profile_elapsed-profile_delay<profile_duration &&
      rex::cvar::Query<bool>("gta4_metal_profile_cadence");
  record_begin_ns=cadence_active?ui::FramePacerNowNs():0;
  if (cadence_active && submitted%60==0 && rex::cvar::Query<bool>("gta4_metal_profile_stages")) {
    const uint64_t batch=submitted+1;
    std::string timing_error;
    auto timing=SceneGpuTiming::Create(commands,[batch](const SceneGpuTiming::Result& result) {
      REXLOG_INFO("gta4-stage-clock: batch={} complete={} cpu-begin={} cpu-end={} gpu-begin={} gpu-end={} omitted={}",
          batch,result.completed,result.cpu_begin,result.cpu_end,result.gpu_begin,result.gpu_end,result.omitted);
      for (const auto& sample:result.samples) REXLOG_INFO("gta4-stage-time: batch={} stage={} begin={} end={} label={}",
          batch,sample.stage,sample.begin,sample.end,sample.label);
    },timing_error);
    if (timing) frame_scene->SetTiming(std::move(timing));
    else REXLOG_WARN("gta4-stage-unavailable: {}",timing_error);
  }
  resolve_profile.Begin();

  cache_material_bindings=rex::cvar::Query<bool>("gta4_metal_cache_material_bindings");
  cache_encoder_state = rex::cvar::Query<bool>("gta4_metal_cache_encoder_state");
  cache_pipeline_lookup = rex::cvar::Query<bool>("gta4_metal_cache_pipeline_lookup");
  RefreshHotCvars();
  if (!cache_pipeline_lookup) pipeline_lookup.Reset();
  return true;
}
void Renderer::State::EndRender() {
  active_targets={};
  if(scene_renderer.pending() && scene_failure.empty()) {
    if(!scene_renderer.Boundary(gta4_native::scene::Boundary::kAttachmentChange,scene_failure) && scene_failure.empty())
      scene_failure="Scene pass boundary failed";
  }
}
bool Renderer::State::ConsumeScene(ScenePublicationPoint point,uint64_t title_frame,std::string& error) {
  EndRender();
  if (!scene_failure.empty()) {error=scene_failure;return false;}
  if (!frame_scene) return true;
  if (!frame_scene->Consume(point,title_frame,error)) {scene_failure=error;return false;}
  return true;
}
bool Renderer::State::Flush(bool wait,std::string& error) {
  EndRender();
  if(!scene_failure.empty()) { error=scene_failure; frame_qos.End(); return false; }
  if (!MaterializePendingClears(error)) { frame_qos.End(); return false; }
  EndRender();
  if(!scene_failure.empty()) { error=scene_failure; frame_qos.End(); return false; }
  if (!ConsumeScene(wait?ScenePublicationPoint::kReadback:ScenePublicationPoint::kPresent,0,error)) {
    frame_qos.End();return false;
  }
  FinishResolveProfile();
  if(!commands) frame_qos.End();
  if(!commands) return (!wait || frames.WaitIdle(error)) && scene_renderer.CollectCompleted(error);
  auto committed=commands;
  if(modern_diagnostics.enabled()) {
    const auto diagnostic_frame=modern_diagnostics.frame(), command=diagnostic_command, submission=submitted;
    [committed addCompletedHandler:^(id<MTLCommandBuffer> completed) {
      if(completed.status!=MTLCommandBufferStatusCompleted)
        REXLOG_ERROR("gta4-modern-exec: backend=metal event=gpu-submission-failed trace-frame={} "
            "last-command={} submission={} status={} reason={}",diagnostic_frame,command,submission,
            uint32_t(completed.status),ui::metal::MetalError(completed.error,"GPU submission failed"));
    }];
  }
  if (cadence_active) {
    const auto batch=submitted+1,begin=record_begin_ns,commit=ui::FramePacerNowNs(),slot_wait=frame_slot_wait_ns;
    const auto native=frame_scene?frame_scene->statistics():SceneFrameRecording::Statistics{};
    REXLOG_INFO("gta4-cadence-batch: batch={} begin-ns={} commit-ns={} slot-wait-ns={} scene-consume-ns={} operations={} pressure-cutoffs={}",
        batch,begin,commit,slot_wait,native.prewarm_and_encode_ns,native.operations,native.pressure_cutoffs);
    [committed addCompletedHandler:^(id<MTLCommandBuffer> done) {
      REXLOG_INFO("gta4-cadence-gpu: batch={} status={} gpu-start-s={} gpu-end-s={} completed-host-ns={}",
          batch,uint32_t(done.status),done.GPUStartTime,done.GPUEndTime,ui::FramePacerNowNs());
    }];
  }
  if (frame_scene) {
    const auto totals=frame_scene->statistics();
    frame_scene_totals.publications+=totals.publications;
    frame_scene_totals.pressure_cutoffs+=totals.pressure_cutoffs;
    frame_scene_totals.operations+=totals.operations;
    frame_scene_totals.prewarm_and_encode_ns+=totals.prewarm_and_encode_ns;
    frame_scene_totals.peak_owned_bytes=std::max(frame_scene_totals.peak_owned_bytes,totals.peak_owned_bytes);
  }
  if(!frames.Commit(*frame,committed)) {frame_qos.End(); error="Metal frame submission failed"; return false;}
  if (capture_active) {
    [[MTLCaptureManager sharedCaptureManager] stopCapture]; capture_active = false;
    REXLOG_INFO("gta4-metal-capture: saved title submission {}", submitted);
  }
  frame_qos.End();
  frame_scene.reset();commands=nil; frame=nullptr; ++submitted;
  if(wait) {
    [committed waitUntilCompleted];
    if(committed.status!=MTLCommandBufferStatusCompleted) {error=ui::metal::MetalError(committed.error,"Metal GPU submission failed"); return false;}
    // Capture precedes Queue, so release completed graph leases before retry.
    if (!scene_renderer.CollectCompleted(error)) return false;
  }
  return true;
}
bool Renderer::Submit(std::span<const std::byte> bytes,std::string& error,
    const gta4_native::FireTraceContext* trace, const gta4_native::GpuPassOrigin* origin,
    const gta4_native::scene::Context* scene) {
  const ScopedSceneFrameRecording recording(state_->frame_scene);
  ++state_->diagnostic_command;
  state_->diagnostic_point = "submit";
  state_->diagnostic_texture_stage = UINT32_MAX;
  state_->diagnostic_texture_handle = 0;
  state_->fire_context = trace ? *trace : gta4_native::FireTraceContext{};
  state_->execution_origin = origin ? *origin : gta4_native::GpuPassOrigin{};
  if (scene) state_->scene_context = *scene;
  bool ok = SubmitImpl(bytes, error);
  if(!state_->scene_failure.empty()) { error=state_->scene_failure; ok=false; }
  if (!ok) state_->TraceCommandFailure(bytes,error);
  if (!ok && state_->fire_active) gta4_native::FireTraceLog("metal-command-error",
      fmt::format("capture={} draw={} event={} reason={}", state_->fire_capture,
          state_->fire_draw, state_->fire_context.event, error));
  state_->fire_context = {};
  state_->execution_origin = {};
  if (scene) state_->scene_context = {};
  if (!ok) state_->frame_qos.End();
  return ok;
}
void Renderer::State::TraceCommandFailure(std::span<const std::byte> bytes, std::string_view error) {
  if (!modern_diagnostics.enabled()) return;
  const auto header=bytes.size()>=sizeof(gta4_native::CommandHeader)
      ? Command<gta4_native::CommandHeader>(bytes) : gta4_native::CommandHeader{};
  const auto vs=shaders.find(vertex_shader), ps=shaders.find(pixel_shader);
  if (!modern_diagnostics.Failure(diagnostic_point,diagnostic_command,uint32_t(header.type),
      uint32_t(Phase()),vs==shaders.end()?0:vs->second.hash,ps==shaders.end()?0:ps->second.hash,error)) return;
  REXLOG_ERROR("gta4-modern-exec: backend=metal event=failure-state trace-frame={} command={} submission={} "
      "device={:08X} vs-handle={:08X} ps-handle={:08X} declaration={:08X} index={:08X} "
      "texture-stage={} texture={:08X} environment-seq={} valid={:016X} guest-event={}",
      modern_diagnostics.frame(),diagnostic_command,submitted,device,vertex_shader,pixel_shader,declaration,index_buffer,
      diagnostic_texture_stage,diagnostic_texture_handle,environment.source_sequence,environment.valid_fields,fire_context.event);
  for(size_t i=0;i<color_bindings.size();++i) {
    const auto& c=color_bindings[i];
    const auto surface=resources.FindSurface(c.handle);
    REXLOG_ERROR("gta4-modern-exec: backend=metal event=failure-target command={} slot={} handle={:08X} "
        "address={:08X} extent={}x{} sample-type={} format={:08X} flags={:08X} generation={} "
        "initialized={} produced={:X} serial={}",diagnostic_command,i,c.handle,c.address,c.width,c.height,
        c.sample_type,c.format,c.flags,surface?surface->generation:0,surface&&surface->initialized,
        surface?surface->content_mask:0,surface?surface->content_serial:0);
  }
  if(header.type==gta4_native::CommandType::kResolve && bytes.size()==sizeof(gta4_native::ResolveCommand)) {
    const auto c=Command<gta4_native::ResolveCommand>(bytes);
    REXLOG_ERROR("gta4-modern-exec: backend=metal event=failure-resolve command={} source={:08X} "
        "flags={:08X} destination={:08X} level={} slice={}",diagnostic_command,c.source.handle,c.flags,
        c.destination_texture,c.destination_level,c.destination_slice_or_face);
  }
}
bool Renderer::State::ResolveWithTemporal(const gta4_native::ResolveCommand& resolve, std::string& error) {
  if (temporal_scene.active && temporal_scene.depth_source &&
      resolve.source.handle == temporal_scene.depth_source->descriptor.handle) {
    EndRender();
    if (!temporal_scene.CaptureDepth(commands, error)) return false;
  }
  return Resolve(resolve, error);
}

bool Renderer::SubmitImpl(std::span<const std::byte> bytes,std::string& error) {
  @autoreleasepool {
    using namespace gta4_native;
    error.clear(); auto& s=*state_;
    if(!s.ready || bytes.size()<sizeof(CommandHeader)) {error="Renderer unavailable or short command"; return false;}
    const auto header=Command<CommandHeader>(bytes);
    if(!TitleCommandSize(header.type) || header.size!=bytes.size() || header.size!=TitleCommandSize(header.type)) {
      error="Invalid title command size/type"; return false;
    }
    if(!s.scene_failure.empty()) { error=s.scene_failure; return false; }
    {
      auto boundary=scene::Boundary::kSubmission;
      bool ordered=true;
      switch(header.type) {
        // These change producer state only. Already published records own their
        // effective programs, bindings, views and constant versions.
        case CommandType::kDrawPrimitive: case CommandType::kDrawPrimitiveUp:
        case CommandType::kDrawIndexedPrimitive:
        case CommandType::kRegisterShader: case CommandType::kRegisterVertexDeclaration:
        case CommandType::kSetPixelShader: case CommandType::kSetVertexShader:
        case CommandType::kSetVertexDeclaration: case CommandType::kSetIndexBuffer:
        case CommandType::kSetVertexStream: case CommandType::kSetRenderTarget:
        case CommandType::kSetDepthStencil: case CommandType::kSetTexture:
        case CommandType::kSetRenderState: case CommandType::kUpdateEnvironmentalData:
        case CommandType::kRenderPhaseMarker: ordered=false; break;
        case CommandType::kTemporalUpdate:
          ordered=Command<TemporalCommand>(bytes).event!=TemporalEvent::kInstance;
          boundary=scene::Boundary::kTemporalConsumer; break;
        case CommandType::kClear: boundary=scene::Boundary::kClear; break;
        // Resolve owns the dependency cut: a cached no-op need not consume
        // unrelated geometry; actual image writes and alias changes still do.
        case CommandType::kResolve: ordered=false; break;
        case CommandType::kReleaseResource:
        case CommandType::kResourceUnlock:
        case CommandType::kRegisterVirtualResource:
        case CommandType::kRegisterReflectionTarget: boundary=scene::Boundary::kAlias; break;
        case CommandType::kPresent: boundary=scene::Boundary::kPresent; break;
        default: break;
      }
      if (ordered && !s.scene_renderer.Boundary(boundary,error)) return false;
    }
    if ((header.type == CommandType::kResourceUnlock || header.type == CommandType::kReleaseResource ||
         header.type == CommandType::kRegisterVirtualResource || header.type == CommandType::kRegisterReflectionTarget) &&
        !s.MaterializePendingClears(error)) return false;
    switch(header.type) {
      case CommandType::kTemporalUpdate: {
        if(!s.temporal_enabled)return true;
        const auto c=Command<TemporalCommand>(bytes);auto& t=s.temporal_scene;
        if(c.event==TemporalEvent::kInstance){
          // The render thread executes frame S's G-buffer before the title's
          // BeginScene(S) arrives. Open S provisionally from the last real
          // BeginScene so those draws are classified, jittered and tracked.
          const auto method=s.anti_aliasing==AntiAliasingMode::kTaa?temporal::Method::kTaa:temporal::Method::kMetalFx;
          if(!t.active&&s.pending_temporal_begin&&c.epoch==s.pending_temporal_begin->epoch&&
             c.device==s.pending_temporal_begin->device&&c.sequence==s.pending_temporal_begin->sequence){
            // This frame's real BeginScene already arrived early; open it now.
            const auto next=*s.pending_temporal_begin;
            s.pending_temporal_begin.reset();
            if(!s.Begin(error))return false;
            s.EndRender();
            if(!t.Begin(s.commands,next,method,s.temporal_upscale?next.output_width:next.width,
                s.temporal_upscale?next.output_height:next.height,s.temporal_generation,error))return false;
          }else if(!t.active&&s.last_temporal_begin&&c.epoch&&c.epoch==s.last_temporal_begin->epoch&&
             c.device==s.last_temporal_begin->device&&c.sequence==s.last_temporal_begin->sequence+1){
            auto next=*s.last_temporal_begin;
            next.sequence=c.sequence;
            next.time_ns=uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());
            next.flags&=~kTemporalCameraCut;
            // Same deterministic sequence the title hook uses for Metal TAA.
            if(next.flags&kTemporalJitterApplied)
              next.jitter=temporal::Jitter(next.sequence,temporal::JitterPhases(next.width,next.height,
                  next.output_width,next.output_height));
            if(!s.Begin(error))return false;
            s.EndRender();
            if(!t.Begin(s.commands,next,method,s.temporal_upscale?next.output_width:next.width,
                s.temporal_upscale?next.output_height:next.height,s.temporal_generation,error))return false;
            t.provisional=true;
          }
          const bool current=c.sequence==t.metadata.sequence&&c.epoch==t.metadata.epoch;
          t.main_view=(c.flags&kTemporalMainView)&&current;
          t.execution_scene_geometry=(c.flags&kTemporalSceneGeometry)&&current;
          t.execution_screen_space=(c.flags&kTemporalScreenSpace)&&current;
          t.execution_attributed=(c.flags&kTemporalExecutionAttributed)&&current;
          t.execution_composite=(c.flags&kTemporalCompositeExecution)&&current;
          t.execution_final_composite=(c.flags&kTemporalFinalCompositeExecution)&&t.execution_composite;
          t.execution_composite_scope=t.execution_composite?c.time_ns:0;
          t.observed_view=c.view;t.observed_sequence=c.sequence;
          t.execution_camera_valid=(c.flags&kTemporalExecutionCamera)&&current;
          t.execution_projection=c.projection;t.execution_inverse=c.view_inverse;
          t.instance=c.instance;t.drawable=c.drawable;t.pose=c.pose;return true;
        }
        if(!s.Begin(error))return false;
        s.EndRender();
        if(c.event==TemporalEvent::kBeginScene){
          if(t.active&&t.provisional&&c.sequence==t.metadata.sequence&&c.epoch==t.metadata.epoch&&
             c.view==t.metadata.view&&c.width==t.config.input_width&&c.height==t.config.input_height){
            // The late BeginScene confirms the provisional scene. Its draws
            // already used the provisional jitter; keep it. Camera cuts still
            // apply (history decisions happen at camera adoption and resolve).
            t.provisional=false;
            if(c.flags&kTemporalCameraCut)t.metadata.camera_cut=true;
            s.last_temporal_begin=c;
            s.last_temporal_begin->jitter=t.metadata.jitter;
            s.last_temporal_begin->flags|=t.metadata.jitter_applied?kTemporalJitterApplied:0u;
            return true;
          }
          s.last_temporal_begin=c;
          if(t.active&&!t.HasSceneOutput()&&c.sequence>t.metadata.sequence&&c.epoch==t.metadata.epoch&&
             c.view==t.metadata.view&&c.width==t.config.input_width&&c.height==t.config.input_height&&
             !(c.flags&kTemporalCameraCut)){
            // Early BeginScene for a later frame: keep drawing the current
            // scene through its composite; open this one at its first draw.
            s.pending_temporal_begin=c;
            return true;
          }
          s.pending_temporal_begin.reset();
          if(t.active)t.end_trigger=fmt::format("begin seq={} epoch={} view={:X} size={}x{} cut={}",
              c.sequence,c.epoch,c.view,c.width,c.height,bool(c.flags&kTemporalCameraCut));
          if(c.sequence%60==0)REXLOG_INFO("gta4-temporal-begin sequence={} epoch={} view={:X} previous-sequence={} previous-view={:X} previous-world={} phase={}",c.sequence,c.epoch,c.view,t.metadata.sequence,t.metadata.view,t.world_draws,uint32_t(s.Phase()));
          const auto method=s.anti_aliasing==AntiAliasingMode::kTaa?temporal::Method::kTaa:temporal::Method::kMetalFx;
          return t.Begin(s.commands,c,method,s.temporal_upscale?c.output_width:c.width,s.temporal_upscale?c.output_height:c.height,
              s.temporal_generation,error);
        }
        // The title stamps postfx with a frame counter that its presenting
        // thread advances concurrently with the render thread, so a frame's
        // composite can carry S-1 or S+1 near the boundary. Accept the
        // adjacent label within the open, unresolved scene; the composite's
        // unique occurrence id (time_ns) still pairs Before/After and draw.
        const bool adjacent=c.sequence+1>=t.metadata.sequence&&c.sequence<=t.metadata.sequence+1;
        const bool current=adjacent&&c.epoch==t.metadata.epoch&&t.active;
        const bool executed=current&&(c.flags&kTemporalCompositeExecution)&&c.time_ns;
        if(c.event==TemporalEvent::kBeforePostFx){
          // A new composite never opens inside an already-resolved scene.
          if(!executed||t.HasSceneOutput()){
            static uint32_t ignored_postfx=0;
            if(ignored_postfx++<40)
              REXLOG_INFO("gta4-temporal-postfx-ignored event-seq={} scene-seq={} event-epoch={} scene-epoch={} active={} composite-flag={} occurrence={}",
                  c.sequence,t.metadata.sequence,c.epoch,t.metadata.epoch,t.active,
                  bool(c.flags&kTemporalCompositeExecution),c.time_ns);
            return true;
          }
          t.active_composite_scope=c.time_ns;t.executed_composite_source.reset();
          return t.CaptureDepth(s.commands,error);
        }
        if(c.event==TemporalEvent::kAfterPostFx){
          if(!executed||t.active_composite_scope!=c.time_ns)return true;
          if(!t.HasSceneOutput()&&t.executed_composite_source&&
              !t.RecoverComposite(s.commands,t.executed_composite_source,error))return false;
          t.active_composite_scope=0;
          return t.StartUi(s.commands,error);
        }
        if(c.event==TemporalEvent::kEndFrame){if(current)t.End();return true;}
        error="unknown temporal event";return false;
      }
      case CommandType::kDeviceCreated: {
        const auto c=Command<DeviceCommand>(bytes); s.device=c.device;
        if(c.mode!=2) {s.vertex_shader=0; s.pixel_shader=0; s.declaration=0; s.index_buffer=0; s.streams={};}
        return true;
      }
      case CommandType::kDeviceDestroyed:
        if(!DrainSceneFrameEncoder(error)) return false;
        s.scene_capture.Clear();
        s.scene_renderer.DeviceLost();
        s.scene_resource_tracking.Clear(); s.scene_auxiliary_versions={};
        s.pipeline_lookup.Reset();
        if(!s.Flush(true,error)) return false;
        s.temporal_scene.Reset();
        s.resources.Clear(); s.shaders.clear(); s.declarations.clear(); s.modern.Reset(); s.phases.Reset();
        s.postfx_half_scene_handle = 0; s.depth_of_field.ReleaseExtentResources(); s.sun_shafts.ReleaseExtentResources(); s.sun_lighting.ReleaseExtentResources();
        s.fusion_cloud_mask = nil; s.fusion_cloud_ready = false; return true;
      case CommandType::kRegisterShader: {
        const auto c=Command<RegisterShaderCommand>(bytes);
        if(!c.shader || !c.hash || (c.stage!=ShaderStage::kVertex && c.stage!=ShaderStage::kPixel)) {error="Invalid shader registration"; return false;}
        const auto existing = s.shaders.find(c.shader);
        if (existing != s.shaders.end() && existing->second.hash == c.hash && existing->second.stage == c.stage)
          return true;
        auto metadata=s.stock->Lookup(c.hash,c.stage,error);
        if(!metadata) return false;
        s.shaders.insert_or_assign(c.shader,std::move(*metadata)); return true;
      }
      case CommandType::kRegisterVertexDeclaration: {
        const auto c=Command<RegisterVertexDeclarationCommand>(bytes);
        if(!c.declaration || !c.element_count || c.element_count>kMaximumVertexElementCount || c.maximum_stream>=kVertexStreamCount) {
          error="Invalid vertex declaration"; return false;
        }
        // Registration is also emitted when a title binds an existing layout.
        // An unchanged layout must keep its identity, pipeline and converted bytes.
        for (uint32_t i = 0; i < c.element_count; ++i) {
          if (c.elements[i].stream >= kVertexStreamCount ||
              c.elements[i].stream > c.maximum_stream || c.elements[i].usage > 13) {
            error = "Invalid vertex declaration element"; return false;
          }
        }
        const auto existing = s.declarations.find(c.declaration);
        const auto same_element = [](const VertexElement& a, const VertexElement& b) {
          return a.stream == b.stream && a.offset == b.offset && a.type == b.type &&
                 a.method == b.method && a.usage == b.usage && a.usage_index == b.usage_index;
        };
        if (existing != s.declarations.end() && existing->second.elements.size() == c.element_count &&
            std::equal(existing->second.elements.begin(), existing->second.elements.end(), c.elements, same_element)) {
          ++s.declaration_reuses;
          return true;
        }
        if (s.next_declaration == UINT64_MAX) { error = "Vertex declaration identity exhausted"; return false; }
        VertexDeclaration value;
        value.identity = s.next_declaration++;
        value.elements.assign(c.elements, c.elements + c.element_count);
        s.declarations.insert_or_assign(c.declaration, std::move(value));
        ++s.declaration_definitions;
        return true;
      }
      case CommandType::kSetPixelShader:s.pixel_shader=Command<SetShaderCommand>(bytes).shader; return true;
      case CommandType::kSetVertexShader:s.vertex_shader=Command<SetShaderCommand>(bytes).shader; return true;
      case CommandType::kSetVertexDeclaration:s.declaration=Command<SetVertexDeclarationCommand>(bytes).declaration; return true;
      case CommandType::kSetIndexBuffer:s.index_buffer=Command<SetIndexBufferCommand>(bytes).buffer; return true;
      case CommandType::kSetVertexStream: {
        const auto c=Command<SetVertexStreamCommand>(bytes);
        if(c.stream>=kVertexStreamCount) {error="Vertex stream index out of range"; return false;}
        s.streams[c.stream]={c.buffer,c.offset,c.stride}; return true;
      }
      case CommandType::kSetRenderTarget: {
        const auto c=Command<SetRenderTargetCommand>(bytes);
        if(c.index>=kRenderTargetCount) {error="Color attachment index out of range"; return false;}
        s.color_bindings[c.index]=c.surface; return true;
      }
      case CommandType::kSetDepthStencil:s.depth_binding=Command<SetDepthStencilCommand>(bytes).surface; return true;
      case CommandType::kSetTexture: {
        const auto c=Command<SetTextureCommand>(bytes);
        if(c.stage>=kTextureStageCount || c.vector_font_id>3) {error="Texture stage/font identity out of range"; return false;}
        s.resources.RegisterFont(c.texture, c.vector_font_id);
        if (c.texture && g_hot_cvars.prepare_textures.load(std::memory_order_relaxed)) {
          const auto guest = s.memory.Read(c.device, kGuestDeviceSize);
          if (!guest.empty() && GuestWord(guest, 0x30F8 + c.stage * sizeof(uint32_t)) == c.texture) {
            xenos::xe_gpu_texture_fetch_t fetch{};
            auto* words = reinterpret_cast<uint32_t*>(&fetch);
            for (size_t word = 0; word < 6; ++word)
              words[word] = GuestWord(guest, 0x480 + c.stage * 0x18 + word * sizeof(uint32_t));
            s.resources.PrefetchTexture(c.texture, fetch);
          }
        }
        return true; // Draw validates the current image identity before consuming preparation.
      }
      case CommandType::kSetRenderState:return true; // Authoritative packed fields are read at Draw/Clear.
      case CommandType::kResourceUnlock: {
        const auto c=Command<ResourceUnlockCommand>(bytes);
        if(!c.resource || (c.access!=ResourceUnlockAccess::kNoDirtyUpdate && c.access!=ResourceUnlockAccess::kGuestWrite)) {
          error="Invalid resource unlock"; return false;
        }
        if(c.access==ResourceUnlockAccess::kGuestWrite) s.resources.Invalidate(c.resource);
        return true;
      }
      case CommandType::kReleaseResource: {
        const auto c=Command<ReleaseResourceCommand>(bytes);
        s.scene_resource_tracking.Forget(c.resource);
        s.resources.Release(c.resource); s.shaders.erase(c.resource); s.declarations.erase(c.resource); return true;
      }
      case CommandType::kRegisterVirtualResource: {
        auto c=Command<RegisterVirtualResourceCommand>(bytes);
        // Ultra requests a 5120-square sun map. Keep the guest descriptors and
        // shadow projection in title units; scale the caster and receiver pair
        // together through the existing physical viewport and resolve paths.
        if ((c.constructor_caller == kSunShadowMapConstructor ||
             c.constructor_caller == kSunShadowAliasConstructor) &&
            c.logical_width == 5120 && c.logical_height == 5120 &&
            c.physical_width == c.logical_width && c.physical_height == c.logical_height) {
          c.physical_width = c.physical_height = 10240;
        }
        if(!s.resources.RegisterVirtual(c)) {error="Invalid virtual resource registration"; return false;}
        if(c.constructor_caller==kSunShadowMapConstructor) s.sun_shadow_map_width=c.physical_width;
        return true;
      }
      case CommandType::kRegisterReflectionTarget: {
        const auto c=Command<RegisterReflectionTargetCommand>(bytes);
        if(!c.surface || !c.logical_width || !c.logical_height || !c.physical_width || !c.physical_height ||
            c.physical_width>16384 || c.physical_height>16384 || c.family>ReflectionFamily::kEnvironment || c.role>ReflectionRole::kDepth ||
            (c.sample_count_override && c.sample_count_override!=1 && c.sample_count_override!=2 && c.sample_count_override!=4)) {
          error="Invalid reflection registration"; return false;
        }
        s.resources.RegisterReflection(c); return true;
      }
      case CommandType::kUpdateEnvironmentalData: {
        const auto c=Command<UpdateEnvironmentalDataCommand>(bytes);
        if(c.reserved || !ValidEnvironmentalData(c.data)) {error="Invalid environmental snapshot"; return false;}
        s.environment=c.data; return true;
      }
      case CommandType::kRenderPhaseMarker: {
        const auto c=Command<RenderPhaseMarkerCommand>(bytes);
        const auto transition=s.phases.Apply(c);
        if(transition==RenderPhaseStack::Result::kInvalidPhase) {error="Invalid render phase"; return false;}
        if(transition==RenderPhaseStack::Result::kInvalidEvent) {error="Invalid render phase event"; return false;}
        s.postfx_half_scene_handle=s.phases.half_scene_texture();
        if(transition==RenderPhaseStack::Result::kOverflow) {error="Render phase nesting exceeds bound"; return false;}
        s.FirePhase(c);
        // This command carries attribution, not a resource dependency. Actual
        // target changes, clears, resolves, uploads and readbacks end encoders
        // at their own boundaries. Keep compatible draws in the existing pass.
        // An unmatched end recovers to Unknown, as in the Vulkan renderer.
        return true;
      }
      case CommandType::kDrawPrimitive:case CommandType::kDrawPrimitiveUp:case CommandType::kDrawIndexedPrimitive:
        return s.CaptureLegacyDraw(header,bytes,error);
      case CommandType::kClear:return s.Clear(Command<ClearCommand>(bytes),error);
      case CommandType::kResolve:return s.ResolveWithTemporal(Command<ResolveCommand>(bytes),error);
      case CommandType::kDepthSurfaceHandoff:return s.Handoff(Command<DepthSurfaceHandoffCommand>(bytes),error);
      case CommandType::kPresent:return s.Present(Command<PresentCommand>(bytes),error);
      default:error="Command requires the synchronous title interface"; return false;
    }
  }
}

bool Renderer::Execute(std::span<const std::byte> bytes,std::span<std::byte> output,std::string& error) {
  const ScopedSceneFrameRecording recording(state_->frame_scene);
  using namespace gta4_native;
  error.clear();
  if(!state_->ready || bytes.size()<sizeof(CommandHeader)) {error="Renderer unavailable or short command"; return false;}
  const auto header=Command<CommandHeader>(bytes);
  if(header.size!=bytes.size() || header.size!=TitleCommandSize(header.type)) {error="Invalid synchronous command size"; return false;}
  if(header.type==CommandType::kQueryDeviceCapabilities && output.size()==sizeof(DeviceCapabilitiesResult)) {
    // AA writes normalized perceptual FP16; the presenter upscales it before
    // EDR conversion. This capability describes the active backend, not a
    // pending renderer selection in the frontend.
    const auto caps=temporal::QueryCapabilities(state_->context->device);
    const DeviceCapabilitiesResult result{16384,kCapabilityPerceptualPresentationBeforeHdr|kCapabilityTemporalInputs|
        kCapabilityNativeTemporalAA|
        (caps.temporal?kCapabilityMetalFxTemporalUpscaling:0u)|
        (caps.interpolation?kCapabilityMetalFxFrameGeneration:0u)}; std::memcpy(output.data(),&result,sizeof(result)); return true;
  }
  if(header.type==CommandType::kTextureLock && output.size()==sizeof(TextureLockResult)) {
    TextureLockResult result{};
    if (!state_->scene_renderer.Boundary(scene::Boundary::kReadback,error)) return false;
    if(!state_->Readback(Command<TextureLockCommand>(bytes),result,error)) return false;
    std::memcpy(output.data(),&result,sizeof(result)); return true;
  }
  error="Invalid synchronous command/result contract"; return false;
}
Renderer::Statistics Renderer::statistics() const {
  const auto scene = state_->scene_renderer.statistics();
  const auto material = state_->resources.material_statistics();
  Statistics result;
  result.pipeline_creations=state_->pipeline_metrics->created.load(std::memory_order_relaxed);
  result.declaration_definitions=state_->declaration_definitions;
  result.declaration_reuses=state_->declaration_reuses;
  result.draws=state_->draws;
  result.clear_load_folds=state_->clear_load_folds;
  result.clear_materializations=state_->clear_materializations;
  result.resolve_skips=state_->resolve_skips;
  result.resolve_initializations_merged=state_->resolve_initializations_merged;
  result.pipeline_lookups=state_->pipeline_lookups;
  result.pipeline_lookup_hits=state_->pipeline_lookup_hits;
  result.skipped_pixel_constant_banks=state_->skipped_pixel_constant_banks;
  result.resolve_image_exchanges=state_->resolve_image_exchanges;
  result.scene_pressure_waits=state_->scene_pressure_waits;
  result.render_passes_created=scene.render_passes;
  result.state_calls=scene.bindings.calls;
  result.state_skips=scene.bindings.skipped;
  result.residency_calls=scene.bindings.residency_calls;
  result.residency_skips=scene.bindings.residency_skipped;
  result.scene_draws=scene.encoded;
  result.scene_refused=scene.refused;
  result.scene_encode_ns=scene.encode_ns;
  result.scene_admitted=scene.admitted;
  result.scene_segments=scene.sealed_segments;
  result.scene_task_segments=scene.completed_task_segments;
  result.scene_passes=scene.render_passes;
  result.scene_queued=scene.graph.queued;
  result.scene_peak_segment=scene.peak_segment_items;
  result.scene_prepare_ns=scene.prepare_ns;
  result.scene_upload_bytes=scene.uploads.bytes;
  result.scene_upload_reuses=scene.uploads.reuses;
  result.scene_geometry_upload_bytes=scene.uploads.geometry_bytes;
  result.scene_geometry_upload_reuses=scene.uploads.geometry_reuses;
  result.scene_families=scene.families;
  result.pipeline_entries=state_->pipelines.size();
  result.material_binding_hits=material.hits; result.material_binding_misses=material.misses;
  return result;
}
std::vector<std::shared_ptr<const gta4_native::scene::Packet>> Renderer::scene_packets() const {
  return state_->scene_capture.Snapshot();
}
gta4_native::scene::Statistics Renderer::scene_statistics() const { return state_->scene_capture.statistics(); }
bool Renderer::ConfigureSceneLimits(size_t bytes, size_t observations) {
  return state_->scene_capture.Configure(bytes, observations);
}
bool Renderer::CompleteSceneTask(const scene::TaskCompleted& task,const gta4_native::GpuPassOrigin& origin,
    std::string& error) {
  const ScopedSceneFrameRecording recording(state_->frame_scene);
  return state_->scene_renderer.CompleteTask(task,origin,error);
}
bool Renderer::Finish(std::string& error) {
  const ScopedSceneFrameRecording recording(state_->frame_scene);
  return state_->Flush(true,error);
}
void Renderer::State::ProfileRead(const std::shared_ptr<TextureResource>& texture,uint32_t kind) {
  if(!profile_enabled || !texture || !texture->gpu_produced) return;
  for(const auto& [subresource,writer]:texture->subresource_writes)
    resolve_profile.Read(texture->generation,uint32_t(subresource>>32),uint32_t(subresource),writer,kind);
}
void Renderer::State::FinishResolveProfile() {
  if(!profile_enabled || !commands) return;
  for(const auto& value:resolve_profile.records()) {
    const auto& key=value.key;
    REXLOG_INFO("gta4-metal-profile-resolve recording={} seq={} source={:08X} source-generation={} source-writer={} destination={:08X} destination-generation={} destination-writer={} level={} slice={} source-format={} destination-format={} direct={} reused={} clear-flags={:X} first-bound-read={} read-kind={} source-origin={},{} destination-origin={},{} source-extent={},{} destination-extent={},{} sample-content={} sample-requested={} sample-physical={} sample-select={} convert-flags={:X}",
        key.recording,value.sequence,value.source,key.source_generation,key.source_writer,value.destination,
        key.destination_generation,value.destination_writer,key.level,key.slice,key.source_format,key.destination_format,
        key.direct,value.reused,value.clear_flags,value.first_read,value.read_kind,
        int32_t(key.conversion[0]),int32_t(key.conversion[1]),int32_t(key.conversion[2]),int32_t(key.conversion[3]),
        key.conversion[12],key.conversion[13],key.conversion[14],key.conversion[15],
        key.conversion[4],key.conversion[5],key.conversion[9],key.conversion[7],key.conversion[11]);
  }
  if(resolve_profile.overflow()) REXLOG_INFO("gta4-metal-profile-overflow recording={} resolves={}",submitted+1,resolve_profile.overflow());
}
#include "fire_trace.inc"
}  // namespace rex::graphics::gta4_metal
