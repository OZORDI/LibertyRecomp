#include "scene_native_pass.h"
#include "renderer_state.h"
#include "../gta4_native/modern_shader_options.h"
#include "../../ui/metal/guest_output_context.h"
#include <rex/cvar.h>
#include <rex/diagnostics/policy.h>
#include <rex/logging.h>

#include <bit>

namespace rex::graphics::gta4_metal {

bool Renderer::State::Present(const gta4_native::PresentCommand& present, std::string& error) {
  const auto present_enter_ns=cadence_active?ui::FramePacerNowNs():0;
  if (!present.frontbuffer_texture || !present.width || !present.height ||
      present.width > 16384 || present.height > 16384) {
    error = "Invalid title frontbuffer publication"; return false;
  }
  if (!Begin(error) || !MaterializePendingClears(error)) return false;
  auto source = PrepareTexture(present.frontbuffer_texture,
      std::bit_cast<xenos::xe_gpu_texture_fetch_t>(present.frontbuffer_fetch), error);
  if (!source || !source->initialized || source->image.textureType != MTLTextureType2D ||
      source->image.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) {
    if (error.empty()) error = "Title frontbuffer is not a ready color image"; return false;
  }
  ProfileRead(source,2);
  FireSnapshot(source->image,"present-before-aa",present.frontbuffer_texture,false,true);
  // One protected command recording contains the scene AND its mailbox copy.
  // RefreshGuestOutput invokes its writer before publishing or waiting for
  // admission. Commit there, so two slots cover two complete game frames rather
  // than a scene/copy pair. Readbacks keep their separate completion boundaries.
  EndRender();
  ProbeModernImage(source->image,ModernProbeStage::kTitleFrontbuffer,0,present.frontbuffer_texture,source->generation);
  commands.label = [NSString stringWithFormat:@"Liberty game frame %u batch %llu",
      present.submitted_frame, submitted];
  const bool first_scene = !traced_scene && target_observations[size_t(gta4_native::RenderPhase::kSceneToGBuffer)].draws;
  const bool trace_extent = rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace) &&
      (first_scene || present.submitted_frame <= 3 || present.submitted_frame % 120 == 0);
  if (trace_extent) {
    const auto prep = resources.preparation_statistics();
    REXLOG_INFO("gta4-metal-preparation frame={} queued={} ready={} waits={} inline={} staging-allocations={} staging-reuses={} pending-bytes={} staging-bytes={} pipeline-ready={} pipeline-waits={}",
        present.submitted_frame, prep.queued, prep.ready, prep.waited, prep.inline_decodes,
        prep.staging_allocations, prep.staging_reuses, prep.pending_bytes, prep.staging_bytes,
        pipeline_metrics->ready.load(std::memory_order_relaxed), pipeline_metrics->waited.load(std::memory_order_relaxed));
    REXLOG_INFO("gta4-metal-cache frame={} pipelines-created={} pipeline-entries={} layout-definitions={} layout-reuses={} render-passes={} folded-msaa-resolves={}",
        present.submitted_frame, pipeline_metrics->created.load(std::memory_order_relaxed), pipelines.size(), declaration_definitions, declaration_reuses, scene_renderer.statistics().render_passes,
        FoldedMsaaResolves().load(std::memory_order_relaxed));
    REXLOG_INFO("gta4-metal-resolution point=title frame={} texture={:08X} generation={} source={}x{} logical={}x{} display={}x{} aa={} draws={}",
        present.submitted_frame, present.frontbuffer_texture, source->generation, source->image.width, source->image.height,
        present.width, present.height, present.display_width, present.display_height, uint32_t(anti_aliasing), frame_draws);
    for (size_t phase = 0; phase < target_observations.size(); ++phase) {
      const auto& item = target_observations[phase];
      if (!item.draws) continue;
      REXLOG_INFO("gta4-metal-resolution point=draw frame={} phase={} draws={} color={:08X} depth={:08X} logical={}x{} physical={}x{} depth-physical={}x{} samples={} viewport={},{},{},{} projection-scale={},{}",
          present.submitted_frame, phase, item.draws, item.color, item.depth, item.logical_width, item.logical_height,
          item.width, item.height, item.depth_width, item.depth_height, item.samples,
          item.viewport[0], item.viewport[1], item.viewport[2], item.viewport[3], environment.projection_matrix[0], environment.projection_matrix[5]);
    }
    const auto buffers = resources.buffer_cache_statistics();
    REXLOG_INFO("gta4-metal-buffer-cache frame={} captured={} entries={} evictions={}",
        present.submitted_frame, buffers.captured_bytes, buffers.entries, buffers.evictions);
    if (first_scene) traced_scene = true;
  }
  auto& temporal=temporal_scene;
  const bool scene_output=temporal.active&&temporal.HasSceneOutput()&&temporal.ui_active&&temporal.final_scene;
  const bool temporal_output=scene_output&&temporal.ui_exact;
  if(scene_output)ProbeModernImage(temporal.final_scene,ModernProbeStage::kTemporalFinal,temporal.composite_shader);
  const bool generation_enabled=temporal_output&&temporal.resolved&&temporal.frame_generation&&rex::cvar::GetFlagByName("gta4_present_mode")!="immediate";
  temporal::InterpolationOutput generated_pair;
  if(generation_enabled){
    std::string generation_error;
    // Interpolation has no reactive mask, so each frame's GPU-written motion
    // is validated in its own command buffer. The verdict is read once that
    // work completes and gates later frames: presentation never waits on it.
    if (temporal.NeedsMotionCoverage() &&
        !temporal.ValidateMotionCoverage(commands, generation_error)) {
      REXLOG_WARN("gta4-metal-frame-generation: frame={} coverage validation failed: {}",
                  present.submitted_frame, generation_error);
    }
    if(!temporal.Generate(commands,generated_pair,generation_error))REXLOG_WARN("gta4-metal-frame-generation: frame={} skipped: {}",present.submitted_frame,generation_error);
    if(generated_pair.real&&!temporal.Compose(commands,temporal.final_scene,generated_pair.real,error))return false;
    if(generated_pair.generated&&!temporal.ComposeInPlace(commands,generated_pair.generated,error))return false;
  }
  // An unsupported affine HUD still exists in the original guest composite.
  // Preserve it through the normal final transfer at the requested extent;
  // scene jitter was removed before the composite and must not be applied here.
  const uint32_t output_width=scene_output?temporal.config.output_width:present.width;
  const uint32_t output_height=scene_output?temporal.config.output_height:present.height;
  bool published = true;
  if (presenter) {
    ui::GuestOutputProvenance provenance{};
    provenance.frame_rate_limit = rex::cvar::Query<uint32_t>("gta4_frame_limit");
    provenance.producer_backpressure = present.device != 0;
    provenance.paired_presentation=generated_pair.generated!=nil;
    if(provenance.paired_presentation&&provenance.frame_rate_limit)provenance.frame_rate_limit=std::min(1000u,provenance.frame_rate_limit*2);
    provenance.title_present_id = present.diagnostic_present_id;
    provenance.selected_generation = source->generation;
    provenance.submitted_frame = present.submitted_frame;
    provenance.selected_texture = present.frontbuffer_texture;
    provenance.present_origin = present.diagnostic_origin;
    provenance.guest_caller = present.diagnostic_guest_caller;
    provenance.diagnostic_trace = present.diagnostic_trace != 0;
    provenance.tv_session_id = present.diagnostic_tv_session_id;
    provenance.tv_final_sequence = present.diagnostic_tv_final_sequence;
    provenance.tv_movie_sequence = present.diagnostic_tv_movie_sequence;
    provenance.tv_rect_sequence = present.diagnostic_tv_rect_sequence;
    provenance.tv_bink_sequence = present.diagnostic_tv_bink_sequence;
    provenance.tv_bink_result = present.diagnostic_tv_bink_result;
    published = presenter->RefreshGuestOutput(output_width, output_height,
        present.display_width ? present.display_width : present.width,
        present.display_height ? present.display_height : present.height,
        [&](ui::Presenter::GuestOutputRefreshContext& output) {
          auto& metal = static_cast<ui::metal::MetalGuestOutputRefreshContext&>(output);
          if (trace_extent) REXLOG_INFO("gta4-metal-resolution point=mailbox frame={} source={}x{} destination={}x{}",
              present.submitted_frame, source->image.width, source->image.height, metal.texture().width, metal.texture().height);
          // The mailbox stores filtered FP16 values even for an 8-bit guest.
          output.SetIs8bpc(false);
          if (!Begin(error)) return false;
          EndRender();
          // The published native scene owns all work that produces its image.
          // Execute it before the mailbox's writer acquires output ownership.
          if (!ConsumeScene(ScenePublicationPoint::kPresent,present.submitted_frame,error)) return false;
          metal.BeginWrite(commands);
          // Added output noise belongs after resampling/sharpening. The
          // presenter selects the last-pass dither variant, not this mailbox.
          const auto quality = rex::cvar::GetFlagByName("gta4_native_smaa_quality");
          bool recorded=false;
          if(temporal_output){
            recorded=generated_pair.real?temporal.CopyColor(commands,generated_pair.real,metal.texture(),error):
                temporal.Compose(commands,temporal.final_scene,metal.texture(),error);
            if(recorded&&generated_pair.generated)metal.SetGeneratedFrame(generated_pair.generated,generated_pair.real,generated_pair.lease,temporal.metadata.epoch,temporal.presentation_interval_ns);
          }else recorded=post_processing.Record(commands,source->image,metal.texture(),anti_aliasing,quality,false,error);
          if (recorded) FireSnapshot(metal.texture(),"present-after-aa",0,false,true);
          if (recorded) ProbeModernImage(metal.texture(),ModernProbeStage::kMailbox);
          if (gta4_native::ModernShaderGpuProbeEnabled()&&modern_diagnostics.ProbeFrame())
            REXLOG_INFO("gta4-modern-exec: backend=metal event=image-route trace-frame={} guest-frame={} modern={} "
                "temporal-active={} resolved={} spatial-fallback={} scene-output={} ui-exact={} temporal-output={} "
                "generated={} aa={} recorded={} evidence=mailbox-before-presenter-color-conversion",
                modern_diagnostics.frame(),present.submitted_frame,modern.settings().enabled,temporal.active,
                temporal.resolved,temporal.spatial_fallback,scene_output,temporal.ui_exact,temporal_output,
                bool(generated_pair.generated),uint32_t(anti_aliasing),recorded);
          if (recorded && trace_extent) {
            const auto route = gta4_native::GetAntiAliasingRoute(anti_aliasing);
            REXLOG_INFO("gta4-metal-aa frame={} mode={} scene-samples={} smaa={} quality={} source-samples={} destination-samples={}",
                present.submitted_frame, gta4_native::AntiAliasingModeName(anti_aliasing),
                route.scene_sample_count, route.presentation_smaa, quality,
                source->image.sampleCount, metal.texture().sampleCount);
          }
          if (recorded) recorded=ConsumeScene(ScenePublicationPoint::kPresent,present.submitted_frame,error);
          if(recorded)metal.EndWrite(commands);
          return recorded && Flush(false, error);
        }, provenance);
  } else if (!Flush(false, error)) {
    return false;
  }
  // A hidden/disconnected presenter can omit its refresher. Native offscreen
  // effects, retirement and CPU acknowledgement still need a finished frame.
  if (commands && !Flush(false,error)) return false;
  if(temporal.active&&(present.submitted_frame<=6||present.submitted_frame%60==0))
    REXLOG_INFO("gta4-metal-temporal-frame frame={} input={}x{} output={}x{} world={} history={} reactive={} ui={} resolved={} ui-exact={} generated={} geometry-bytes={} jittered={} composite={} composite-shader={:016X} scene-stage={} spatial-fallback={} fallback-reason={} generation-skip={} generated-total={} skipped-total={} base-interval-ms={:.2f} history-resets={} last-reset={} gbuffer(scene/late/orphan)={}/{}/{}",
      present.submitted_frame,temporal.config.input_width,temporal.config.input_height,output_width,output_height,temporal.world_draws,temporal.history_draws,
      temporal.reactive_draws,temporal.ui_draws,temporal.resolved,temporal.ui_exact,generated_pair.generated!=nil,temporal.geometry.owned_bytes(),
      temporal.jittered_draws,temporal.composite_seen,temporal.composite_shader,temporal.composite_scene_stage,temporal.spatial_fallback,temporal.fallback_reason,temporal.generation_skip_reason,
      temporal.generated_frames,temporal.skipped_generation_frames,temporal.presentation_interval_ns*2/1.0e6,
      temporal.history_resets,temporal.last_reset_reason,temporal.scene_gbuffer_draws,
      temporal.late_gbuffer_draws,temporal.orphan_gbuffer_draws);
  if(temporal.active)temporal.end_trigger=fmt::format("present frame={}",present.submitted_frame);
  temporal.End();
  if(present.submitted_frame%300==0){
    const auto material=resources.material_statistics();const auto uploads=resources.preparation_statistics();
    REXLOG_INFO("gta4-metal-reviewed: frame={} material-hits={} material-misses={} skipped-fragment-banks={} resolve-exchanges={} upload-slabs={} upload-slices={} stale-jobs={} unchanged-writes={} source-cache-bytes={}",
      present.submitted_frame,material.hits,material.misses,skipped_pixel_constant_banks,resolve_image_exchanges,
      uploads.staging_allocations,uploads.staging_slices,uploads.stale_jobs,uploads.unchanged_writes,uploads.published_source_bytes);
  }
  modern.EndGuestFrame();
  FireAdvance(present.submitted_frame);
  fusion_cloud_ready = false;
  if (present.submitted_frame <= 3 || present.submitted_frame % 300 == 0) {
    const auto scene=scene_renderer.statistics();
    const auto capture=scene_capture.statistics();
    const auto index=scene_capture.version_index_statistics();
    REXLOG_INFO("gta4-scene-index: frame={} hits={} misses={} evicted={} unindexed={} graph-scans={} graph-idle-skips={}",
        present.submitted_frame,index.hits,index.misses,index.evicted,index.unindexed,
        scene.graph.collection_passes,scene.graph.collection_skips);
    REXLOG_INFO("gta4-frame-scene: title={} publications={} pressure-cutoffs={} cpu-record-peak={} consume-ns={}",
        present.submitted_frame,frame_scene_totals.publications,frame_scene_totals.pressure_cutoffs,
        frame_scene_totals.peak_owned_bytes,frame_scene_totals.prewarm_and_encode_ns);
    REXLOG_INFO("gta4-scene-memory: frame={} cpu-owned={} cpu-peak={} referenced-gpu={} referenced-gpu-peak={} metal-device-allocated={} resource-cache={} overlapping-counters=true",
        present.submitted_frame,capture.retained_bytes,capture.peak_retained_bytes,
        capture.referenced_gpu_bytes,capture.peak_referenced_gpu_bytes,
        context->device.currentAllocatedSize,resources.texture_bytes());
    REXLOG_INFO("gta4-scene-completion: frame={} submissions={} unique-owners={} shared-owner-reuses={} metadata-peak={} model=submission-owned",
        present.submitted_frame,scene.completion_submissions,scene.completion_owners,
        scene.completion_reuses,scene.completion_metadata_peak);
    REXLOG_INFO("gta4-scene-coverage: frame={} admitted={} encoded={} pending={} refused={} geometry={} shadow={} reflection={} lighting={} water={} postfx={} ui={} procedural={} model-records={} unattributed={} unverified-pose={} pressure-waits={}",
        present.submitted_frame,scene.admitted,scene.encoded,scene.graph.queued,scene.refused,
        scene.families[size_t(scene::PassKind::kGeometry)],scene.families[size_t(scene::PassKind::kShadow)],
        scene.families[size_t(scene::PassKind::kReflection)],scene.families[size_t(scene::PassKind::kLighting)],
        scene.families[size_t(scene::PassKind::kWater)],scene.families[size_t(scene::PassKind::kPostProcess)],
        scene.families[size_t(scene::PassKind::kUi)],scene.families[size_t(scene::PassKind::kProcedural)],
        capture.model_items,capture.unattributed_items,capture.unverified_pose_items,scene_pressure_waits);
    REXLOG_INFO("gta4-metal-pipeline-lookup frame={} lookups={} memo-hits={} compiled={} ready={} waited={}",
        present.submitted_frame, pipeline_lookups, pipeline_lookup_hits,
        pipeline_metrics->created.load(std::memory_order_relaxed), pipeline_metrics->ready.load(std::memory_order_relaxed), pipeline_metrics->waited.load(std::memory_order_relaxed));
    const auto texture_cache = resources.texture_cache_statistics();
    const auto preparation=resources.preparation_statistics();
    REXLOG_INFO("gta4-resource-scheduling: frame={} soft-evictions={} maintenance-passes={} demand-promotions={} prepared={} waited={} inline={} pending-bytes={}",
        present.submitted_frame,texture_cache.soft_evictions,texture_cache.maintenance_passes,
        preparation.demand_promotions,preparation.ready,preparation.waited,
        preparation.inline_decodes,preparation.pending_bytes);
    const auto vertex_cache = resources.vertex_conversion_statistics();
    REXLOG_INFO("gta4-metal-vertex-cache frame={} bytes={} charged={} budget={} entries={} hits={} misses={} evictions={}",
        present.submitted_frame, vertex_cache.bytes, vertex_cache.charged_bytes,
        vertex_cache.budget, vertex_cache.entries, vertex_cache.hits,
        vertex_cache.misses, vertex_cache.evictions);
    REXLOG_INFO("gta4-metal: frame={} draws={} resolves={} clears={} published={} textures={} buffers={} uploads={} resolve-reuse={} resolve-init-merges={} clear-folds={} clear-materialized={} state-calls={} state-skips={} residency-calls={} residency-skips={} scene-upload-reuses={} scene-geometry-upload-bytes={} scene-upload-bytes={} texture-budget={} texture-entries={} texture-evictions={} texture-rejections={}",
        present.submitted_frame, frame_draws, frame_resolves, frame_clears, published,
        resources.texture_bytes(), resources.buffer_bytes(), frames.reserved_bytes(),
        resolve_skips, resolve_initializations_merged,clear_load_folds,clear_materializations,
        scene.bindings.calls,scene.bindings.skipped,scene.bindings.residency_calls,scene.bindings.residency_skipped,
        scene.uploads.reuses,scene.uploads.geometry_bytes,scene.uploads.bytes,
        texture_cache.budget,texture_cache.entries,texture_cache.evictions,texture_cache.rejections);
  }
  if (cadence_active) REXLOG_INFO("gta4-cadence-title: frame={} enter-ns={} finish-ns={} published={} draws={} geometry={} output={}x{} submitted-batches={}",
      present.submitted_frame,present_enter_ns,ui::FramePacerNowNs(),published,frame_draws,
      frame_geometry,output_width,output_height,submitted);
  frame_draws = frame_geometry = frame_resolves = frame_clears = 0;
  target_observations = {};
  if (!published && error.empty()) error = "Presenter did not accept the title output";
  return published;
}
}  // namespace rex::graphics::gta4_metal
