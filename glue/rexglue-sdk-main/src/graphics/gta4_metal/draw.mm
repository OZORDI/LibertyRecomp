#include "scene_native_pass.h"
#include "material_binding.h"
#include <rex/graphics/gta4_native/fusion_tone_lut.h>
#include <rex/graphics/gta4_native/surface_view.h>
#include "renderer_state.h"
#include "hot_cvars.h"
#include "../gta4_native/modern_shader_options.h"
#include <rex/diagnostics/policy.h>
#include <rex/logging.h>
#include <rex/cvar.h>
#include "rectangle_geometry.h"
#include "temporal/composite_contract.h"
#include "temporal/draw_policy.h"
#include "temporal/exposure_contract.h"
#include "../gta4_native/native_shader_booleans.h"
#include "../gta4_native/native_stencil_volume_policy.h"
#include "../gta4_native/native_triangle_fan.h"
#include "../gta4_native/native_clip_control.h"
#include "../gta4_native/native_resolve_policy.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace rex::graphics::gta4_metal {
namespace {
// The retail receivers' PCF radii are shadow-map UV offsets sized for the
// 1280-texel SHADOW_MAP_DIR (5 x the stock 256 base). Keep their footprint in
// texels on larger maps, then apply the softness multiplier.
float SunShadowKernelScale(uint32_t sun_shadow_map_width) {
  constexpr double kRetailSunShadowMapWidth = 1280.0;
  if (!sun_shadow_map_width) return 0.0f;
  const double softness = g_shadow_softness.load(std::memory_order_relaxed);
  return float(softness * kRetailSunShadowMapWidth / double(sun_shadow_map_width));
}
template<class T> T ReadCommand(std::span<const std::byte> bytes) {
  T result{}; std::memcpy(&result,bytes.data(),sizeof(result)); return result;
}
template<class T> std::span<const uint8_t> Bytes(const T& value) {
  return {reinterpret_cast<const uint8_t*>(&value),sizeof(value)};
}
}

bool Renderer::State::CaptureTargets(const scene::ViewInput& view,uint32_t colors,bool depth,
    Targets& target,std::string& error) {
  using namespace gta4_native;
  target={};
  color_bindings=view.colors;
  depth_binding=view.depth;
  bool any=false,all_multisampled=true,reflection=false;
  auto inspect=[&](const SurfaceDescriptor& descriptor) {
    if(!descriptor.handle) return;
    any=true; all_multisampled&=descriptor.sample_type!=0;
    reflection|=resources.IsReflection(descriptor.handle);
  };
  for(uint32_t i=0;i<kRenderTargetCount;++i) if(colors&(1u<<i)) inspect(color_bindings[i]);
  if(depth) inspect(depth_binding);
  const uint32_t override_samples=!reflection && any && all_multisampled ?
      GetAntiAliasingRoute(anti_aliasing).scene_sample_count : 0;
  auto admit=[&](const std::shared_ptr<SurfaceResource>& image) {
    if(!image) return false;
    if(!target.width) {
      target.width=uint32_t(image->image.width); target.height=uint32_t(image->image.height);
      target.logical_width=image->descriptor.width; target.logical_height=image->descriptor.height;
      target.samples=uint32_t(image->image.sampleCount); return true;
    }
    if(target.width!=image->image.width || target.height!=image->image.height ||
        target.logical_width!=image->descriptor.width || target.logical_height!=image->descriptor.height ||
        target.samples!=image->image.sampleCount) {
      error="Title attachments have incompatible dimensions or sample counts"; return false;
    }
    return true;
  };
  for(uint32_t i=0;i<kRenderTargetCount;++i) {
    if(!(colors&(1u<<i)) || !color_bindings[i].handle) continue;
    target.colors[i]=resources.Surface(color_bindings[i],false,error,override_samples);
    if(!admit(target.colors[i])) return false;
    target.color_mask|=1u<<i;
  }
  if(depth && depth_binding.handle) {
    target.depth=resources.Surface(depth_binding,true,error,override_samples);
    if(!admit(target.depth)) return false;
  }
  if (!target.width) {
    const SurfaceDescriptor* extent = depth_binding.handle ? &depth_binding : nullptr;
    for (const auto& color : color_bindings) if (color.handle) { extent = &color; break; }
    target.width = target.logical_width = extent ? extent->width : 1;
    target.height = target.logical_height = extent ? extent->height : 1;
    target.samples = 1;
    // All write/test masks can be disabled between visible draws. Recover the
    // actual bound extent before deciding continuity, including scaled/MSAA
    // targets. This does not allocate storage or infer another resource alias.
    const auto existing = extent ? resources.FindSurface(extent->handle) : nullptr;
    if (existing && NativeProducerResolveDescriptorsEqual(existing->descriptor, *extent)) {
      target.width = uint32_t(existing->image.width);
      target.height = uint32_t(existing->image.height);
      target.samples = uint32_t(existing->image.sampleCount);
    }
  }
  // Pipeline write/test masks are not attachment bindings. Retain compatible
  // inactive attachments already in this encoder, rather than storing/loading
  // them whenever a material disables depth or color writes. The sampled texture
  // store uses separate resolved images; every resolve/upload/readback still
  // closes the encoder before introducing a sampling dependency.
  // active_targets is cleared by EndRender (every image operation, readback,
  // flush and publication), not by a task-completion seal: sealed adjacent
  // owned segments are joined into one consumer encoder (EncodeFollowing), so
  // retention must survive CompleteTask -> Drain(kTaskChange). Gating it on
  // pending() split deferred lighting into one render pass per draw.
  if (target.width && !reflection &&
      target.width == active_targets.width &&
      target.height == active_targets.height && target.samples == active_targets.samples &&
      target.logical_width == active_targets.logical_width && target.logical_height == active_targets.logical_height) {
    // A retained attachment is never written by this draw. Accept the same
    // surface object and host image when its decoded view is unchanged: that
    // is the identity ResourceStore::Surface itself uses to return the same
    // image. Deferred lighting rebinds RT0 for each stencil-mark draw with only
    // surface+28 bits outside the EDRAM base (address & 0x7FF) changed.
    const auto retained = [&](const std::shared_ptr<SurfaceResource>& previous, const SurfaceDescriptor& binding) {
      if (!previous || resources.IsReflection(binding.handle) || resources.FindSurface(binding.handle) != previous)
        return false;
      if (NativeProducerResolveDescriptorsEqual(previous->descriptor, binding)) return true;
      GuestSurfaceView stored{}, bound{};
      return previous->descriptor.handle == binding.handle && previous->descriptor.flags == binding.flags &&
          previous->descriptor.format == binding.format &&
          DecodeGuestSurfaceView(previous->descriptor, previous->depth, stored) &&
          DecodeGuestSurfaceView(binding, previous->depth, bound) && stored == bound;
    };
    for (size_t i = 0; i < target.colors.size(); ++i) {
      if (!target.colors[i] && retained(active_targets.colors[i], color_bindings[i])) {
        target.colors[i] = active_targets.colors[i];
        target.color_mask |= uint32_t{1} << i;
      }
    }
    if (!target.depth && retained(active_targets.depth, depth_binding)) target.depth = active_targets.depth;
  }
  return true;
}

