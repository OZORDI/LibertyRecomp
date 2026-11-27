#include "hot_cvars.h"
#include "scene_native_pass.h"
#include <rex/cvar.h>

#include <rex/graphics/gta4_native/postfx_resolve.h>
#include "renderer_state.h"
#include "../gta4_native/native_msaa_policy.h"
#include "pass_contracts.h"
#include <rex/graphics/gta4_native/surface_view.h>

#include <algorithm>
#include <bit>
#include <fmt/format.h>

namespace rex::graphics::gta4_metal {
namespace {
id<MTLTexture> StencilView(id<MTLTexture> image) {
  return [image newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
}
}

bool Renderer::State::ResolveClears(const gta4_native::ResolveCommand& resolve, std::string& error) {
  using namespace gta4_native;
  if (!(resolve.flags & 0x300u)) return true;
  if (resolve.parameters_valid) { error = "Resolve clear packing override is unsupported"; return false; }
  std::array<float, 4> color{};
  for (size_t i = 0; i < color.size(); ++i) color[i] = std::bit_cast<float>(resolve.clear_color_bits[i]);
  scene::ViewInput view;
  if(operation_view)view=*operation_view;
  else {
    const auto guest=memory.Read(resolve.device,kGuestDeviceSize);
    if(!guest.empty()) {
      for(size_t i=0;i<view.colors.size();++i)view.colors[i]=memory.Surface(GuestWord(guest,12432+i*sizeof(uint32_t)));
      view.depth=memory.Surface(GuestWord(guest,12448));
    }
  }
  const auto clear = [&](SurfaceDescriptor descriptor, bool depth) {
    auto surface = resources.FindSurface(descriptor.handle);
    if (!surface) surface = resources.Surface(descriptor, depth, error);
    if (!surface) return false;
    const ResolveRectangle rectangle = resolve.source_rectangle_valid ? resolve.source_rectangle :
        ResolveRectangle{0, 0, int32_t(descriptor.width), int32_t(descriptor.height)};
    return ClearSurface(surface, depth ? kContentDepth | kContentStencil : kContentColor, rectangle,
        color, float(std::bit_cast<double>(resolve.clear_depth_bits)), resolve.clear_stencil, error);
  };
  if (resolve.flags & 0x100u) {
    const uint32_t index = resolve.flags & 7u;
    const auto descriptor = index < view.colors.size() && view.colors[index].handle
        ? view.colors[index] : resolve.source;
    if (!clear(descriptor, false)) return false;
  }
  if (resolve.flags & 0x200u) {
    if (!view.depth.handle) { error = "Resolve depth clear lacks its captured output"; return false; }
    if (!clear(view.depth, true)) return false;
  }
  return true;
}

bool Renderer::State::Resolve(const gta4_native::ResolveCommand& request, std::string& error) {
  using namespace gta4_native;
  diagnostic_point="resolve.validate";
  auto resolve = request;
  resolve.flags = NormalizeResolveSampleFlags(resolve.flags, resolve.source.sample_type);
  const bool depth = (resolve.flags & 7u) == 4;
  if ((resolve.flags & 7u) > 4 || !resolve.source.handle || !resolve.destination_texture) {
    error = "Invalid resolve resource or source attachment"; return false;
  }
  if (!Begin(error)) return false;
  diagnostic_point="resolve.source";
  const bool postfx_source=resolve.content_mapping==ResolveContentMapping::kPostFxDownsample2x2;
  if (resolve.content_mapping!=ResolveContentMapping::kBoundSurface && !postfx_source) {
    error="Unknown explicit resolve content mapping";return false;
  }
  std::shared_ptr<SurfaceResource> source;
  if (postfx_source) {
    if (depth || !IsPostFxDownsampleView(resolve.content_source,resolve.source)) {
      error="Invalid scene postfx reduction relationship";return false;
    }
    source=resources.FindSurface(resolve.content_source.handle);
    if (!source || source->depth || source->descriptor.width!=resolve.content_source.width ||
        source->descriptor.height!=resolve.content_source.height ||
        source->descriptor.format!=resolve.content_source.format ||
        source->descriptor.sample_type!=resolve.content_source.sample_type ||
        source->image.sampleCount!=1 || !source->initialized ||
        !(source->content_mask&kContentColor) || source->content_serial<=frame_first_content_serial) {
      error="Explicit postfx input has no matching current-frame producer";return false;
    }
  } else {
    if (resolve.content_source.handle) {error="Resolve content source has no mapping";return false;}
    source=resources.FindSurface(resolve.source.handle);
    if (!source) source=resources.Surface(resolve.source,depth,error);
    if (!depth) {
      if (auto owner=resources.FindColorResolveSource(resolve.source)) source=std::move(owner);
    }
  }
  // A pending clear already has its logical write version. Select the latest
  // producer first, then materialize only the image this resolve will read.
  if (!source || !MaterializePendingClears(error, source.get())) return false;
  diagnostic_point="resolve.destination";
  auto destination = resources.ResolveTarget(resolve, error);
  if (!destination) return false;
  diagnostic_point="resolve.content-and-copy";
  if (source->depth != depth ||
      (destination->image.pixelFormat == MTLPixelFormatDepth32Float_Stencil8) != depth) {
    error = "Resolve color/depth aspect mismatch"; return false;
  }
  const uint32_t level = resolve.destination_level, slice = resolve.destination_slice_or_face;
  auto target = destination->image;
  const bool volume = target.textureType == MTLTextureType3D;
  if (level >= target.mipmapLevelCount || level >= 32) {
    error = "Resolve destination mip is out of range"; return false;
  }
  const uint32_t slice_count = volume ? std::max(1u, uint32_t(target.depth) >> level) :
      target.textureType == MTLTextureTypeCube ? 6u : uint32_t(target.arrayLength);
  if (level >= target.mipmapLevelCount || level >= 32 || slice >= slice_count) {
    error = "Resolve destination subresource is out of range"; return false;
  }
  const uint64_t subresource = (uint64_t(level) << 32) | slice;
  const uint32_t required = depth ? kContentDepth | kContentStencil : kContentColor;
  if ((source->content_mask & required) != required) {
    const bool reflection = resources.IsReflection(resolve.source.handle) ||
        resources.IsReflection(resolve.destination_texture);
    // Reflection textures may retain an initialized fallback before their first
    // capture. Initialization is not a successful scene resolve or content owner.
    if (reflection && !resources.InitializeTextureStorage(destination, commands,
        [&] { EndRender(); }, error)) return false;
    const bool preserved = reflection && destination->storage_initialized;
    const uint32_t produced = source->content_mask;
    const bool initialized = source->initialized;
    if (!ResolveClears(resolve, error)) return false;
    if (preserved) return true;
    error = fmt::format(
        "Resolve source has no produced content: source={:08X} generation={} "
        "wanted={} produced={} initialized={} flags={:08X} destination={:08X} "
        "guest={}x{}:{} host={}x{}:{} phase={} caller={:08X}",
        resolve.source.handle, source->generation, required, produced, initialized, resolve.flags,
        resolve.destination_texture, resolve.source.width, resolve.source.height, resolve.source.sample_type,
        source->image.width, source->image.height, source->image.sampleCount, uint32_t(Phase()), resolve.trace_caller);
    error += fmt::format(" bound={:08X}/{:08X}/{:08X}/{:08X} related={}",
        color_bindings[0].handle, color_bindings[1].handle, color_bindings[2].handle,
        color_bindings[3].handle, resources.DescribeSurfaceForDiagnostics(resolve.source));
    return false;
  }
  const uint32_t logical_w = std::max(1u, (destination->info.width + 1) >> level);
  const uint32_t logical_h = std::max(1u, (destination->info.height + 1) >> level);
  const uint32_t target_w = std::max(1u, uint32_t(target.width) >> level);
  const uint32_t target_h = std::max(1u, uint32_t(target.height) >> level);
  const int32_t dx = resolve.destination_point_valid ? resolve.destination_point.x : 0;
  const int32_t dy = resolve.destination_point_valid ? resolve.destination_point.y : 0;
  if (dx < 0 || dy < 0 || uint32_t(dx) >= logical_w || uint32_t(dy) >= logical_h) {
    error = "Resolve destination origin is outside the image"; return false;
  }
  const auto& desc = resolve.source;
  auto requested = resolve.source_rectangle_valid ? resolve.source_rectangle :
      ResolveRectangle{0, 0, int32_t(desc.width), int32_t(desc.height)};
  requested.left = std::clamp(requested.left, 0, int32_t(desc.width));
  requested.top = std::clamp(requested.top, 0, int32_t(desc.height));
  requested.right = std::clamp(requested.right, requested.left, int32_t(desc.width));
  requested.bottom = std::clamp(requested.bottom, requested.top, int32_t(desc.height));
  const uint32_t copy_w = std::min(uint32_t(requested.right - requested.left), logical_w - uint32_t(dx));
  const uint32_t copy_h = std::min(uint32_t(requested.bottom - requested.top), logical_h - uint32_t(dy));
  if (!copy_w || !copy_h) { error = "Empty resolve extent"; return false; }
  requested.right = requested.left + int32_t(copy_w);
  requested.bottom = requested.top + int32_t(copy_h);
  // Integer-divided postfx views cover exactly two source texels per axis.
  // Do not stretch an excluded odd trailing row/column over the entire output.
  const auto content_rectangle=postfx_source
      ? ResolveRectangle{requested.left*2,requested.top*2,requested.right*2,requested.bottom*2}
      : requested;
  const auto src_rect=ScaleRectangle(content_rectangle,
      postfx_source?resolve.content_source.width:desc.width,
      postfx_source?resolve.content_source.height:desc.height,
      uint32_t(source->image.width),uint32_t(source->image.height));
  const auto dst_rect = ScaleRectangle({dx, dy, dx + int32_t(copy_w), dy + int32_t(copy_h)},
      logical_w, logical_h, target_w, target_h);
  const bool full = dst_rect.full(target_w, target_h);
  const bool existing = destination->subresource_writes.contains(subresource);
  const bool scaled = src_rect.width != dst_rect.width || src_rect.height != dst_rect.height;
  const int32_t exponent = depth ? 0 : NativeResolveExponent(resolve.flags);
  const auto selection = SanitizeGuestCopySampleSelect(DecodeResolveSampleSelect(resolve.flags),
      xenos::MsaaSamples(desc.sample_type), depth);
  ResolveConstants constants{};
  constants.source_origin = {int32_t(src_rect.x), int32_t(src_rect.y)};
  constants.destination_origin = {int32_t(dst_rect.x), int32_t(dst_rect.y)};
  const auto mapping = NormalizeColorResolveSampleMapping(
      xenos::MsaaSamples(source->descriptor.sample_type), xenos::MsaaSamples(desc.sample_type),
      xenos::MsaaSamples(SampleType(uint32_t(source->image.sampleCount))), selection);
  constants.source_guest_sample_type = depth ? desc.sample_type : uint32_t(mapping.content_samples);
  constants.requested_guest_sample_type = depth ? desc.sample_type : uint32_t(mapping.requested_samples);
  constants.physical_source_sample_type = SampleType(uint32_t(source->image.sampleCount));
  constants.sample_select = depth ? uint32_t(selection) : uint32_t(mapping.sample_select);
  constants.source_extent = {src_rect.width, src_rect.height};
  constants.destination_extent = {dst_rect.width, dst_rect.height};
  constants.flags = ((uint32_t(exponent) & 63u) << 8) | (scaled ? 4u : 0u);
  if (target.pixelFormat == MTLPixelFormatRGBA16Float || target.pixelFormat == MTLPixelFormatRG16Float)
    constants.flags |= 1u;
  const bool direct = source->image.sampleCount == 1 && !scaled && !exponent &&
      constants.source_guest_sample_type == constants.requested_guest_sample_type &&
      source->image.pixelFormat == target.pixelFormat;
  ResolveReuseKey reuse{};
  reuse.recording = submitted == UINT64_MAX ? 0 : submitted + 1;
  reuse.source_image = uint64_t(reinterpret_cast<uintptr_t>((__bridge void*)source->image));
  reuse.source_generation = source->generation; reuse.source_writer = source->content_serial;
  reuse.destination_image = uint64_t(reinterpret_cast<uintptr_t>((__bridge void*)target));
  reuse.destination_generation = destination->generation;
  reuse.level = level; reuse.slice = slice; reuse.direct = direct;
  reuse.source_format = uint32_t(source->image.pixelFormat); reuse.destination_format = uint32_t(target.pixelFormat);
  reuse.conversion = std::bit_cast<std::array<uint32_t, 16>>(constants);
  reuse.image_extents = {uint32_t(source->image.width), uint32_t(source->image.height), target_w, target_h};
  if (!depth && existing && destination->last_color_resolve.Matches(reuse, destination->content_serial)) {
    // Identical pixels still receive a new logical publication version. An
    // earlier queued reference must consume its old version before that change.
    if (scene_renderer.ReferencesTexture(target) && !scene_renderer.Boundary(scene::Boundary::kAlias,error)) return false;
    // Equivalent contents do not remove the guest's clear or publication effects.
    destination->content_serial = ++content_serial;
    destination->subresource_writes[subresource] = destination->content_serial;
    destination->last_color_resolve.writer = destination->content_serial;
    resources.PublishWrite(resolve.destination_texture);
    if(profile_enabled) resolve_profile.Write(reuse,destination->content_serial,resolve.source.handle,
        resolve.destination_texture,resolve.flags&0x300u,true);
    ++resolves; ++frame_resolves; ++resolve_skips;
    return ResolveClears(resolve, error);
  }
  // A proven no-op resolve has no encoder dependency. ResolveClears still
  // materializes any required clear and ends the encoder itself when needed.
  EndRender();
  FireInspect(source->image,"resolve-source",resolve.source.handle,fire_draw);
  const bool initialize_in_pass = MergeResolveInitialization(direct, full, existing);
  // Blits retain their first partial-write initialization. Conversions merge it
  // into their load action and avoid a separate store/reload of the attachment.
  if (!full && !existing && !initialize_in_pass) {
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (depth) {
      pass.depthAttachment.texture = target; pass.depthAttachment.level = level; pass.depthAttachment.slice = slice;
      pass.stencilAttachment.texture = target; pass.stencilAttachment.level = level; pass.stencilAttachment.slice = slice;
      pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionClear;
      pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionStore;
      pass.depthAttachment.clearDepth = 0; pass.stencilAttachment.clearStencil = 0;
    } else {
      pass.colorAttachments[0].texture = target; pass.colorAttachments[0].level = level;
      if (volume) pass.colorAttachments[0].depthPlane = slice; else pass.colorAttachments[0].slice = slice;
      pass.colorAttachments[0].loadAction = MTLLoadActionClear;
      pass.colorAttachments[0].storeAction = MTLStoreActionStore;
      pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    }
    NativeRenderPass work(pass,SceneWorkKind::kResolve);
    if (!work.Submit(commands,error)) return false;
  }
  bool exchanged=false;
  if(direct&&!depth&&full&&src_rect.full(uint32_t(source->image.width),uint32_t(source->image.height))&&
      (resolve.flags&0x100u)&&!resolve.parameters_valid&&level==0&&slice==0&&
      resolve.source.handle==source->descriptor.handle&&g_hot_cvars.exchange_resolve_clear.load(std::memory_order_relaxed)){
    const uint32_t slot=resolve.flags&7u;
    uint32_t clear_handle=resolve.source.handle;
    if(operation_view && slot<operation_view->colors.size())clear_handle=operation_view->colors[slot].handle;
    else if(!operation_view) {
      const auto guest=memory.Read(resolve.device,kGuestDeviceSize);
      if(!guest.empty()&&slot<kRenderTargetCount)clear_handle=GuestWord(guest,12432+slot*sizeof(uint32_t));
    }
    if(clear_handle==source->descriptor.handle){
      exchanged=resources.ExchangeResolveImages(source,destination);
      if(exchanged){
        target=destination->image;destination->storage_initialized=true;
        // The source is a different image version now. Do not reuse the old
        // source-to-destination identity after its mandatory clear.
        reuse.recording=0;++resolve_image_exchanges;
      }
    }
  }
  if(exchanged){
    // The exact produced image has changed ownership, not contents.
  }else if (direct) {
    NativeBlitPass work(SceneWorkKind::kResolve);
    work.label = @"Liberty exact resolve copy";
    work.CopyTexture(source->image,0,0,MTLOriginMake(src_rect.x, src_rect.y, 0),MTLSizeMake(src_rect.width, src_rect.height, 1),target,volume ? 0 : slice,level,MTLOriginMake(dst_rect.x, dst_rect.y, volume ? slice : 0));
    if (!work.Submit(commands,error)) return false;
  } else {
    const bool multisampled = source->image.sampleCount > 1;
    const bool exact_postfx=postfx_source && !multisampled &&
        src_rect.width==uint64_t(dst_rect.width)*2 && src_rect.height==uint64_t(dst_rect.height)*2;
    const bool average_4x = !depth && !postfx_source && !scaled && source->image.sampleCount == 4 &&
        mapping.content_samples == xenos::MsaaSamples::k4X && mapping.requested_samples == xenos::MsaaSamples::k4X &&
        gta4_native::IsResolveAllSamples(mapping.sample_select, xenos::MsaaSamples::k4X);
    const char* name=postfx_source ? (exact_postfx ? "liberty_postfx_downsample_2x2" : "liberty_postfx_downsample_scaled") :
        depth ? (multisampled ? "liberty_copy_depth_stencil_msaa" : "liberty_copy_depth_stencil") :
        average_4x ? "liberty_resolve_average_4x" :
        multisampled ? "liberty_resolve_convert_msaa_ps" : "liberty_resolve_convert_ps";
    auto pipeline = Utility(name, depth ? MTLPixelFormatInvalid : target.pixelFormat,
        depth ? target.pixelFormat : MTLPixelFormatInvalid, 1, error);
    id<MTLTexture> stencil_view = depth ? StencilView(source->image) : nil;
    FixedState fixed{}; fixed.depth_enable = depth; fixed.depth_function = 7; fixed.depth_write_enable = depth;
    fixed.stencil_enable = depth; fixed.stencil_function = 7; fixed.stencil_pass = 2;
    fixed.stencil_mask = fixed.stencil_write_mask = 255;
    auto depth_state = DepthState(fixed, depth, error);
    if (!pipeline || !depth_state || (depth && !stencil_view)) {
      if (error.empty()) error = "Resolve stencil sampling view failed"; return false;
    }
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    if (depth) {
      pass.depthAttachment.texture = target; pass.stencilAttachment.texture = target;
      pass.depthAttachment.level = pass.stencilAttachment.level = level;
      pass.depthAttachment.slice = pass.stencilAttachment.slice = slice;
      pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = full ? MTLLoadActionDontCare :
          initialize_in_pass ? MTLLoadActionClear : MTLLoadActionLoad;
      pass.depthAttachment.clearDepth = 0; pass.stencilAttachment.clearStencil = 0;
      pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionStore;
    } else {
      pass.colorAttachments[0].texture = target; pass.colorAttachments[0].level = level;
      if (volume) pass.colorAttachments[0].depthPlane = slice; else pass.colorAttachments[0].slice = slice;
      pass.colorAttachments[0].loadAction = full ? MTLLoadActionDontCare :
          initialize_in_pass ? MTLLoadActionClear : MTLLoadActionLoad;
      pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
      pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    }
    NativeRenderPass work(pass,SceneWorkKind::kResolve);
    work.label=postfx_source ? @"Liberty explicit postfx reduction" :
        depth ? @"Liberty depth and stencil resolve" : average_4x ? @"Liberty 4x color resolve" : @"Liberty color resolve";
    work.pipeline = pipeline; work.depth = depth_state;
    work.viewport = MTLViewport{0, 0, double(target_w), double(target_h), 0, 1};
    work.scissor = MTLScissorRect{dst_rect.x, dst_rect.y, dst_rect.width, dst_rect.height};
    work.fragment.TextureAt(source->image,0);
    if (depth) work.fragment.TextureAt(stencil_view,1);
    work.fragment.SamplerAt(fallback_sampler,0);
    work.fragment.BytesAt(&constants,sizeof(constants),0);
    work.primitive=MTLPrimitiveTypeTriangle;work.first=0;work.count=3;
    // Hardware in-pass resolve is equivalent to liberty_resolve_average_4x for
    // an unscaled, unbiased, full-surface average of every host sample into a
    // same-format single-sample image. Its float16 Inf/NaN clamp (flag 1) is
    // applied to each sample in tile memory before the resolve (PassStores).
    const auto samples=xenos::MsaaSamples(SampleType(uint32_t(source->image.sampleCount)));
    const bool hardware_resolve=multisampled && !depth && !postfx_source && !scaled && !exponent && full &&
        src_rect.full(uint32_t(source->image.width),uint32_t(source->image.height)) &&
        source->image.sampleCount==4 && samples==xenos::MsaaSamples::k4X &&
        mapping.content_samples==samples && mapping.requested_samples==samples &&
        gta4_native::IsResolveAllSamples(mapping.sample_select,samples) &&
        source->image.pixelFormat==target.pixelFormat && target.sampleCount==1 && !volume &&
        (target.usage & MTLTextureUsageRenderTarget) &&
        source->image.width==target_w && source->image.height==target_h;
    if (hardware_resolve) {
      NativeMsaaResolve fold;
      fold.source=source->image; fold.destination=target; fold.level=level; fold.slice=slice;
      fold.sanitize=(constants.flags&1u)!=0; fold.library=native_library;
      // ResolveClears will replace every sample of this exact named surface.
      // Crops, placement aliases and unknown views may retain live sample data.
      const auto slot = resolve.flags & 7u;
      if ((resolve.flags & 0x100u) && !resolve.parameters_valid && operation_view &&
          slot < operation_view->colors.size()) {
        const auto& bound = operation_view->colors[slot];
        const auto& cleared = bound.handle ? bound : resolve.source;
        const auto rect = resolve.source_rectangle_valid ? resolve.source_rectangle :
            ResolveRectangle{0, 0, int32_t(cleared.width), int32_t(cleared.height)};
        fold.source_fully_cleared = cleared.handle == source->descriptor.handle &&
            rect.left <= 0 && rect.top <= 0 && rect.right >= int32_t(source->descriptor.width) &&
            rect.bottom >= int32_t(source->descriptor.height);
      }
      try { fold.fallback=std::make_shared<const NativeRenderPass>(std::move(work)); }
      catch (...) { error="MSAA resolve allocation failed"; return false; }
      if (!fold.Submit(commands,error)) return false;
    } else if (!work.Submit(commands,error)) return false;
  }
  if (initialize_in_pass) ++resolve_initializations_merged;
  destination->initialized = true;
  destination->content_serial = ++content_serial;
  destination->subresource_writes[subresource] = destination->content_serial;
  if (!depth) destination->last_color_resolve = {reuse, destination->content_serial};
  resources.PublishWrite(resolve.destination_texture);
  if(profile_enabled) resolve_profile.Write(reuse,destination->content_serial,resolve.source.handle,
      resolve.destination_texture,resolve.flags&0x300u,false);
  ++resolves; ++frame_resolves;
  if (postfx_source) {
    ++postfx_explicit_resolves;
    if (postfx_explicit_resolves<=6) REXLOG_INFO(
        "gta4-postfx-reduction: producer={:08X} writer={} view={:08X} destination={:08X} source={}x{} output={}x{} exponent={}",
        source->descriptor.handle,source->content_serial,resolve.source.handle,resolve.destination_texture,
        src_rect.width,src_rect.height,dst_rect.width,dst_rect.height,exponent);
  }
  FireInspect(target,"resolve-destination",resolve.destination_texture,fire_draw);
  return ResolveClears(resolve, error);
}
}  // namespace rex::graphics::gta4_metal
