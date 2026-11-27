#include "scene_encoder.h"
#include <cstring>
#include <xxhash.h>
#include "../gta4_native/native_fixed_function_policy.h"
#include "temporal/live.h"

namespace rex::graphics::gta4_metal {
bool ValidateSceneItem(const scene::SceneItem& item, const SceneBindings& realization,
    SceneInputBindings& inputs, std::string& error) noexcept {
  const auto reject = [&](const char* reason) { try { error=reason; } catch (...) {} return false; };
  try {
    if (!item.geometry || !item.material || !item.view || !item.pose)
      return reject("Scene records are incomplete");
    const auto& geometry=item.geometry->data;
    const auto& material=item.material->data;
    const auto& pose=item.pose->data;
    const auto& view=item.view->data;
    if (!realization.PipelineDevice() || !realization.DepthDevice() || !item.count ||
        pose.vertex_shader != material.vertex_shader ||
        !pose.evaluated_vertex_constants || pose.evaluated_vertex_constants->values.size()!=0x1000 ||
        !material.shared_constants || material.shared_constants->values.size()!=sizeof(gta4_native::core::SharedConstants))
      return reject("Scene packet has no complete executable program or constants");
    if (item.submission && item.submission->completion.load(std::memory_order_acquire)==scene::Completion::kFailed)
      return reject("Scene input submission failed");
    if (material.pixel_shader && (!material.pixel_constants || material.pixel_constants->values.size()!=0xE00))
      return reject("Scene pixel bank is incomplete");
    if (material.temporal_variant && (!pose.temporal_parameters ||
        pose.temporal_parameters->values.size()!=sizeof(temporal::DrawParameters) ||
        !pose.previous_vertex || pose.previous_vertex->values.size()!=0x1000 ||
        !pose.previous_shared || pose.previous_shared->values.size()!=sizeof(gta4_native::core::SharedConstants)))
      return reject("Scene temporal state is missing");
    if (!realization.argument_table || realization.argument_table->values.size() != sizeof(SceneArgumentTable))
      return reject("Scene material argument table is incomplete");
    const auto device = realization.PipelineDevice();
    if (!device || realization.DepthDevice() != device)
      return reject("Scene program and depth state belong to different devices");
    SceneInputBindings result;
    for (size_t i=0;i<result.vertices.size();++i) if (geometry.streams[i].resource) {
      const auto vertex=std::dynamic_pointer_cast<const SceneBuffer>(geometry.streams[i].resource);
      if (!vertex || (!vertex->bytes && (!vertex->buffer || vertex->buffer.device != device)) ||
          geometry.streams[i].offset>=vertex->size())
        return reject("Scene vertex storage or range is invalid");
      result.vertices[i]=vertex->buffer; result.vertex_bytes[i]=vertex->bytes;
      result.offsets[i]=geometry.streams[i].offset;
    }
    const auto defaults=std::dynamic_pointer_cast<const SceneBuffer>(geometry.default_vertex);
    const auto indices=std::dynamic_pointer_cast<const SceneBuffer>(geometry.indices);
    if (!defaults || !defaults->buffer || defaults->buffer.device != device ||
        (item.indexed && (!indices || (!indices->bytes &&
            (!indices->buffer || indices->buffer.device != device)))))
      return reject("Scene default/index storage is unavailable");
    result.defaults=defaults->buffer; result.indices=indices?indices->buffer:nil;
    result.index_bytes=indices?indices->bytes:nullptr; result.index_offset=item.index_offset;
    if (item.indexed && (item.index_offset>indices->size() ||
        item.count>(indices->size()-item.index_offset)/(geometry.index32?4:2)))
      return reject("Scene index range exceeds its owned storage");
    const auto retain=[&](id<MTLResource> resource) {
      if (!resource || resource.device != device || result.resource_count==result.resources.size()) return false;
      result.resources[result.resource_count++]=resource; return true;
    };
    for (const auto& texture:material.textures) if (texture.resource) {
      const auto image=std::dynamic_pointer_cast<const SceneTexture>(texture.resource);
      if (!image || !retain(image->image)) return reject("Scene sampled storage is unavailable");
    }
    for (const auto& texture:material.fallbacks) if (texture) {
      const auto image=std::dynamic_pointer_cast<const SceneTexture>(texture);
      if (!image || !retain(image->image)) return reject("Scene fallback storage is unavailable");
    }
    if (material.tone_lut) {
      const auto buffer=std::dynamic_pointer_cast<const SceneBuffer>(material.tone_lut);
      if (!buffer || !retain(buffer->buffer)) return reject("Scene shader buffer is unavailable");
    }
    gta4_native::core::SharedConstants shared{};
    std::memcpy(&shared, material.shared_constants->values.data(), sizeof(shared));
    bool cloud_owned = shared.modern_effects.cloud_mask_address == 0;
    for (size_t i = 0; i < item.storage_buffers.size(); ++i) {
      const auto& use = item.storage_buffers[i];
      if (!use.storage) continue;
      const auto buffer = std::dynamic_pointer_cast<const SceneBuffer>(use.storage);
      if (!buffer || !buffer->buffer || buffer->buffer.device != device)
        return reject("Scene storage-buffer access is not owned");
      if (use.write) result.storage_writes[i] = buffer->buffer;
      else if (!retain(buffer->buffer)) return reject("Scene storage-buffer residency exceeded");
      cloud_owned |= use.write && buffer->buffer.gpuAddress == shared.modern_effects.cloud_mask_address;
    }
    if (!cloud_owned) return reject("Scene cloud shader address is unowned");
    if (realization.visibility && (realization.visibility.device != device || realization.visibility.length < sizeof(uint64_t)))
      return reject("Scene visibility-query storage is invalid");
    const auto cull=gta4_native::DecodeNativeCullRasterState(material.fixed.cull_mode);
    if (!cull.valid() || view.scissor[2]<=view.scissor[0] || view.scissor[3]<=view.scissor[1] ||
        view.scissor[2]>view.width || view.scissor[3]>view.height)
      return reject("Scene raster state is invalid");
    inputs=std::move(result); return true;
  } catch(...) { return reject("Scene input validation failed"); }
}

bool UploadSceneItem(const scene::SceneItem& item, const SceneBindings& realization,
    const std::shared_ptr<const SceneInputBindings>& inputs, id<MTLDevice> device, ui::metal::UploadArena& arena,
    ConstantUploadCache<ui::metal::UploadSlice>& cache, SceneUploadStatistics& statistics,
    PreparedSceneDraw& prepared, std::string& error) noexcept {
  const auto reject = [&](const char* reason) { try { error=reason; } catch (...) {} return false; };
  try {
    if (!device || realization.PipelineDevice() != device || !item.material || !item.pose || !inputs ||
        item.pose->data.vertex_shader != item.material->data.vertex_shader ||
        !realization.argument_table || realization.argument_table->values.size() != sizeof(SceneArgumentTable) ||
        inputs->resource_count > inputs->resources.size())
      return reject("Scene consumer does not match its validated input device");
    if (item.submission && item.submission->completion.load(std::memory_order_acquire)==scene::Completion::kFailed)
      return reject("Scene input submission failed before consumption");
    const auto& material=item.material->data;
    const auto& pose=item.pose->data;
    PreparedSceneDraw result;
    result.program=realization.pipeline_request?realization.pipeline_request->Resolve(error):realization.program;
    result.depth_state=realization.depth_request?realization.depth_request->Resolve(error):realization.depth_state;
    if (!result.program || !result.depth_state || result.program.device!=device || result.depth_state.device!=device)
      return reject(error.empty()?"Scene pipeline realization failed":error.c_str());
    result.inputs=inputs;
    result.vertices=inputs->vertices; result.offsets=inputs->offsets;
    result.indices=inputs->indices; result.index_offset=inputs->index_offset;
    const auto retain=[&](id<MTLResource> resource) {
      if (!resource || result.resource_count==result.resources.size()) return false;
      result.resources[result.resource_count++]=resource; return true;
    };
    const auto upload=[&](std::span<const uint8_t> bytes, bool geometry = false) {
      if(bytes.empty()) return ui::metal::UploadSlice{};
      const uint64_t hash=XXH3_64bits_withSeed(bytes.data(),bytes.size(),0);
      if(const auto* existing=cache.Find(hash,bytes,false)) {
        ++statistics.reuses; statistics.geometry_reuses += geometry; return *existing;
      }
      auto slice=arena.Allocate(device,bytes.size(),16);
      if(slice) {
        std::memcpy(slice.data,bytes.data(),bytes.size());
        statistics.bytes+=bytes.size();
        if (geometry) statistics.geometry_bytes+=bytes.size();
        cache.Insert(hash,bytes,false,slice,false);
      }
      return slice;
    };
    // Published Bytes are immutable and already deduplicated; a retained owner
    // seen earlier in this command buffer needs neither a hash nor a compare.
    const auto bank=[&](const std::shared_ptr<const scene::Bytes>& bytes, bool geometry = false) {
      if(!bytes) return ui::metal::UploadSlice{};
      if(const auto* existing=cache.FindOwner(bytes.get())) {
        ++statistics.reuses; statistics.geometry_reuses += geometry; return *existing;
      }
      const auto slice=upload(bytes->values, geometry);
      if(slice) cache.RememberOwner(bytes, slice);
      return slice;
    };
    for (size_t i = 0; i < inputs->vertex_bytes.size(); ++i) if (inputs->vertex_bytes[i]) {
      const auto slice = bank(inputs->vertex_bytes[i], true);
      if (!slice) return reject("Scene transient vertex upload failed");
      result.vertices[i] = slice.buffer; result.offsets[i] += slice.offset;
    }
    if (inputs->index_bytes) {
      const auto slice = bank(inputs->index_bytes, true);
      if (!slice) return reject("Scene converted index upload failed");
      result.indices = slice.buffer; result.index_offset += slice.offset;
    }
    result.vertex=bank(pose.evaluated_vertex_constants);
    result.pixel=material.pixel_shader?bank(material.pixel_constants):result.vertex;
    result.shared=bank(material.shared_constants);
    result.heaps=bank(realization.argument_table);
    if(!result.vertex || !result.pixel || !result.shared || !result.heaps)
      return reject("Scene upload admission failed");
    if(material.temporal_variant) {
      result.previous_vertex=bank(pose.previous_vertex); result.previous_shared=bank(pose.previous_shared);
      if(!result.previous_vertex || !result.previous_shared) return reject("Scene temporal upload admission failed");
      if(!retain(result.previous_vertex.buffer) || !retain(result.previous_shared.buffer))
        return reject("Scene temporal residency capacity exceeded");
    }
    if(!retain(result.vertex.buffer) || !retain(result.pixel.buffer) || !retain(result.shared.buffer) || !retain(result.heaps.buffer))
      return reject("Scene residency capacity exceeded");
    prepared=std::move(result); return true;
  } catch(...) { return reject("Scene input preparation failed"); }
}

bool PrepareSceneItem(const scene::SceneItem& item, const SceneBindings& realization,
    id<MTLDevice> device, ui::metal::UploadArena& arena,
    ConstantUploadCache<ui::metal::UploadSlice>& cache, SceneUploadStatistics& statistics,
    PreparedSceneDraw& prepared, std::string& error) noexcept {
  if (realization.ordered_inputs) {
    try { error="Queue-ordered inputs cannot be replayed outside their sealed submission"; } catch (...) {}
    return false;
  }
  try {
    auto inputs=std::make_shared<SceneInputBindings>();
    return ValidateSceneItem(item,realization,*inputs,error) &&
        UploadSceneItem(item,realization,inputs,device,arena,cache,statistics,prepared,error);
  } catch (...) {
    try { error="Isolated scene input ownership failed"; } catch (...) {}
    return false;
  }
}

scene::EncodeResult EncodePreparedSceneItem(const scene::SceneItem& item, const SceneBindings& realization,
    const PreparedSceneDraw& prepared, id<MTLRenderCommandEncoder> encoder,
    EncoderBindings& bindings, std::string& error) noexcept {
  using Result=scene::EncodeResult;
  if(!encoder || !prepared.inputs || prepared.resource_count > prepared.resources.size() ||
      prepared.inputs->resource_count > prepared.inputs->resources.size()) {
    try { error="Scene render encoder or input ownership is unavailable"; } catch(...) {}
    return Result::kRejectedBeforeEncoding;
  }
  try {
    const auto& geometry=item.geometry->data;
    const auto& material=item.material->data;
    const auto& pose=item.pose->data;
    const auto& view=item.view->data;
    const auto& vertex=prepared.vertex; const auto& pixel=prepared.pixel; const auto& shared=prepared.shared;
    const auto& heaps=prepared.heaps;
    const auto& previous_vertex=prepared.previous_vertex; const auto& previous_shared=prepared.previous_shared;
    const auto cull=gta4_native::DecodeNativeCullRasterState(material.fixed.cull_mode);
    bindings.Pipeline(encoder,prepared.program);bindings.Depth(encoder,prepared.depth_state);
    bindings.Vertex(encoder,prepared.inputs->defaults,0,30);
    for(size_t i=0;i<prepared.vertices.size();++i)if(prepared.vertices[i])
      bindings.Vertex(encoder,prepared.vertices[i],prepared.offsets[i],9+i);
    std::array<NSUInteger,5> argument_offsets{};
    for(size_t i=0;i<argument_offsets.size();++i)argument_offsets[i]=heaps.offset+i*sizeof(SceneArgumentTable::value_type);
    bindings.Arguments(encoder,heaps.buffer,argument_offsets);
    bindings.Push(encoder,{vertex.gpu_address,pixel.gpu_address,shared.gpu_address});
    if(material.temporal_variant) {
      const auto& parameters=pose.temporal_parameters->values;
      [encoder setVertexBytes:parameters.data() length:parameters.size() atIndex:6];
      [encoder setFragmentBytes:parameters.data() length:parameters.size() atIndex:6];
      const std::array<uint64_t,3> prior{previous_vertex.gpu_address,pixel.gpu_address,previous_shared.gpu_address};
      [encoder setVertexBytes:prior.data() length:sizeof(prior) atIndex:7];
    }
    // Borrow both immutable ranges for this call. ARC must not manufacture a
    // second retained resource array for every draw just to declare residency.
    constexpr size_t read_capacity = std::tuple_size_v<decltype(SceneInputBindings::resources)> +
        std::tuple_size_v<decltype(PreparedSceneDraw::resources)>;
    std::array<id<MTLResource> __unsafe_unretained, read_capacity> reads;
    size_t read_count=0;
    for(size_t i=0;i<prepared.inputs->resource_count;++i) reads[read_count++]=prepared.inputs->resources[i];
    for(size_t i=0;i<prepared.resource_count;++i) reads[read_count++]=prepared.resources[i];
    bindings.ReadResources(encoder,reads.data(),read_count);
    for (auto buffer : prepared.inputs->storage_writes) if (buffer)
      [encoder useResource:buffer usage:MTLResourceUsageRead|MTLResourceUsageWrite stages:MTLRenderStageFragment];
    if (realization.visibility)
      [encoder setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
    if (!realization.debug_label.empty())
      [encoder pushDebugGroup:[NSString stringWithUTF8String:realization.debug_label.c_str()]];
    bindings.Cull(encoder,cull.cull_face==gta4_native::NativeCullFace::kFront?MTLCullModeFront:
        cull.cull_face==gta4_native::NativeCullFace::kBack?MTLCullModeBack:MTLCullModeNone);
    bindings.Winding(encoder,cull.front_face_clockwise?MTLWindingClockwise:MTLWindingCounterClockwise);
    bindings.Fill(encoder,material.fixed.polygon_mode==uint32_t(gta4_native::NativePolygonMode::kLine)?MTLTriangleFillModeLines:MTLTriangleFillModeFill);
    bindings.Clip(encoder,material.depth_clamp?MTLDepthClipModeClamp:MTLDepthClipModeClip);
    bindings.Stencil(encoder,material.fixed.stencil_reference,material.fixed.two_sided_stencil?
        material.fixed.back_stencil_reference:material.fixed.stencil_reference);
    const auto& blend=material.fixed.blend_constants;bindings.Blend(encoder,blend[0],blend[1],blend[2],blend[3]);
    const auto& v=view.viewport;bindings.Viewport(encoder,{v[0],v[1],v[2],v[3],v[4],v[5]});
    const auto& s=view.scissor;bindings.Scissor(encoder,{s[0],s[1],s[2]-s[0],s[3]-s[1]});
    bindings.Bias(encoder,material.depth_bias[0],material.depth_bias[1],material.depth_bias[2]);
    MTLPrimitiveType primitive=MTLPrimitiveTypeTriangle;
    switch(item.topology) {
      case scene::Topology::kPoint:primitive=MTLPrimitiveTypePoint;break;
      case scene::Topology::kLine:primitive=MTLPrimitiveTypeLine;break;
      case scene::Topology::kLineStrip:primitive=MTLPrimitiveTypeLineStrip;break;
      case scene::Topology::kTriangle:primitive=MTLPrimitiveTypeTriangle;break;
      case scene::Topology::kTriangleStrip:primitive=MTLPrimitiveTypeTriangleStrip;break;
    }
    if(item.indexed)[encoder drawIndexedPrimitives:primitive indexCount:item.count
        indexType:geometry.index32?MTLIndexTypeUInt32:MTLIndexTypeUInt16 indexBuffer:prepared.indices
        indexBufferOffset:prepared.index_offset instanceCount:1 baseVertex:item.base_vertex baseInstance:0];
    else [encoder drawPrimitives:primitive vertexStart:item.first vertexCount:item.count];
    if (!realization.debug_label.empty()) [encoder popDebugGroup];
    if (realization.visibility) [encoder setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
    return Result::kEncoded;
  } catch(...) { try { error="Scene encoder failed after admission"; } catch(...) {} return Result::kFailedAfterEncoding; }
}

scene::EncodeResult EncodeSceneItem(const scene::SceneItem& item, const SceneBindings& realization, id<MTLDevice> device,
    id<MTLRenderCommandEncoder> encoder, ui::metal::UploadArena& arena,
    EncoderBindings& bindings, std::string& error) noexcept {
  ConstantUploadCache<ui::metal::UploadSlice> cache(0);
  SceneUploadStatistics statistics; PreparedSceneDraw prepared;
  if(!PrepareSceneItem(item,realization,device,arena,cache,statistics,prepared,error))
    return scene::EncodeResult::kRejectedBeforeEncoding;
  return EncodePreparedSceneItem(item,realization,prepared,encoder,bindings,error);
}
}  // namespace rex::graphics::gta4_metal