bool Renderer::State::CaptureSceneInput(const scene::Input& input,std::string& error) {
  using namespace gta4_native;
  diagnostic_point="scene.source";
  const auto& range=input.primitive;
  const uint32_t guest_device=input.device;
  uint32_t type=range.topology,first=range.first,count=range.count;
  const uint32_t up_stride=range.inline_stride,restart_value=range.restart_index;
  const size_t up_size=range.inline_vertices.size();
  int32_t base_vertex=range.base_vertex;
  bool indexed=range.source==scene::PrimitiveInput::Source::kIndexed;
  const bool restart=range.restart,up=range.source==scene::PrimitiveInput::Source::kInline;
  const LightingContext& lighting=input.lighting;
  if(!count) return true;
  if(count>16u*1024u*1024u || uint64_t(first)+count>UINT32_MAX) {error="Scene primitive range exceeds its bound"; return false;}
  if(input.material.vertex_constants.size()!=0x1000 || input.material.pixel_constants.size()!=0xE00 ||
      !input.geometry.layout) {error="Scene material or geometry inputs are incomplete";return false;}
  if(!UseSceneLayout(input.geometry.layout,error))return false;
  vertex_shader=input.material.vertex_program;pixel_shader=input.material.pixel_program;
  declaration=input.geometry.layout->handle;index_buffer=input.geometry.indices;
  for(size_t i=0;i<streams.size();++i) {
    const auto& source=input.geometry.streams[i];streams[i]={source.handle,source.offset,source.stride};
  }
  {
    const auto checked=scene_resource_tracking.Apply(resources,input);
    if (checked.ambiguous_gpu || checked.capacity_failures) {
      ++scene_allocation_diagnostics;
      if (scene_allocation_diagnostics<=4 || scene_allocation_diagnostics%4096==0)
        REXLOG_INFO("gta4-scene: allocation-evidence ambiguous-gpu={} incomplete={} capacity={} retired={} checked={} history=unknown",
            checked.ambiguous_gpu,checked.incomplete,checked.capacity_failures,
            checked.lifetime_retirements,checked.content_validations);
    }
  }
  auto fixed=input.material.raster;
  const uint32_t source_first=first,source_count=count;
  const bool source_indexed=indexed;
  if(HasUnsupportedNativeUserClipPlanes(fixed.clip_control)) {error="Unsupported guest clip plane configuration"; return false;}
  const auto vdecl=declarations.find(declaration);
  if(vdecl==declarations.end()) {error="Draw has no registered vertex declaration"; return false;}
  const auto pixel=shaders.find(pixel_shader);
  const uint32_t output_mask=pixel==shaders.end()?0:pixel->second.color_output_mask;
  const uint32_t requested_colors=NativeColorTargetMaskFromWriteMask(fixed.color_write_mask)&output_mask;
  if(!Begin(error)) return false;
  Targets targets;
  diagnostic_point="draw.targets";
  if(!CaptureTargets(input.View(),requested_colors,fixed.depth_enable||fixed.stencil_enable,targets,error)) return false;
  const auto skipped=[&](const char* reason) {
    if (!cadence_active || cadence_skip_reports>=16) return;
    ++cadence_skip_reports;
    REXLOG_INFO("gta4-cadence-skipped: reason={} ps={:016X} target={:08X} extent={}x{} count={} samples={:X} viewport={},{},{},{} scissor={},{},{},{}",
        reason,pixel==shaders.end()?0:pixel->second.hash,color_bindings[0].handle,targets.width,targets.height,count,fixed.sample_mask,
        std::bit_cast<float>(fixed.viewport_bits[0]),std::bit_cast<float>(fixed.viewport_bits[1]),
        std::bit_cast<float>(fixed.viewport_bits[2]),std::bit_cast<float>(fixed.viewport_bits[3]),
        fixed.scissor[0],fixed.scissor[1],fixed.scissor[2],fixed.scissor[3]);
  };
  if(!temporal::FiniteViewport(fixed)){error="Nonfinite viewport";return false;}
  if(!temporal::RasterHasArea(fixed,targets.logical_width,targets.logical_height)){
    skipped("empty-viewport-or-scissor");
    modern_diagnostics.SkySkipped(diagnostic_command,pixel==shaders.end()?0:pixel->second.hash,
        uint32_t(Phase()),"empty-viewport-or-scissor");return true;
  }
  uint32_t guest_samples=targets.samples;
  for (size_t i = 0; i < targets.colors.size(); ++i) {
    if ((requested_colors & (uint32_t{1} << i)) && targets.colors[i]) {
      guest_samples = 1u << targets.colors[i]->descriptor.sample_type; break;
    }
  }
  if ((fixed.depth_enable || fixed.stencil_enable) && targets.depth)
    guest_samples = 1u << targets.depth->descriptor.sample_type;
  const auto mask=SelectNativePipelineSampleMask(fixed.sample_mask,guest_samples,targets.samples);
  if(!mask.representable) {error="Guest sample mask cannot be represented at the selected sample count"; return false;}
  if(!mask.host_mask){skipped("zero-sample-mask");modern_diagnostics.SkySkipped(diagnostic_command,pixel==shaders.end()?0:pixel->second.hash,
      uint32_t(Phase()),"zero-sample-mask");return true;}
  if(mask.host_mask!=NativeActiveSampleBits(targets.samples)) {
    error="Partial fixed sample mask requires a Metal raster-mask shader variant"; return false;
  }
  if(fixed.negative_one_to_one_clip_space) {
    error="Negative-one-to-one clipping requires a Metal vertex clip-range variant"; return false;
  }
  // Start all independent texture misses before pipeline and geometry work.
  // SetTexture provides earlier lookahead; this also covers unchanged bindings
  // whose backing was dirtied and any direct guest state updates.
  if (g_hot_cvars.prepare_textures.load(std::memory_order_relaxed)) {
    const auto vertex = shaders.find(vertex_shader);
    const uint32_t used = (vertex != shaders.end() ? vertex->second.used_texture_mask : 0) |
        (pixel != shaders.end() ? pixel->second.used_texture_mask : 0);
    for (uint32_t stage = 0; stage < kTextureStageCount; ++stage) {
      if (!(used & (1u << stage))) continue;
      const uint32_t handle = input.material.Bindings()[stage].handle;
      if (!handle) continue;
      xenos::xe_gpu_texture_fetch_t fetch{};
      auto* words = reinterpret_cast<uint32_t*>(&fetch);
      for (size_t word = 0; word < 6; ++word)
        words[word] = input.material.Bindings()[stage].fetch[word];
      resources.PrefetchTexture(handle, fetch);
    }
  }
  auto& temporal=temporal_scene;
  const bool temporal_extent=temporal.active&&targets.samples==1&&targets.width==temporal.config.input_width&&targets.height==temporal.config.input_height&&
      std::none_of(targets.colors.begin(),targets.colors.end(),[&](const auto& c){return c&&resources.IsReflection(c->descriptor.handle);})&&
      (!targets.depth||!resources.IsReflection(targets.depth->descriptor.handle));
  if(temporal.active&&fixed.depth_enable&&fixed.depth_write_enable&&requested_colors&&targets.width==temporal.config.input_width&&targets.height==temporal.config.input_height&&temporal.diagnostic_depth_draws++<6&&temporal.metadata.sequence%60==0)
    REXLOG_INFO("gta4-temporal-input-observation frame={} phase={} main={} expected-view={:X} draw-view={:X} draw-seq={} input={}x{} target={}x{} logical={}x{} samples={} colors={} depth={:X} depth-reflection={} pixel={:X}",
      temporal.metadata.sequence,uint32_t(Phase()),temporal.main_view,temporal.metadata.view,temporal.observed_view,temporal.observed_sequence,
      temporal.config.input_width,temporal.config.input_height,targets.width,targets.height,targets.logical_width,targets.logical_height,targets.samples,requested_colors,
      targets.depth?targets.depth->descriptor.handle:0,targets.depth&&resources.IsReflection(targets.depth->descriptor.handle),pixel!=shaders.end()?pixel->second.hash:0);
  // The title schedules phase markers on one thread and executes cached draws
  // on another. Classify the actual shader/resource contract, not the ambient
  // diagnostic phase stack, which may already describe the following pass.
  const auto composite_contract=pixel!=shaders.end()?temporal::CompositeForShader(pixel->second.hash):std::nullopt;
  const bool final_composite_execution=temporal.execution_composite&&temporal.execution_final_composite&&
      temporal.execution_composite_scope&&temporal.execution_composite_scope==temporal.active_composite_scope;
  const bool composite_draw=temporal_extent&&final_composite_execution&&composite_contract.has_value();
  if(composite_contract&&temporal.active&&!composite_draw&&!temporal.HasSceneOutput()){
    static uint32_t rejected_composites=0;
    if(rejected_composites++<40)
      REXLOG_INFO("gta4-temporal-composite-rejected scene-seq={} draw-seq={} extent={} target={}x{} input={}x{} "
          "composite-flag={} final-flag={} scope={} active-scope={} ps={:016X}",
          temporal.metadata.sequence,temporal.observed_sequence,temporal_extent,targets.width,targets.height,
          temporal.config.input_width,temporal.config.input_height,temporal.execution_composite,
          temporal.execution_final_composite,temporal.execution_composite_scope,temporal.active_composite_scope,
          pixel->second.hash);
  }
  const bool stock_composite_filter=composite_draw&&composite_contract->filter==temporal::CompositeFilter::kStockF6;
  const auto* primary_depth=targets.depth?resources.Virtual(targets.depth->descriptor.handle):nullptr;
  const auto* primary_color=targets.colors[0]?resources.Virtual(targets.colors[0]->descriptor.handle):nullptr;
  // Diagnostic: primary G-buffer writes that arrive while no temporal scene is
  // open, or after it was already resolved, are lost to TAA for their frame.
  if(targets.samples==1&&(requested_colors&7u)==7u&&fixed.depth_enable&&fixed.depth_write_enable&&
     primary_depth&&primary_depth->scale_domain==VirtualResourceScaleDomain::kPrimaryScene&&
     primary_color&&primary_color->scale_domain==VirtualResourceScaleDomain::kPrimaryScene){
    if(!temporal.active){
      ++temporal.orphan_gbuffer_draws;
      if(temporal.orphan_gbuffer_draws<=12||temporal.orphan_gbuffer_draws%5000==0)
        REXLOG_INFO("gta4-temporal-orphan-gbuffer count={} draw-seq={} draw-view={:X} last-scene-seq={} last-scene-view={:X} renderer-frame={}",
            temporal.orphan_gbuffer_draws,temporal.observed_sequence,temporal.observed_view,
            temporal.metadata.sequence,temporal.metadata.view,submitted);
    }
    else if(temporal.HasSceneOutput())++temporal.late_gbuffer_draws;
    else ++temporal.scene_gbuffer_draws;
  }
  const bool registered_primary=temporal_extent&&primary_depth&&
      primary_depth->scale_domain==VirtualResourceScaleDomain::kPrimaryScene&&
      ((primary_color&&primary_color->scale_domain==VirtualResourceScaleDomain::kPrimaryScene&&(requested_colors&7u)==7u)||
       (!requested_colors&&fixed.depth_enable&&fixed.depth_write_enable&&
        (temporal.execution_scene_geometry||lighting.stage==RenderExecutionStage::kSceneToGBuffer)));
  // Main GBuffer resources have explicit title-proven ownership. The renderer
  // consumes the execution camera for that view, not a still-changing CPU
  // scheduling object captured before the queued scene starts.
  const bool primary_geometry=registered_primary&&!temporal.ui_active&&!composite_draw&&
      !temporal::IsScreenExecution(temporal.execution_screen_space,lighting);
  if(primary_geometry&&!temporal.jitter_decided)temporal.AdoptExecutionCamera();
  if(temporal.active&&temporal.metadata.sequence%60==0&&temporal.diagnostic_depth_draws==1){
    const auto& p=temporal.execution_projection;
    REXLOG_INFO("gta4-temporal-execution frame={} primary={} depth-domain={} color-domain={} camera-valid={} adopted={} p={},{},{},{},{},{}",
      temporal.metadata.sequence,registered_primary,primary_depth?int(primary_depth->scale_domain):-1,primary_color?int(primary_color->scale_domain):-1,
      temporal.execution_camera_valid,temporal.adopted_camera,p[0],p[5],p[10],p[11],p[14],p[15]);
  }
  const bool execution_camera_matches=temporal.IsExecutionCamera();
  const auto scene_policy=temporal::ClassifySceneDraw(temporal_extent,temporal.ui_active,composite_draw,
      registered_primary,temporal.execution_scene_geometry,temporal.execution_screen_space,
      execution_camera_matches,lighting);
  const bool world=scene_policy.world;
  bool scene_blending=false;
  for(size_t i=0;i<fixed.blend_controls.size();++i)
    if((requested_colors&(uint32_t{1}<<i))&&IsNativeBlendControlEnabled(fixed.blend_controls[i]))scene_blending=true;
  // A depth-writing world draw is the front surface wherever it passes the
  // depth test, blended or not. It writes its own motion and expected previous
  // depth, so depth, motion and previous depth always describe one surface
  // (otherwise a blended depth writer leaves the occluded surface's vectors
  // under its own depth). Blending additionally makes its color reactive.
  targets.temporal_motion=world&&fixed.depth_enable&&fixed.depth_write_enable;
  targets.temporal_reactive=(world||scene_policy.effect)&&requested_colors&&
      (scene_blending||!targets.temporal_motion);
  targets.temporal_jitter=world&&temporal::AdmitJitter(temporal.jitter_decided,temporal.jitter_eligible,
      temporal.metadata.jitter_applied,execution_camera_matches,scene_policy.primary);
  targets.temporal_ui=temporal_extent&&temporal.ui_active&&temporal.composite_source&&targets.colors[0]==temporal.composite_source&&requested_colors;
  uint32_t temporal_ui_mode=0;
  if(targets.temporal_ui){
    const auto b=DecodeNativeBlendControl(fixed.blend_controls[0]);
    if(!IsNativeBlendControlEnabled(fixed.blend_controls[0]))temporal_ui_mode=1;
    else if(b.color_operation==0){
      if(b.source_color==1&&b.destination_color==0)temporal_ui_mode=1;
      if(b.source_color==6&&b.destination_color==7)temporal_ui_mode=2;
      if(b.source_color==1&&b.destination_color==7)temporal_ui_mode=3;
      if(b.source_color==1&&b.destination_color==1)temporal_ui_mode=4;
      if(b.source_color==6&&b.destination_color==1)temporal_ui_mode=5;
      if(b.source_color==10&&b.destination_color==11)temporal_ui_mode=7;
      if(b.source_color==10&&b.destination_color==1)temporal_ui_mode=8;
    }
    if(!temporal_ui_mode){
      if(temporal.ui_exact&&temporal.metadata.sequence%60==0)REXLOG_INFO("gta4-temporal-ui-unsupported frame={} src={} dst={} op={} src-alpha={} dst-alpha={} alpha-op={} blend={:X} vs={:X} ps={:X}",
        temporal.metadata.sequence,b.source_color,b.destination_color,b.color_operation,b.source_alpha,b.destination_alpha,b.alpha_operation,
        fixed.blend_controls[0],shaders.find(vertex_shader)!=shaders.end()?shaders.find(vertex_shader)->second.hash:0,pixel!=shaders.end()?pixel->second.hash:0);
      temporal.ui_exact=false;targets.temporal_ui=false;
    }
  }
  diagnostic_point="draw.pipeline";
  auto* pipeline=DrawPipeline(targets,fixed,vdecl->second,up,up_stride,error);
  if(!pipeline) return false;
  auto depth_state=DescribeDepthState(fixed,bool(targets.depth),error); if(!depth_state) return false;
  diagnostic_point="draw.geometry";
  MTLPrimitiveType primitive;
  switch(type) {
    case 2:primitive=MTLPrimitiveTypeLine; break;
    case 3:primitive=MTLPrimitiveTypeLineStrip; break;
    case 4:case 5:case 13:primitive=MTLPrimitiveTypeTriangle; break;
    case 6:primitive=MTLPrimitiveTypeTriangleStrip; break;
    case 8:primitive=up?MTLPrimitiveTypeTriangle:MTLPrimitiveTypeTriangleStrip; break;
    default:error="Unsupported title primitive topology"; return false;
  }
  id<MTLBuffer> indices=nil; size_t index_offset=0; bool index32=false;
  std::vector<uint32_t> converted_indices;
  if(indexed) {
    index_buffer=input.geometry.indices;
    indices=resources.IndexBuffer(index_buffer,index32,error); if(!indices) return false;
    const size_t element=index32?sizeof(uint32_t):sizeof(uint16_t);
    if((uint64_t(first)+count)>indices.length/element) {error="Index draw exceeds its captured buffer"; return false;}
    index_offset=size_t(first)*element;
  }
  const bool strip=type==3 || type==6 || type==8;
  if(type==5 || type==13 || (strip && restart)) {
    if(type==13 && count%4) {error="Incomplete guest quad list"; return false;}
    // Mapping is immutable for this captured generation; do not message Metal
    // once for every index in the same fan/strip/quad conversion.
    const auto* mapping=indexed?static_cast<const uint8_t*>(indices.contents):nullptr;
    if(indexed&&!mapping){error="Converted index buffer has no CPU mapping";return false;}
    const auto* source=indexed?mapping+index_offset:nullptr;
    auto read=[&](uint32_t index) {
      if(!indexed) return first+index;
      if(index32) {uint32_t value; std::memcpy(&value,source+size_t(index)*4,4); return value;}
      uint16_t value; std::memcpy(&value,source+size_t(index)*2,2); return uint32_t(value);
    };
    auto is_restart=[&](uint32_t index) {return indexed && restart && index==restart_value;};
    if(type==5) {
      VisitNativeTriangleFan(count,read,is_restart,[&](uint32_t a,uint32_t b,uint32_t c) {
        converted_indices.insert(converted_indices.end(),{a,b,c});
      });
    } else if(type==13) {
      converted_indices.reserve(size_t(count)/4*6);
      for(uint32_t i=0;i<count;i+=4) {
        const uint32_t a=read(i),b=read(i+1),c=read(i+2),d=read(i+3);
        converted_indices.insert(converted_indices.end(),{a,b,c,a,c,d});
      }
    } else {
      converted_indices.reserve(count);
      for(uint32_t i=0;i<count;++i) {const uint32_t value=read(i); converted_indices.push_back(is_restart(value)?UINT32_MAX:value);}
    }
    if(converted_indices.empty()) return true;
    // Converted topology remains owned CPU data until its sealed scene is consumed.
    // There is no provisional GPU upload to copy a second time during capture.
    indices=nil; index_offset=0; indexed=true; index32=true;
    count=uint32_t(converted_indices.size()); first=0;
  }
  std::array<id<MTLBuffer>,kVertexStreamCount> vertices{};
  std::array<NSUInteger,kVertexStreamCount> offsets{};
  std::vector<uint8_t> scene_up_bytes;
  if(up) {
    if(up_size>4u*1024u*1024u || !up_stride || uint64_t(up_stride)*count>up_size) {
      // Converted fan/quad index count is not the original vertex count.
      if(!up_stride || uint64_t(up_stride)*range.count>up_size || up_size>4u*1024u*1024u) {
        error="Invalid UP vertex payload extent"; return false;
      }
    }
    const auto payload=range.inline_vertices; if(payload.empty()) {error="Scene inline vertex payload is empty"; return false;}
    struct Input {uint32_t location; MetalVertexScalar numeric_type;};
    std::array<Input,kMetalArchiveMaximumAttributes> input_storage{};
    if(pipeline->vertex.attribute_count>input_storage.size()){error="UP vertex metadata exceeds its bound";return false;}
    for(uint32_t i=0;i<pipeline->vertex.attribute_count;++i)
      input_storage[i]={pipeline->vertex.attributes[i].semantic_location,pipeline->vertex.attributes[i].scalar_type};
    struct Inputs {std::span<const Input> vertex_inputs;} inputs{{input_storage.data(),pipeline->vertex.attribute_count}};
    const bool rectangle = type == uint32_t(xenos::PrimitiveType::kRectangleList);
    const uint64_t expanded_size = rectangle ? uint64_t(count) * 2 * up_stride : up_size;
    if (!expanded_size || expanded_size > 4u * 1024u * 1024u || (rectangle && count % 3)) {
      error = "Invalid rectangle-list payload extent"; return false;
    }
    scene_up_bytes.resize(size_t(expanded_size));
    if (rectangle) {
      // Do not read write-combined GPU uploads to synthesize the fourth corner.
      std::vector<uint8_t> host_vertices(payload.size());
      core::ConvertGuestVertexPayload(host_vertices.data(), payload.data(), payload.size(),
          vdecl->second, inputs, 0, 0, up_stride);
      if (!ExpandRectangleList(host_vertices, count, up_stride, vdecl->second.elements,
          scene_up_bytes)) {
        error = "Rectangle-list corner reconstruction failed"; return false;
      }
      count *= 2;
    } else {
      core::ConvertGuestVertexPayload(scene_up_bytes.data(), payload.data(), payload.size(),
          vdecl->second, inputs, 0, 0, up_stride);
    }
    offsets[0]=0;
  } else {
    for(uint32_t i=0;i<kVertexStreamCount;++i) {
      if(!pipeline->strides[i]) continue;
      const uint32_t handle=input.geometry.streams[i].handle;
      if(!handle) {error="Active vertex stream has no guest backing"; return false;}
      vertices[i]=resources.VertexBuffer(handle,vdecl->second,pipeline->vertex,i,streams[i].offset,pipeline->strides[i],error);
      offsets[i]=streams[i].offset;
      if(!vertices[i]) return false;
    }
  }
  std::array<std::array<uint64_t,kTextureStageCount>,5> heaps{};
  for(size_t heap=0;heap<4;++heap) heaps[heap].fill(fallback_textures[heap].gpuResourceID._impl);
  heaps[4].fill(fallback_sampler.gpuResourceID._impl);
  std::array<id<MTLTexture>,kTextureStageCount> sampled_images{};
  std::array<SceneDraw::Texture,kTextureStageCount> scene_textures{};
  std::array<ModernTextureTrace, 3> postfx_trace_inputs{};
  const bool trace_postfx = modern_diagnostics.enabled() && pipeline->has_pixel && SupportsSplitPostFx(pipeline->pixel.hash);
  diagnostic_point="draw.textures";
  core::SharedConstants shared{};
  const uint32_t used=pipeline->vertex.used_texture_mask | (pipeline->has_pixel?pipeline->pixel.used_texture_mask:0);
  // Modern sun shadows sample tree imposter casters bilinearly so their alpha
  // test cuts smooth, leaf-like outlines instead of 64x64 texel squares.
  const auto* depth_virtual=targets.depth?resources.Virtual(targets.depth->descriptor.handle):nullptr;
  const bool smooth_tree_imposter=pipeline->has_pixel && pipeline->pixel.hash==kTreeImposterShadowShader &&
      depth_virtual && depth_virtual->constructor_caller==kSunShadowMapConstructor &&
      g_sun_lighting_cvars.enabled.load(std::memory_order_relaxed);
  for(uint32_t stage=0;stage<kTextureStageCount;++stage) {
    shared.texture_2d_indices[stage]=shared.texture_2d_array_indices[stage]=stage;
    shared.texture_3d_indices[stage]=shared.texture_cube_indices[stage]=shared.sampler_indices[stage]=stage;
    if(!(used&(1u<<stage))) continue;
    const uint32_t handle=input.material.Bindings()[stage].handle;
    resources.RegisterFont(handle,input.material.Bindings()[stage].font_id);
    diagnostic_texture_stage=stage; diagnostic_texture_handle=handle;
    xenos::xe_gpu_texture_fetch_t fetch{};
    auto* words=reinterpret_cast<uint32_t*>(&fetch);
    for(size_t word=0;word<6;++word) words[word]=input.material.Bindings()[stage].fetch[word];
    if(smooth_tree_imposter&&stage==0) fetch.min_filter=fetch.mag_filter=xenos::TextureFilter::kLinear;
    scene_textures[stage].fetch = std::bit_cast<std::array<uint32_t,6>>(fetch);
    shared.sampler_lod_bias[stage]=float(fetch.lod_bias)/32.0f;
    if(!handle) {
      if (fire_active) FireTraceLog("metal-texture",fmt::format("capture={} draw={} stage={} handle=0 fallback=true",fire_capture,fire_draw+1,stage));
      continue;
    }
    const MaterialBinding* prepared=cache_material_bindings&&!fire_active&&!profile_enabled&&!trace_postfx
        ?resources.FindMaterialBinding(handle,fetch):nullptr;
    std::shared_ptr<TextureResource> owner;
    TextureResource* resource=nullptr;
    id<MTLTexture> image=nil;id<MTLSamplerState> sampler=nil;
    if(prepared){resource=prepared->resource;image=prepared->image;sampler=prepared->sampler;}
    else{
      owner=PrepareTexture(handle,fetch,error);if(!owner)return false;
      ProfileRead(owner,1);resource=owner.get();
      image=resources.View(owner,fetch,error);sampler=resources.Sampler(fetch,error,resource);
      if(!image||!sampler)return false;
      if(cache_material_bindings)prepared=resources.RememberMaterialBinding(handle,fetch,owner,image,sampler);
    }
    // Reconstruct material detail at display resolution. Shadow/depth maps,
    // reflection targets, LUTs, vertex texture fetches, UI and postfx retain
    // their original sampling contract and the title's own bias is preserved.
    const bool scene_material=world&&targets.temporal_jitter&&(prepared?prepared->mip_levels:image.mipmapLevelCount)>1&&
        (image.textureType==MTLTextureType2D||image.textureType==MTLTextureType2DArray)&&
        !resource->gpu_produced&&!resources.Virtual(handle)&&
        pipeline->has_pixel&&(pipeline->pixel.used_texture_mask&(1u<<stage))&&
        !(pipeline->vertex.used_texture_mask&(1u<<stage));
    shared.sampler_lod_bias[stage]+=temporal::MaterialMipBias(temporal.config,scene_material);
    if (fire_active) FireTraceLog("metal-texture",fmt::format(
        "capture={} draw={} stage={} handle={:08X} generation={} serial={} initialized={} gpu-produced={} format={} extent={}x{} fallback=false fetch={:08X},{:08X},{:08X},{:08X},{:08X},{:08X}",
        fire_capture,fire_draw+1,stage,handle,resource->generation,resource->content_serial,resource->initialized,resource->gpu_produced,
        uint32_t(image.pixelFormat),image.width,image.height,words[0],words[1],words[2],words[3],words[4],words[5]));
    for(const auto& color:targets.colors) if(color && color->image==resource->image) {error="Draw samples its active color attachment"; return false;}
    if(targets.depth && targets.depth->image==resource->image) {error="Draw samples its active depth attachment"; return false;}
    const size_t heap=prepared?prepared->heap:image.textureType==MTLTextureTypeCube?3:image.textureType==MTLTextureType3D?2:image.textureType==MTLTextureType2DArray?1:0;
    heaps[heap][stage]=prepared?prepared->image_id:image.gpuResourceID._impl;
    heaps[4][stage]=prepared?prepared->sampler_id:sampler.gpuResourceID._impl;
    sampled_images[stage]=image;
    {
      auto& captured = scene_textures[stage];
      captured.image = image; captured.storage = resource->image; captured.sampler = sampler;
      captured.handle = handle; captured.generation = resource->generation;
      captured.serial = resource->content_serial;
      captured.heap = uint32_t(heap);
      captured.immutable = !resource->gpu_produced && !resource->packed_alias &&
          !(resource->image.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite));
      captured.source_image = image;
      // Mutable GPU outputs are retained in this submission's ordering domain.
      // Every overwrite/resolve/readback seals earlier consumers before proceeding.
    }
    if (trace_postfx && stage < postfx_trace_inputs.size())
      postfx_trace_inputs[stage] = {handle, uint32_t(image.width), uint32_t(image.height), resource->generation, resource->initialized};
  }
  const auto use_produced_image = [&](uint32_t stage, id<MTLTexture> image) {
    auto& binding=scene_textures[stage];
    binding.image=binding.storage=binding.source_image=image;
    binding.handle=0; binding.generation=0; binding.serial=++content_serial;
    binding.immutable=false; binding.owned_input.reset(); binding.heap=0;
    if(!binding.sampler) binding.sampler=fallback_sampler;
    sampled_images[stage]=image; heaps[0][stage]=image.gpuResourceID._impl;
    heaps[4][stage]=binding.sampler.gpuResourceID._impl;
  };
  diagnostic_point="draw.modern-effects";
  const bool cloud_draw = modern.settings().enabled && pipeline->has_pixel &&
      (pipeline->variant & 2u) && IsFusionSkyShader(pipeline->pixel.hash) &&
      std::none_of(targets.colors.begin(), targets.colors.end(), [&](const auto& color) {
        return color && resources.IsReflection(color->descriptor.handle);
      });
  if (cloud_draw) {
    fusion_cloud_ready = false;
    const uint64_t bytes = uint64_t(targets.width) * targets.height * sizeof(float);
    if (bytes && bytes <= 128ull * 1024 * 1024) {
      if (!fusion_cloud_mask || fusion_cloud_mask.length != bytes)
        fusion_cloud_mask = [context->device newBufferWithLength:bytes options:MTLResourceStorageModePrivate];
      if (fusion_cloud_mask) {
        EndRender();
        NativeBlitPass clear(SceneWorkKind::kClear);
        clear.label=@"Liberty sky mask clear";
        clear.Fill(fusion_cloud_mask,NSMakeRange(0,bytes),0);
        if (!clear.Submit(commands,error)) return false;
        fusion_cloud_width = targets.width; fusion_cloud_height = targets.height;
        fusion_cloud_ready = true; fusion_cloud_serial = ++content_serial;
      }
    }
  }
  if(composite_draw&&!stock_composite_filter){
    EndRender();std::string temporal_error;
    const auto exposure=temporal::ExposureForShader(pixel->second.hash);
    if(!exposure||!temporal.SetExposure(commands,sampled_images[exposure->adaptation_stage],
        std::bit_cast<float>(input.material.ConstantWord(exposure->exposure_guest_offset)),
        std::bit_cast<float>(input.material.ConstantWord(exposure->tone_guest_offset)),temporal_error)){
      error=exposure?temporal_error:"temporal composite exposure contract missing";return false;
    }
    const auto stage=composite_contract->scene_stage;
    temporal.composite_shader=pixel->second.hash;temporal.composite_scene_stage=stage;
    ProbeModernImage(sampled_images[stage],ModernProbeStage::kTemporalInput,pixel->second.hash);
    if(auto reconstructed=temporal.Resolve(commands,sampled_images[stage],temporal_error)){
      ProbeModernImage(reconstructed,ModernProbeStage::kTemporalOutput,pixel->second.hash);
      use_produced_image(stage,reconstructed);
    }else{
      // A failed allocation/encode must not silently expose a jittered scene.
      error="temporal composite output failed: "+temporal_error;return false;
    }
  }
  id<MTLTexture> diagnostic_composite_input=composite_contract?sampled_images[composite_contract->scene_stage]:nil;
  if (modern.settings().enabled && pipeline->has_pixel && (pipeline->variant & 2u) &&
      SupportsSplitPostFx(pipeline->pixel.hash) && Phase() == RenderPhase::kCompositePostFx) {
    SplitPostFxParameters parameters;
    for (size_t component = 0; component < 4; ++component) {
      parameters.dof_projection[component] = std::bit_cast<float>(input.material.ConstantWord(0x2490 + component * sizeof(uint32_t)));
      parameters.dof_distance[component] = std::bit_cast<float>(input.material.ConstantWord(0x24A0 + component * sizeof(uint32_t)));
      parameters.dof_blur[component] = std::bit_cast<float>(input.material.ConstantWord(0x24B0 + component * sizeof(uint32_t)));
    }
    EndRender();
    std::string dof_error;
    const auto postfx_half_scene = resources.FindTexture(postfx_half_scene_handle);
    auto half_scene = postfx_half_scene && postfx_half_scene->initialized
        ? postfx_half_scene->image : nil;
    if(composite_draw&&temporal.HasSceneOutput()&&temporal_upscale)half_scene=temporal.ResampleHalf(commands,half_scene,dof_error);
    ProbeModernImage(sampled_images[2],ModernProbeStage::kPostFxInput,pipeline->pixel.hash);
    DepthOfField::Probe dof_probe;
    if(ModernShaderGpuProbeEnabled()&&modern_diagnostics.ProbeFrame()) {
      // Allocation/clear readiness does not prove this frame's title resolve
      // produced the half-scene. Keep identity and writer evidence with pixels.
      if(modern_probe_counts[size_t(ModernProbeStage::kDofHalf)]<2) {
        const auto& half=postfx_half_scene;
        uint64_t subresource_writer=0;
        if(half) {
          const auto write=half->subresource_writes.find(0);
          if(write!=half->subresource_writes.end())subresource_writer=write->second;
        }
        REXLOG_INFO("gta4-modern-exec: backend=metal event=dof-half-lineage trace-frame={} command={} ps={:016X} "
            "handle={:08X} generation={} initialized={} storage-initialized={} gpu-produced={} content-serial={} "
            "subresource-writer={} resolve-writer={} resolve-source-generation={} resolve-source-writer={} "
            "submission={} resolve-recording={} resampled={}",
            modern_diagnostics.frame(),diagnostic_command,pipeline->pixel.hash,postfx_half_scene_handle,
            half?half->generation:0,half&&half->initialized,half&&half->storage_initialized,half&&half->gpu_produced,
            half?half->content_serial:0,subresource_writer,
            half?half->last_color_resolve.writer:0,half?half->last_color_resolve.key.source_generation:0,
            half?half->last_color_resolve.key.source_writer:0,submitted,
            half?half->last_color_resolve.key.recording:0,half&&half_scene!=half->image);
      }
      ProbeModernImage(half_scene,ModernProbeStage::kDofHalf,pipeline->pixel.hash,
          postfx_half_scene_handle,postfx_half_scene?postfx_half_scene->generation:0);
      ProbeModernImage(sampled_images[1],ModernProbeStage::kDofDepth,pipeline->pixel.hash);
      ProbeModernImage(sampled_images[0],ModernProbeStage::kDofMask,pipeline->pixel.hash);
      dof_probe=[&](id<MTLTexture> image,uint32_t pass) {
        static constexpr ModernProbeStage stages[]={ModernProbeStage::kDofStipple,ModernProbeStage::kDofBokeh,
            ModernProbeStage::kDofTent,ModernProbeStage::kDofCombine};
        ProbeModernImage(image,stages[pass],pipeline->pixel.hash);
      };
    }
    auto filtered = depth_of_field.Record(context, commands, sampled_images[2], half_scene,
        sampled_images[1], sampled_images[0], parameters, dof_error,dof_probe);
    const bool dof_applied = filtered != nil;
    if (trace_postfx) {
      ModernDofTrace trace;
      trace.pixel = pipeline->pixel.hash; trace.phase = uint32_t(Phase());
      trace.scene = postfx_trace_inputs[2]; trace.depth = postfx_trace_inputs[1]; trace.mask = postfx_trace_inputs[0];
      trace.half_scene = {postfx_half_scene_handle, uint32_t(half_scene.width), uint32_t(half_scene.height),
          postfx_half_scene ? postfx_half_scene->generation : 0, half_scene != nil};
      trace.parameters = parameters; trace.encoded = dof_applied;
      trace.reason = dof_applied ? "FusionFix-chain-recorded" : std::string_view(dof_error);
      modern_diagnostics.Dof(trace);
    }
    if (fusion_cloud_ready) {
      SunShaftDiagnostics sun_diagnostics;
      auto sun_parameters = BuildSunShaftParameters(&environment, parameters.dof_projection,&sun_diagnostics);
      if(ModernShaderGpuProbeEnabled()&&modern_diagnostics.ProbeFrame()&&
          modern_probe_counts[size_t(ModernProbeStage::kPostFxOutput)]<2)
        REXLOG_INFO("gta4-modern-exec: backend=metal event=sun-eligibility trace-frame={} command={} ps={:016X} "
            "reason={} missing-fields={:016X} environment-seq={} camera-altitude={} authored-intensity={} "
            "depth-near={} depth-far={} clip-w={} projection-scale={},{}",
            modern_diagnostics.frame(),diagnostic_command,pipeline->pixel.hash,sun_diagnostics.reason,
            sun_diagnostics.missing_fields,environment.source_sequence,environment.camera_altitude,
            environment.sun_shafts_intensity,parameters.dof_projection[0],parameters.dof_projection[1],
            sun_diagnostics.clip_w,environment.projection_matrix[0],environment.projection_matrix[5]);
      sun_parameters.cloud_mask_address = fusion_cloud_mask.gpuAddress;
      sun_parameters.cloud_width = fusion_cloud_width; sun_parameters.cloud_height = fusion_cloud_height;
      std::string sun_error;
      auto sun_result = sun_shafts.Record(context, commands, filtered ? filtered : sampled_images[2],
          sampled_images[1], fusion_cloud_mask, sun_parameters, sun_error);
      if (sun_result) filtered = sun_result;
      modern_diagnostics.Sun(pipeline->pixel.hash, sun_parameters, &environment,
          sun_result != nil && sun_parameters.valid,
          !sun_parameters.valid ? sun_diagnostics.reason :
          sun_result ? "prepass-radial24-radial24-add-recorded" : std::string_view(sun_error));
    } else {
      modern_diagnostics.Sun(pipeline->pixel.hash, {}, &environment, false, "cloud-mask-not-produced-this-frame");
    }
    if (filtered) {
      ProbeModernImage(filtered,ModernProbeStage::kPostFxOutput,pipeline->pixel.hash);
      diagnostic_composite_input=filtered;
      use_produced_image(2,filtered);
      shared.split_postfx_applied = dof_applied ? 1.0f : 0.0f;
    }
  } else if (trace_postfx) {
    modern_diagnostics.SkipPostFx(pipeline->pixel.hash, uint32_t(Phase()),
        !modern.settings().enabled ? "modern-shaders-off" :
        !(pipeline->variant & 2u) ? "replacement-not-selected" : "outside-composite-phase");
  }
  diagnostic_point="draw.sun-lighting";
  if (pipeline->has_pixel && pipeline->pixel.hash == kDeferredSunLightingShader &&
      g_sun_lighting_cvars.enabled.load(std::memory_order_relaxed) && sampled_images[4] && sampled_images[15]) {
    const auto& cvars = g_sun_lighting_cvars;
    SunLightingSettings settings;
    settings.anisotropy = cvars.anisotropy.load(std::memory_order_relaxed);
    settings.contact_shadows = cvars.contact_shadows.load(std::memory_order_relaxed);
    settings.gtao = cvars.gtao.load(std::memory_order_relaxed);
    settings.ao_radius = cvars.ao_radius.load(std::memory_order_relaxed);
    settings.ao_strength = cvars.ao_strength.load(std::memory_order_relaxed);
    settings.draw_distance = cvars.draw_distance.load(std::memory_order_relaxed);
    // Split sun draws reuse the mask only while both inputs hold the same
    // content: any depth or shadow-map write produces a new key.
    const uint64_t sun_inputs_key = (scene_textures[4].serial * 0x9E3779B97F4A7C15ull) ^
        (uint64_t(settings.anisotropy) * 0xD6E8FEB86659FD93ull) ^
        scene_textures[15].serial ^ (uint64_t(scene_textures[4].generation) << 40) ^
        (uint64_t(scene_textures[15].generation) << 20);
    if (!sun_lighting.Current(sun_inputs_key, sampled_images[4], sampled_images[15])) EndRender();
    std::string sun_error;
    if (auto mask = sun_lighting.Record(context, native_library, commands, sampled_images[4], sampled_images[15],
            input.material.pixel_constants, input.material.host_constants, settings,
            sun_inputs_key, sun_error)) {
      use_produced_image(15, mask);
      shared.sun_lighting_mask = 1.0f;
    } else if (!sun_error.empty()) {
      static std::atomic<uint32_t> reported{0};
      if (reported.fetch_add(1, std::memory_order_relaxed) < 4)
        REXLOG_WARN("gta4-metal: modern sun lighting unavailable, using retail shadows: {} "
            "(depth {}x{} format {} samples {}, shadow {}x{} format {})", sun_error,
            sampled_images[4].width, sampled_images[4].height, uint32_t(sampled_images[4].pixelFormat),
            sampled_images[4].sampleCount, sampled_images[15].width, sampled_images[15].height,
            uint32_t(sampled_images[15].pixelFormat));
    }
  }
  for(uint32_t i=0;i<4;++i) shared.color_output[i]=NativeColorOutput(color_bindings[i].address,targets.color_mask&(1u<<i));
  shared.booleans=PackNativeShaderBooleans(input.material.vertex_booleans,input.material.pixel_booleans);
  shared.half_pixel_offset_x=1.0f/float(targets.logical_width);
  shared.half_pixel_offset_y=-1.0f/float(targets.logical_height);
  if(scene_policy.primary&&execution_camera_matches)
    temporal.camera_half_pixel={shared.half_pixel_offset_x,shared.half_pixel_offset_y};
  shared.fragment_coordinate_scale_x=float(targets.logical_width)/float(targets.width);
  shared.fragment_coordinate_scale_y=float(targets.logical_height)/float(targets.height);
  for(size_t i=0;i<4;++i) shared.clip_plane[i]=std::bit_cast<float>(fixed.clip_plane_bits[i]);
  shared.clip_plane_enabled=(fixed.user_clip_plane_enable_mask&1u)!=0;
  shared.alpha_threshold=fixed.alpha_reference; shared.alpha_to_mask=fixed.alpha_to_mask; shared.alpha_to_mask_sample_count=targets.samples;
  if (modern.settings().enabled && !fusion_tone_lut) {
    fusion_tone_lut = [context->device newBufferWithBytes:kFusionToneLut.data()
        length:sizeof(kFusionToneLut) options:MTLResourceStorageModeShared];
    if (!fusion_tone_lut) { error = "Fusion tone LUT allocation failed"; return false; }
    fusion_tone_lut.label = @"FusionFix default tone LUT";
  }
  shared.modern_effects = BuildModernEffectConstants(modern.settings().enabled,
      fusion_tone_lut ? fusion_tone_lut.gpuAddress : 0, &environment);
  for (size_t i = 0; i < 4; ++i)
    shared.modern_effects.viewport[i] = std::bit_cast<float>(fixed.viewport_bits[i]) *
        (i % 2 == 0 ? float(targets.width) / targets.logical_width : float(targets.height) / targets.logical_height);
  shared.modern_effects.depth_range[0] = std::clamp(std::bit_cast<float>(fixed.viewport_bits[4]), 0.0f, 1.0f);
  shared.modern_effects.depth_range[1] = std::clamp(std::bit_cast<float>(fixed.viewport_bits[5]), 0.0f, 1.0f);
  shared.modern_effects.reserved = std::any_of(targets.colors.begin(), targets.colors.end(),
      [&](const auto& color) { return color && resources.IsWaterReflection(color->descriptor.handle); });
  if (cloud_draw && fusion_cloud_ready) {
    shared.modern_effects.cloud_mask_address = fusion_cloud_mask.gpuAddress;
    shared.modern_effects.cloud_mask_width = fusion_cloud_width;
    shared.modern_effects.cloud_mask_height = fusion_cloud_height;
  }
  shared.environmental_valid_fields=environment.valid_fields;
  shared.fog_parameters[0]=environment.fog_density; shared.fog_parameters[1]=environment.fog_height_falloff;
  shared.fog_parameters[2]=environment.fog_altitude_tweak; shared.fog_parameters[3]=environment.fog_power;
  std::copy(environment.camera_position.begin(),environment.camera_position.end(),shared.camera_position);
  std::copy(environment.view_inverse_matrix.begin(),environment.view_inverse_matrix.end(),shared.view_inverse_matrix);
  shared.projection_scale[0]=environment.projection_matrix[0]; shared.projection_scale[1]=environment.projection_matrix[5];
  constexpr uint64_t motion_fields = EnvironmentalFieldBit(EnvironmentalField::kTimeStepSeconds) |
      EnvironmentalFieldBit(EnvironmentalField::kDirectionalMotionBlurLength);
  shared.motion_blur_time_scale = 1.0f;
  if ((environment.valid_fields & motion_fields) == motion_fields &&
      std::isfinite(environment.time_step_seconds) && environment.time_step_seconds > 0 &&
      std::isfinite(environment.directional_motion_blur_length)) {
    const float reference = 1.0f / 30.0f;
    const float scale = reference / std::min(reference, environment.time_step_seconds);
    if (std::isfinite(scale) && scale >= 1.0f) shared.motion_blur_time_scale = scale;
  }
  shared.sun_shadow_kernel_scale = SunShadowKernelScale(sun_shadow_map_width);
  temporal::DrawParameters temporal_parameters{};
  temporal_parameters.input_extent={float(targets.width),float(targets.height)};
  if(targets.temporal_jitter)temporal_parameters.jitter_clip={2*temporal.metadata.jitter[0]/targets.width,-2*temporal.metadata.jitter[1]/targets.height};
  temporal_parameters.ui_mode=temporal_ui_mode;
  if(targets.temporal_reactive){
    // Reactivity is the draw's displayed contribution, not a binary footprint.
    const auto blend=DecodeNativeBlendControl(fixed.blend_controls[0]);
    const auto mode=temporal::ClassifyReactiveBlend(IsNativeBlendControlEnabled(fixed.blend_controls[0]),
        blend.source_color,blend.destination_color,blend.color_operation);
    temporal_parameters.reactive=uint32_t(mode);temporal_parameters.reactive_scale=temporal::ReactiveScale(mode);
  }
  std::shared_ptr<const temporal::GeometrySnapshot> previous_constants;
  if(targets.temporal_motion){
    std::array<uint8_t,4096> captured_vertex{};
    if(input.material.host_constants)std::memcpy(captured_vertex.data(),input.material.vertex_constants.data(),captured_vertex.size());
    else core::CopyGuestWordsToHost(captured_vertex.data(),input.material.vertex_constants.data(),captured_vertex.size());
    std::array<uint64_t,kVertexStreamCount+3> identities{};
    for(size_t i=0;i<vertices.size();++i)identities[i]=vertices[i]?resources.CapturedBufferGeneration(input.geometry.streams[i].handle):0;
    identities[kVertexStreamCount]=source_indexed&&index_buffer?resources.CapturedBufferGeneration(index_buffer):0;
    identities[kVertexStreamCount+1]=uint32_t(base_vertex);identities[kVertexStreamCount+2]=uint64_t(source_first)<<32|source_count;
    bool captured_bindings=!source_indexed||identities[kVertexStreamCount]!=0;
    for(size_t i=0;i<vertices.size();++i)if(vertices[i]&&!identities[i])captured_bindings=false;
    const uint64_t generation=up||!captured_bindings?0:XXH3_64bits(identities.data(),sizeof(identities));
    // Exact world-transform identity is a conservative static fallback: a
    // changed transform creates a new key, rather than borrowing another pose.
    const uint64_t owner=temporal.instance?temporal.instance:XXH3_64bits(captured_vertex.data(),64);
    temporal::GeometryKey key{owner,temporal.drawable,temporal.pose,pipeline->vertex.hash,
      vdecl->second.identity,generation,uint64_t(source_first)<<32|source_count};
    key.pixel_shader=pipeline->has_pixel?pipeline->pixel.hash:0;
    key.index_generation=identities[kVertexStreamCount];key.base_vertex=base_vertex;
    static_assert(temporal::GeometryKey{}.streams.size()==kVertexStreamCount);
    for(size_t i=0;i<vertices.size();++i)if(vertices[i])
      key.streams[i]={identities[i],streams[i].offset,pipeline->strides[i]};
    key.primitive=type;key.indexed=source_indexed;key.restart=restart;
    key.restart_index=restart?restart_value:0;
    auto history=temporal.geometry.Record(key,captured_vertex,Bytes(shared),temporal_parameters.jitter_clip);
    if(history.previous&&!pipeline->vertex.used_texture_mask&&!temporal.metadata.camera_cut){
      core::SharedConstants prior_shared{};
      if(history.previous->shared.size()!=sizeof(prior_shared)){
        error="temporal shared-constant history layout changed";return false;
      }
      std::memcpy(&prior_shared,history.previous->shared.data(),sizeof(prior_shared));
      // Retain the immutable history now; the selected consumer uploads it.
      previous_constants=history.previous;
      temporal_parameters.valid_history=1;temporal_parameters.previous_jitter_clip=history.previous->jitter_clip;
    }
    // Ambiguous identity has no object history; the finalize pass supplies a
    // marked camera-only estimate rather than discarding the pixel's history.
    if(history.ambiguous)temporal_parameters.valid_history=0;
    if(!temporal_parameters.valid_history&&temporal.metadata.sequence%60==0&&temporal.diagnostic_missing_motion++<12)
      REXLOG_INFO("gta4-temporal-missing-motion frame={} vs={:016X} ps={:016X} owner={:X} scoped={} drawable={:X} pose={:X} generation={:X} range={:X} reason={}",
        temporal.metadata.sequence,pipeline->vertex.hash,key.pixel_shader,owner,bool(temporal.instance),temporal.drawable,temporal.pose,generation,key.range,
        temporal.metadata.camera_cut?"camera-cut":history.ambiguous?"ambiguous-owner":
        pipeline->vertex.used_texture_mask?"vertex-texture-history":!generation?"uncaptured-geometry":
        !history.captured?"history-budget":!history.previous?"no-previous-key":"invalid-history");
  }
  // Effective banks are captured once, before any replay restores guest memory.
  // Uploading is exclusively a sealed-scene consumer operation.
  alignas(16) std::array<uint8_t,0x1000> captured_vertex;
  alignas(16) std::array<uint8_t,0xE00> captured_pixel{};
  const auto source_vertex=input.material.vertex_constants;
  const auto source_pixel=input.material.pixel_constants;
  if(!input.material.host_constants) {
    core::CopyGuestWordsToHost(captured_vertex.data(),source_vertex.data(),captured_vertex.size());
    if(pipeline->has_pixel)core::CopyGuestWordsToHost(captured_pixel.data(),source_pixel.data(),captured_pixel.size());
  }
  const std::span<const uint8_t> effective_vertex=input.material.host_constants?source_vertex:std::span<const uint8_t>(captured_vertex);
  const std::span<const uint8_t> effective_pixel=input.material.host_constants?source_pixel:std::span<const uint8_t>(captured_pixel);
  if(!pipeline->has_pixel)++skipped_pixel_constant_banks;
  std::array<float,6> viewport{};
  bool draw_encoded=false;
  auto encode_draw=[&]() -> bool {
  std::shared_ptr<ScenePacket> scene_packet;
  // The record owns a declarative pipeline request. Metal preparation starts
  // only after the scene consumer receives a sealed publication.
  const bool probe_fog=pipeline->has_pixel&&ClassifyModernShader(pipeline->pixel.hash)==ModernShaderFamily::kFog;
  if(probe_fog&&targets.colors[0])ProbeModernImage(targets.colors[0]->image,ModernProbeStage::kFogBefore,
      pipeline->pixel.hash,targets.colors[0]->descriptor.handle,targets.colors[0]->generation);
  if(composite_contract)ProbeModernImage(diagnostic_composite_input,ModernProbeStage::kCompositeInput,pipeline->pixel.hash);
  FireBeforeDraw(targets,fixed,*pipeline,input,type,count,base_vertex);
  if (fire_active) for (uint32_t stage=0; stage<sampled_images.size(); ++stage) {
    if (!sampled_images[stage]) continue;
    const auto handle=input.material.Bindings()[stage].handle;
    FireInspect(sampled_images[stage],fmt::format("input-stage{}",stage),handle,fire_draw);
    if (FireDetailed()) FireSnapshot(sampled_images[stage],fmt::format("detail-input{}",stage),handle);
  }
  const bool trace_sky=modern_diagnostics.Sky(pipeline->vertex.hash,
      pipeline->has_pixel?pipeline->pixel.hash:0,targets.samples,pipeline->variant,
      targets.colors[0]?targets.colors[0]->descriptor.handle:0);
  if (!scene_failure.empty()) { error=scene_failure; return false; }
  // Diagnostic readers are explicit consumers, not alternate primitive encoders.
  if ((fire_active || trace_sky) && !scene_renderer.Boundary(scene::Boundary::kReadback,error)) return false;
  std::shared_ptr<ModernSkyProbe::Capture> sky_capture;
  if(trace_sky) {
    const auto c=targets.colors[0];
    const auto context=fmt::format("trace-frame={} command={} submission={} phase={} vs={:016X} ps={:016X} "
        "variant={} target={:08X} generation={} extent={}x{} samples={}",modern_diagnostics.frame(),diagnostic_command,
        submitted,uint32_t(Phase()),pipeline->vertex.hash,pipeline->pixel.hash,pipeline->variant,
        c?c->descriptor.handle:0,c?c->generation:0,targets.width,targets.height,targets.samples);
    REXLOG_INFO("gta4-modern-exec: backend=metal event=sky-state {} primitive={} count={} cull={} "
        "color-mask={:04X} depth={}:{}:{} alpha={}:{}:{} sample-mask={:08X} "
        "viewport={},{},{},{},{},{} scissor={},{},{},{} reflection={} environment-seq={} valid={:016X}",context,
        type,count,fixed.cull_mode,fixed.color_write_mask,fixed.depth_enable,fixed.depth_write_enable,fixed.depth_function,
        fixed.alpha_test_enable,fixed.alpha_function,fixed.alpha_reference,fixed.sample_mask,
        std::bit_cast<float>(fixed.viewport_bits[0]),std::bit_cast<float>(fixed.viewport_bits[1]),
        std::bit_cast<float>(fixed.viewport_bits[2]),std::bit_cast<float>(fixed.viewport_bits[3]),
        std::bit_cast<float>(fixed.viewport_bits[4]),std::bit_cast<float>(fixed.viewport_bits[5]),
        fixed.scissor[0],fixed.scissor[1],fixed.scissor[2],fixed.scissor[3],shared.modern_effects.reserved,
        environment.source_sequence,environment.valid_fields);
    const auto depth=targets.depth;
    REXLOG_INFO("gta4-modern-exec: backend=metal event=sky-output-state command={} depth={:08X}@{} "
        "stencil={}:{}:{:02X}:{:02X} blend={}:{:08X} alpha-to-mask={:03X} clip={:08X} "
        "sky={},{},{},{} azimuth={},{},{},{} cloud-mask-bound={}",diagnostic_command,
        depth?depth->descriptor.handle:0,depth?depth->generation:0,fixed.stencil_enable,fixed.stencil_function,
        fixed.stencil_reference,fixed.stencil_mask,fixed.blend_enable,fixed.blend_controls[0],fixed.alpha_to_mask,fixed.clip_control,
        shared.modern_effects.sky_color_exposure[0],shared.modern_effects.sky_color_exposure[1],
        shared.modern_effects.sky_color_exposure[2],shared.modern_effects.sky_color_exposure[3],
        shared.modern_effects.azimuth_color_height[0],shared.modern_effects.azimuth_color_height[1],
        shared.modern_effects.azimuth_color_height[2],shared.modern_effects.azimuth_color_height[3],
        shared.modern_effects.cloud_mask_address!=0);
    const auto constants=[&](const char* bank,const auto& bytes,size_t first,size_t end){
      const auto* values=reinterpret_cast<const std::array<float,4>*>(bytes.data());
      for(size_t i=first;i<end;++i){const auto& v=values[i];
        REXLOG_INFO("gta4-modern-exec: backend=metal event=sky-constant command={} bank={} register={} "
            "value={},{},{},{} finite={}",diagnostic_command,bank,i,v[0],v[1],v[2],v[3],
            std::all_of(v.begin(),v.end(),[](float x){return std::isfinite(x);}));
      }
    };
    constants("vertex",captured_vertex,0,12); constants("vertex",captured_vertex,64,76);
    constants("pixel",captured_pixel,64,91);
    for(uint32_t stage=0;stage<sampled_images.size();++stage)if(used&(1u<<stage)){
      const auto image=sampled_images[stage];
      REXLOG_INFO("gta4-modern-exec: backend=metal event=sky-texture command={} stage={} handle={:08X} "
          "bound={} extent={}x{} format={}",diagnostic_command,stage,input.material.Bindings()[stage].handle,
          bool(image),image.width,image.height,uint32_t(image.pixelFormat));
    }
    if(ModernShaderGpuProbeEnabled() && c){
      EndRender(); std::string probe_error;
      sky_capture=sky_probe.Start(this->context->device,commands,c->image,context,probe_error);
      if(!sky_capture) REXLOG_ERROR("gta4-modern-exec: backend=metal event=sky-probe-unavailable {} reason={}",context,probe_error);
    }
  }
  diagnostic_point="draw.encode";
  const auto cull=DecodeNativeCullRasterState(fixed.cull_mode);
  if(!cull.valid() || !fixed.depth_bias_representable) {error="Unsupported raster or depth bias state"; return false;}
  // Sun shadow casters are pancaked: geometry nearer the sun than the shadow
  // camera's near plane (tall buildings when the view frustum is short, e.g.
  // looking down) is flattened onto it instead of clipped, so the whole
  // caster still shadows. Fixes shadows that render only partly.
  const bool sun_shadow_caster=depth_virtual && depth_virtual->constructor_caller==kSunShadowMapConstructor;
  const bool depth_clamp=sun_shadow_caster || ShouldEnableNativeDepthClampForDraw(fixed.depth_clamp_enable,Phase()==RenderPhase::kLightSetup,
      {fixed.depth_enable,fixed.depth_write_enable,fixed.stencil_enable,fixed.two_sided_stencil,fixed.cull_mode,
       bool(targets.color_mask & requested_colors),fixed.stencil_depth_fail,fixed.stencil_pass,fixed.stencil_write_mask,
       fixed.ccw_stencil_depth_fail,fixed.ccw_stencil_pass,fixed.back_stencil_write_mask});
  const float scale_x=float(targets.width)/targets.logical_width,scale_y=float(targets.height)/targets.logical_height;
  for(size_t i=0;i<viewport.size();++i) {viewport[i]=std::bit_cast<float>(fixed.viewport_bits[i]); if(!std::isfinite(viewport[i])) {error="Nonfinite viewport"; return false;}}
  if(viewport[2]<=0 || viewport[3]<=0) return true;
  const uint32_t left=uint32_t(std::floor(std::clamp(fixed.scissor[0],0,int(targets.logical_width))*scale_x));
  const uint32_t top=uint32_t(std::floor(std::clamp(fixed.scissor[1],0,int(targets.logical_height))*scale_y));
  const uint32_t right=std::min(targets.width,uint32_t(std::ceil(std::clamp(fixed.scissor[2],0,int(targets.logical_width))*scale_x)));
  const uint32_t bottom=std::min(targets.height,uint32_t(std::ceil(std::clamp(fixed.scissor[3],0,int(targets.logical_height))*scale_y)));
  if(right<=left || bottom<=top) return true;
  {
    SceneDraw capture;
    capture.pipeline_request = pipeline->request; capture.depth_request = depth_state;
    capture.context = scene_context; capture.origin = execution_origin; capture.device = guest_device;
    capture.profile=profile_enabled; capture.cache_state=cache_encoder_state;
    capture.profile_key={pipeline->vertex.hash,pipeline->has_pixel?pipeline->pixel.hash:0,
        pipeline->variant,uint32_t(Phase()),targets.samples};
    capture.visibility=sky_capture?sky_capture->visibility:nil;
    if (fire_active) capture.debug_label=fmt::format("Rail capture {} draw {} event {} material {:08X}",
        fire_capture,fire_draw,fire_context.event,fire_context.material);
    capture.pass_kind=scene_context.model?scene::PassKind::kGeometry:scene::PassKind::kProcedural;
    if (input.dispatch.kind == scene::PassSource::kLoading || input.dispatch.kind == scene::PassSource::kSolidHud ||
        input.dispatch.kind == scene::PassSource::kTexturedHud)
      capture.pass_kind=scene::PassKind::kUi;
    else if (input.dispatch.kind == scene::PassSource::kPostProcess || composite_draw || composite_contract || stock_composite_filter || Phase()==RenderPhase::kCompositePostFx)
      capture.pass_kind=scene::PassKind::kPostProcess;
    else if (Phase()==RenderPhase::kLightSetup || Phase()==RenderPhase::kLightDraw || Phase()==RenderPhase::kLightsToScreen)
      capture.pass_kind=scene::PassKind::kLighting;
    else if (targets.temporal_ui || Phase()==RenderPhase::kRadarMap) capture.pass_kind=scene::PassKind::kUi;
    else if(execution_origin.attributed()) switch(execution_origin.retail_phase) {
      case 1: capture.pass_kind=scene::PassKind::kLighting; break;
      case 21: capture.pass_kind=scene::PassKind::kShadow; break;
      case 17: case 19: case 20: case 36: capture.pass_kind=scene::PassKind::kReflection; break;
      case 16: capture.pass_kind=scene::PassKind::kWater; break;
      case 2: case 13: case 24: capture.pass_kind=scene::PassKind::kUi; break;
      default: break;
    }
    capture.occurrence = ++scene_occurrence; capture.declaration = &vdecl->second;
    capture.commands = commands; capture.submission_serial = submitted + 1;
    capture.vertex_shader = pipeline->vertex.hash;
    capture.pixel_shader = pipeline->has_pixel ? pipeline->pixel.hash : 0;
    capture.shader_variant = pipeline->variant; capture.temporal_variant = pipeline->temporal_variant;
    capture.guest_primitive = type;
    switch (primitive) {
      case MTLPrimitiveTypePoint: capture.topology = scene::Topology::kPoint; break;
      case MTLPrimitiveTypeLine: capture.topology = scene::Topology::kLine; break;
      case MTLPrimitiveTypeLineStrip: capture.topology = scene::Topology::kLineStrip; break;
      case MTLPrimitiveTypeTriangle: capture.topology = scene::Topology::kTriangle; break;
      case MTLPrimitiveTypeTriangleStrip: capture.topology = scene::Topology::kTriangleStrip; break;
    }
    capture.first = first; capture.count = count;
    capture.base_vertex = base_vertex; capture.indexed = indexed; capture.index32 = index32;
    capture.vertices = vertices; capture.offsets = offsets; capture.strides = pipeline->strides;
    if (up) capture.strides[0] = up_stride;
    capture.owned_vertex_bytes = scene_up_bytes;
    capture.owned_index_bytes = {reinterpret_cast<const uint8_t*>(converted_indices.data()),
        converted_indices.size()*sizeof(uint32_t)};
    for (size_t i = 0; i < vertices.size(); ++i) if (vertices[i] && !up) {
      capture.vertex_handles[i] = input.geometry.streams[i].handle;
      capture.vertex_generations[i] = resources.CapturedBufferGeneration(capture.vertex_handles[i]);
    }
    capture.indices = indices; capture.index_offset = index_offset; capture.index_handle = index_buffer;
    capture.index_generation = source_indexed ? resources.CapturedBufferGeneration(index_buffer) : 0;

    capture.textures = scene_textures; capture.fallbacks = fallback_textures; capture.fallback_sampler = fallback_sampler;
    capture.colors = targets.colors; capture.depth = targets.depth; capture.fixed = fixed;
    if (targets.temporal_motion || targets.temporal_reactive) {
      capture.auxiliary_colors[0] = temporal.inputs.motion;
      capture.auxiliary_colors[1] = temporal.inputs.reactive;
    }
    if (targets.temporal_motion) capture.auxiliary_colors[2] = temporal.inputs.previous_depth;
    if (targets.temporal_ui) { capture.auxiliary_colors[2] = temporal.ui_add; capture.auxiliary_colors[3] = temporal.ui_transmit; }
    capture.temporal_motion = targets.temporal_motion; capture.temporal_reactive = targets.temporal_reactive;
    capture.temporal_ui = targets.temporal_ui; capture.temporal_jitter = targets.temporal_jitter;
    capture.default_vertex = default_vertex; capture.heaps = heaps;
    capture.viewport = {viewport[0]*scale_x, viewport[1]*scale_y, viewport[2]*scale_x, viewport[3]*scale_y,
        std::clamp(double(viewport[4]),0.0,1.0), std::clamp(double(viewport[5]),0.0,1.0)};
    capture.scissor_bounds = {left, top, right, bottom}; capture.depth_clamp = depth_clamp;
    capture.depth_bias = {fixed.depth_bias_enable ? std::bit_cast<float>(fixed.depth_bias_bits) : 0,
        fixed.depth_bias_enable ? std::bit_cast<float>(fixed.slope_scaled_depth_bias_bits)*std::max(scale_x,scale_y) : 0, 0};
    capture.vertex_constants=effective_vertex;
    if(pipeline->has_pixel) capture.pixel_constants=effective_pixel;
    capture.shared_constants=Bytes(shared);
    if (pipeline->temporal_variant) {
      capture.previous_vertex=previous_constants
          ?std::span<const uint8_t>(previous_constants->vertex):capture.vertex_constants;
      capture.previous_shared=previous_constants
          ?std::span<const uint8_t>(previous_constants->shared):capture.shared_constants;
      capture.temporal_parameters=Bytes(temporal_parameters);
    }
    capture.color_mask = requested_colors; capture.width = targets.width; capture.height = targets.height;
    capture.logical_width = targets.logical_width; capture.logical_height = targets.logical_height;
    capture.samples = targets.samples;
    capture.primary_gbuffer = registered_primary && execution_camera_matches && temporal.main_view;
    capture.opaque = !scene_blending && !fixed.alpha_test_enable && !fixed.alpha_to_mask_enable &&
        !fixed.stencil_enable && fixed.depth_enable && fixed.depth_write_enable &&
        !pipeline->pixel.writes_depth && !pipeline->pixel.coverage_output;
    capture.tone_lut = shared.modern_effects.tone_lut_address ? fusion_tone_lut : nil;
    if (shared.modern_effects.cloud_mask_address) {
      capture.external_shader_address = !fusion_cloud_mask ||
          fusion_cloud_mask.gpuAddress != shared.modern_effects.cloud_mask_address;
      capture.storage_buffers[0]={fusion_cloud_mask,fusion_cloud_serial,true};
    }
    std::array<id<MTLTexture>,4> auxiliary=capture.auxiliary_colors;
    const uint32_t draw_depth = (fixed.depth_enable && fixed.depth_write_enable ? kContentDepth : 0) |
        (fixed.stencil_enable && (fixed.stencil_write_mask || fixed.back_stencil_write_mask) ? kContentStencil : 0);
    uint32_t written_colors=0,written_depth=0,auxiliary_mask=0;
    std::optional<uint64_t> publication_serial;
    // Lean path (scene_lean.mm): a draw that needs no owned snapshot is
    // recorded directly. Ineligible draws and any refusal continue unchanged
    // through the owned scene path below. Forward-fog shaders (284 hashes,
    // incl. every reflection-pass world draw) only need the owned path while a
    // modern GPU probe frame samples their output (ProbeModernImage is a no-op
    // otherwise), so they are gated on an active probe, not on the family.
    const bool probing_fog = probe_fog && gta4_native::ModernShaderGpuProbeEnabled() &&
        modern_diagnostics.ProbeFrame();
    if (!probing_fog && !composite_contract && !fire_active && !sky_capture) {
      const auto lean = RecordLeanDraw(input, capture, requested_colors, draw_depth, targets, error);
      if (lean == LeanResult::kFailed) return false;
      if (lean == LeanResult::kRecorded) {
        frame_geometry += capture.pass_kind == scene::PassKind::kGeometry;
        draw_encoded = true;
        return true;
      }
    } else {
      // Owned-path reasons, reported with the gta4-level1-lean statistics.
      auto& gate = GlobalLeanStatistics();
      gate.gated[0].fetch_add(probing_fog, std::memory_order_relaxed);
      gate.gated[1].fetch_add(bool(composite_contract), std::memory_order_relaxed);
      gate.gated[2].fetch_add(fire_active, std::memory_order_relaxed);
      gate.gated[3].fetch_add(bool(sky_capture), std::memory_order_relaxed);
    }
    // At most one CPU-prefix drain and one completion-driven reclaim. A quota
    // too small for one draw still fails without retrying unchanged work forever.
    for (unsigned attempt=0;attempt<3;++attempt) {
      capture.commands=commands; capture.submission_serial=submitted+1;
      scene_packet=scene_capture.Capture(context->device,capture,SceneCaptureMode::kOrderedSubmission);
      auto admission=SceneAdmission::kRejected;
      if (scene_packet) {
        written_colors=requested_colors; written_depth=draw_depth; auxiliary_mask=0;
        for(size_t i=0;i<targets.colors.size();++i)
          if(targets.colors[i] && scene_packet->pass_actions.colors[i]==MTLLoadActionClear)
            written_colors |= uint32_t{1}<<i;
        if(targets.depth) {
          if(scene_packet->pass_actions.depth==MTLLoadActionClear) written_depth |= kContentDepth;
          if(scene_packet->pass_actions.stencil==MTLLoadActionClear) written_depth |= kContentStencil;
        }
        for(size_t i=0;i<auxiliary.size();++i) if(auxiliary[i]) {
          auto* version=SceneAuxiliary(auxiliary[i]);
          if(!version) {error="Scene auxiliary version capacity exceeded";return false;}
          scene_packet->auxiliary_colors[i].before_serial=version->serial;
          auxiliary_mask |= uint32_t{1}<<i;
        }
        publication_serial=scene::PlanOutputVersions(*scene_packet,content_serial,written_colors,
            bool(targets.depth&&written_depth),auxiliary_mask);
        if(!publication_serial) {error="Scene output versions cannot be published";return false;}
        admission=scene_renderer.Queue(*scene_packet,commands,frame->uploads,error);
      } else {
        const auto reason=scene_capture.last_failure();
        error=fmt::format("Scene capture failed: {}",scene::RejectionName(reason));
        if(reason==scene::Rejection::kBudget || reason==scene::Rejection::kAllocation)
          admission=SceneAdmission::kCapacity;
      }
      if(admission==SceneAdmission::kAccepted) break;
      if(admission!=SceneAdmission::kCapacity || attempt==2) return false;
      // Retry only the still-unowned occurrence. Already admitted records keep
      // their completion owners and can never be replayed by this recovery.
      scene_packet.reset();
      scene_capture.RetireObservations();
      if (!attempt) {
        // First reclaim CPU descriptions without waiting for the GPU.
        if (!ConsumeScene(ScenePublicationPoint::kPressure,0,error)) return false;
        if (!scene_renderer.CollectCompleted(error)) return false;
      } else {
        // Physical-owner metadata can fill before the receipt count does.
        // CPU draining cannot free those live completion leases. Submit their
        // real work and reclaim completed owners once, then recapture against
        // the new command buffer. No larger quota or discarded draw is needed.
        if (!scene_renderer.statistics().graph.retained) return false;
        ++scene_pressure_waits;
        if (!Flush(true,error) || !Begin(error)) return false;
      }
    }
    if(!scene_packet || !publication_serial) {error="Scene admission did not transfer ownership";return false;}
    frame_geometry += capture.pass_kind == scene::PassKind::kGeometry;
    scene_packet->native_owned=true;
    for(size_t i=0;i<targets.colors.size();++i) if(const auto& color=targets.colors[i]) {
      if(written_colors&(uint32_t{1}<<i)) color->content_mask|=kContentColor;
      color->content_serial=scene_packet->colors[i].after_serial;
      color->initialized=true; ConsumePendingClear(color);
    }
    if(targets.depth) {
      targets.depth->content_mask|=written_depth;
      targets.depth->content_serial=scene_packet->depth.after_serial;
      targets.depth->initialized=true; ConsumePendingClear(targets.depth);
    }
    for(size_t i=0;i<auxiliary.size();++i) if(auxiliary[i])
      SceneAuxiliary(auxiliary[i])->serial=scene_packet->auxiliary_colors[i].after_serial;
    if(capture.storage_buffers[0].buffer) fusion_cloud_serial=scene_packet->storage_buffers[0].after_serial;
    content_serial=*publication_serial; active_targets=targets;
    draw_encoded=true;
    scene_capture.Publish(std::move(scene_packet));
  }
  if(fire_active || sky_capture) {
    if(!scene_renderer.Boundary(scene::Boundary::kReadback,error)) return false;
  }
  if(sky_capture){
    sky_capture->queried=true;
    std::string probe_error;
    if(!sky_probe.Finish(commands,targets.colors[0]->image,sky_capture,probe_error))
      REXLOG_ERROR("gta4-modern-exec: backend=metal event=sky-probe-unavailable {} reason={}",sky_capture->context,probe_error);
  }
  if(targets.colors[0]&&(probe_fog||composite_contract))ProbeModernImage(targets.colors[0]->image,
      probe_fog?ModernProbeStage::kFogAfter:ModernProbeStage::kCompositeAfter,
      pipeline->pixel.hash,targets.colors[0]->descriptor.handle,targets.colors[0]->generation);
  return true;
  };
  if(stock_composite_filter){
    // F6's discrete GBuffer selector and five HDR taps share the original
    // input grid. Run that exact linear filter before any de-jitter/upscale;
    // only its unchanged tone/color tail may consume reconstructed HDR.
    EndRender();
    const auto stage=composite_contract->scene_stage;
    const auto scene=sampled_images[stage];
    if(!scene||scene.textureType!=MTLTextureType2D||scene.sampleCount!=1||
        scene.width!=temporal.config.input_width||scene.height!=temporal.config.input_height){
      error="stock temporal composite has no current HDR scene at its declared stage";return false;
    }
    auto filtered=temporal.FilterComposite(error);if(!filtered)return false;
    const auto original_targets=targets;auto* original_pipeline=pipeline;
    const auto original_shared=shared;
    const auto original_depth_state=depth_state;
    const auto original_fixed=fixed;
    const auto restore=[&]{
      targets=original_targets;pipeline=original_pipeline;shared=original_shared;
      depth_state=original_depth_state;fixed=original_fixed;
    };
    targets={};targets.colors[0]=filtered;targets.color_mask=1;targets.samples=1;
    targets.width=temporal.config.input_width;targets.height=temporal.config.input_height;
    targets.logical_width=original_targets.logical_width;targets.logical_height=original_targets.logical_height;
    fixed=temporal::LinearCompositeState(original_fixed);
    pipeline=DrawPipeline(targets,fixed,vdecl->second,up,up_stride,error);
    depth_state=DescribeDepthState(fixed,false,error);
    if(!pipeline||!depth_state){restore();return false;}
    shared.split_postfx_applied=1.0f;
    shared.color_output={};  // Scratch HDR has identity scale and no guest clamp.
    shared.alpha_to_mask=0;
    shared.fragment_coordinate_scale_x=float(targets.logical_width)/targets.width;
    shared.fragment_coordinate_scale_y=float(targets.logical_height)/targets.height;
    if(!encode_draw()){EndRender();restore();return false;}
    EndRender();
    const bool filter_encoded=draw_encoded;
    restore();draw_encoded=false;
    // A successful encoder setup may still emit no draw for an empty viewport
    // or scissor. It must not resolve cleared scratch or start the HUD domain.
    if(!filter_encoded)return true;
    const auto exposure=temporal::ExposureForShader(pixel->second.hash);
    if(!exposure||!temporal.SetExposure(commands,sampled_images[exposure->adaptation_stage],
        std::bit_cast<float>(input.material.ConstantWord(exposure->exposure_guest_offset)),
        std::bit_cast<float>(input.material.ConstantWord(exposure->tone_guest_offset)),error))return false;
    temporal.composite_shader=pixel->second.hash;temporal.composite_scene_stage=stage;
    ProbeModernImage(filtered->image,ModernProbeStage::kTemporalInput,pixel->second.hash);
    auto reconstructed=temporal.Resolve(commands,filtered->image,error);
    if(!reconstructed)return false;
    ProbeModernImage(reconstructed,ModernProbeStage::kTemporalOutput,pixel->second.hash);
    diagnostic_composite_input=reconstructed;
    use_produced_image(stage,reconstructed);
    shared.split_postfx_applied=2.0f;

    ++temporal.filtered_composites;
    if(temporal.filtered_composites<=4||temporal.metadata.sequence%60==0)
      REXLOG_INFO("gta4-metal-temporal-composite frame={} shader={:016X} scene-stage={} filter=stock-f6 input={}x{} filtered={}x{} output={}x{} resolved={} spatial-fallback={} jittered={}",
        temporal.metadata.sequence,temporal.composite_shader,stage,scene.width,scene.height,filtered->image.width,filtered->image.height,
        reconstructed.width,reconstructed.height,temporal.resolved,temporal.spatial_fallback,temporal.jittered_draws);
  }
  if(!encode_draw())return false;
  if(!draw_encoded)return true;
  temporal::CommitPrimaryJitter(draw_encoded,scene_policy.primary,execution_camera_matches,
      temporal.metadata.jitter_applied,temporal.jitter_decided,temporal.jitter_eligible);
  // Once the scene has been resolved, its frame metadata is final: a later
  // HUD/postfx draw must not undo the resolved zero-jitter description.
  if(temporal.jitter_decided&&!temporal.jitter_eligible&&!temporal.HasSceneOutput())
    temporal.metadata.jitter_applied=false;
  if(draw_encoded&&targets.temporal_jitter)++temporal.jittered_draws;
  if(draw_encoded&&targets.temporal_motion){++temporal.world_draws;if(temporal_parameters.valid_history)++temporal.history_draws;temporal.depth_source=targets.depth;temporal.depth_captured=false;}
  if(draw_encoded&&temporal.active&&!temporal.HasSceneOutput()&&fixed.depth_enable&&fixed.depth_write_enable&&
      targets.depth&&targets.depth==temporal.depth_source)temporal.depth_captured=false;
  // AA's reactive color mask is not geometric invalidity. Translucent and
  // unblended no-depth-write world layers keep the vectors of the surface
  // below them. A motion-writing draw without object history (or with a
  // nonstandard depth viewport) writes previous_depth=-1 for its visible
  // pixels, which the finalize pass completes per pixel; it never vetoes the
  // frame. Only scene writes whose motion nothing describes do.
  // A scene-geometry draw that does not write depth cannot change which
  // surface a pixel's motion describes: it keeps the vectors beneath it, and
  // over clear depth those are the exact environment reprojection. This
  // covers the sky/environment pass, which the title renders through the
  // same camera in a Y-up basis with a near-infinite far plane, so it never
  // matches the adopted Z-up execution camera.
  const bool writes_depth=fixed.depth_enable&&fixed.depth_write_enable;
  const bool preserves_scene_motion=!writes_depth&&
      (targets.temporal_reactive||temporal.execution_scene_geometry);
  if(draw_encoded&&scene_policy.motion_relevant&&(requested_colors||(fixed.depth_enable&&fixed.depth_write_enable))&&
      !targets.temporal_motion&&!preserves_scene_motion){
    temporal.motion_coverage_complete=false;
    if(temporal.motion_veto_reason.empty()){
      // Camera evidence for why a scene-sized draw is not world geometry.
      const auto& a=temporal.actual_projection;const auto& e=temporal.execution_projection;
      const auto& ai=temporal.actual_inverse;const auto& ei=temporal.execution_inverse;
      temporal.motion_veto_reason=fmt::format(
          "{} vs={:016X} ps={:016X} stage={} role={} camera-valid={} camera-match={} adopted={} "
          "attributed={} scene-geometry={} screen={} depth-write={} "
          "p(actual)={:.5g},{:.5g},{:.5g},{:.5g} p(draw)={:.5g},{:.5g},{:.5g},{:.5g} "
          "eye(actual)={:.4g},{:.4g},{:.4g} eye(draw)={:.4g},{:.4g},{:.4g}",
          targets.temporal_reactive?"translucent scene draw replaced depth without motion":
                                    "unclassified scene draw has no motion contract",
          pipeline->vertex.hash,pipeline->has_pixel?pipeline->pixel.hash:0,
          uint32_t(lighting.stage),uint32_t(lighting.role),temporal.execution_camera_valid,
          execution_camera_matches,temporal.adopted_camera,temporal.execution_attributed,
          temporal.execution_scene_geometry,temporal.execution_screen_space,
          bool(fixed.depth_enable&&fixed.depth_write_enable),
          a[0],a[5],a[10],a[14],e[0],e[5],e[10],e[14],ai[12],ai[13],ai[14],ei[12],ei[13],ei[14]);
    }
  }
  if(draw_encoded&&temporal.active&&final_composite_execution&&temporal_extent&&(requested_colors&1u)&&targets.colors[0])
    temporal.executed_composite_source=targets.colors[0];
  if(draw_encoded&&targets.temporal_reactive)++temporal.reactive_draws;
  if(draw_encoded&&targets.temporal_ui)++temporal.ui_draws;
  if(draw_encoded&&composite_draw&&temporal.HasSceneOutput()&&targets.colors[0]){
    temporal.composite_source=targets.colors[0];
    const auto original_targets=targets;auto* original_pipeline=pipeline;
    const auto original_depth_state=depth_state;
    const auto original_shared=shared;
    if(temporal.config.output_width!=targets.width||temporal.config.output_height!=targets.height){
      EndRender();auto high=temporal.HighComposite(targets.colors[0]->image.pixelFormat,error);if(!high)return false;
      targets={};targets.colors[0]=high;targets.color_mask=1;targets.samples=1;targets.width=temporal.config.output_width;targets.height=temporal.config.output_height;
      targets.logical_width=original_targets.logical_width;targets.logical_height=original_targets.logical_height;
      pipeline=DrawPipeline(targets,fixed,vdecl->second,up,up_stride,error);if(!pipeline)return false;
      depth_state=DescribeDepthState(fixed,false,error);if(!depth_state)return false;
      shared.fragment_coordinate_scale_x=float(targets.logical_width)/targets.width;shared.fragment_coordinate_scale_y=float(targets.logical_height)/targets.height;
      if(!encode_draw())return false;
      EndRender();if(!temporal.AfterComposite(commands,high->image,error))return false;
      targets=original_targets;pipeline=original_pipeline;depth_state=original_depth_state;
      shared=original_shared;
    }else{
      auto image=targets.colors[0]->image;EndRender();if(!temporal.AfterComposite(commands,image,error))return false;
    }
    // Begin the HUD domain at actual final-composite execution. A scheduler
    // phase marker may arrive before its deferred draw list is consumed.
    if(!temporal.StartUi(commands,error))return false;
  }

  if (modern_diagnostics.enabled()) {
    modern_diagnostics.Draw({pipeline->vertex.hash, pipeline->has_pixel ? pipeline->pixel.hash : 0,
        uint32_t(Phase()), targets.samples, targets.width, targets.height,
        bool(pipeline->variant & 1u), bool(pipeline->variant & 2u),
        shared.modern_effects.tone_lut_address != 0, shared.split_postfx_applied != 0, &environment});
    if (cloud_draw) modern_diagnostics.Cloud(pipeline->pixel.hash, fusion_cloud_ready, targets.width, targets.height);
  }
  if (rex::diagnostics::IsEnabled(rex::diagnostics::Category::kNativeTrace)) {
    auto& observed = target_observations[size_t(Phase())];
    ++observed.draws;
    const uint64_t area = uint64_t(targets.width) * targets.height;
    const uint64_t observed_area = uint64_t(observed.width) * observed.height;
    // Do not let a later radar/HUD draw replace an equally sized scene snapshot.
    if (area > observed_area || (area == observed_area && targets.depth && !observed.depth)) {
      observed.width = targets.width; observed.height = targets.height;
      observed.logical_width = targets.logical_width; observed.logical_height = targets.logical_height;
      observed.samples = targets.samples; observed.viewport = viewport;
      observed.color = 0;
      for (const auto& target : targets.colors) if (target) { observed.color = target->descriptor.handle; break; }
      observed.depth = targets.depth ? targets.depth->descriptor.handle : 0;
      observed.depth_width = targets.depth ? uint32_t(targets.depth->image.width) : 0;
      observed.depth_height = targets.depth ? uint32_t(targets.depth->image.height) : 0;
    }
  }
  FireAfterDraw(targets);
  ++draws; ++frame_draws; return true;
}
}  // namespace rex::graphics::gta4_metal
