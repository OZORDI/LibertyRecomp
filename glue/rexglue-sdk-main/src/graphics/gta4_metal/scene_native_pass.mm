#include "scene_native_pass.h"
#include "scene_pass_store.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace rex::graphics::gta4_metal {
void NativePassInputs::BytesAt(const void* data,size_t size,NSUInteger index) {
  if (!data || !size || size>4096) throw std::invalid_argument("Invalid native pass constant extent");
  const auto* first=static_cast<const uint8_t*>(data);
  constants.push_back({index,{first,first+size}});
}
size_t NativePassInputs::owned_bytes() const noexcept {
  size_t bytes=buffers.capacity()*sizeof(Buffer)+textures.capacity()*sizeof(Texture)+
      samplers.capacity()*sizeof(Sampler)+constants.capacity()*sizeof(Bytes)+resources.capacity()*sizeof(Resource);
  for (const auto& value:constants) bytes+=value.value.capacity();
  return bytes;
}
bool NativePassInputs::Validate(id<MTLDevice> device,std::string& error) const {
  const auto reject=[&]{error="Native pass binding has an invalid device or range";return false;};
  for (const auto& b:buffers) if (b.index>=31 || (b.value && (b.value.device!=device || b.offset>=b.value.length))) return reject();
  for (const auto& t:textures) if (t.index>=128 || (t.value && t.value.device!=device)) return reject();
  for (const auto& s:samplers) if (s.index>=16 || (s.value && s.value.device!=device)) return reject();
  for (const auto& c:constants) if (c.index>=31 || c.value.empty() || c.value.size()>4096) return reject();
  for (const auto& r:resources) if (!r.value || r.value.device!=device) return reject();
  return true;
}
void NativePassInputs::Reads(std::vector<FrameTextureAccess>& out) const {
  for (const auto& t:textures) if (t.value) out.push_back({t.value,false});
  for (const auto& r:resources)
    if ([r.value conformsToProtocol:@protocol(MTLTexture)]) out.push_back({(id<MTLTexture>)r.value,false});
}
namespace {
void BindRender(id<MTLRenderCommandEncoder> encoder,const NativePassInputs& input,bool vertex) {
  for (const auto& b:input.buffers) {
    if (vertex) [encoder setVertexBuffer:b.value offset:b.offset atIndex:b.index];
    else [encoder setFragmentBuffer:b.value offset:b.offset atIndex:b.index];
  }
  for (const auto& t:input.textures) {
    if (vertex) [encoder setVertexTexture:t.value atIndex:t.index];
    else [encoder setFragmentTexture:t.value atIndex:t.index];
  }
  for (const auto& s:input.samplers) {
    if (vertex) [encoder setVertexSamplerState:s.value atIndex:s.index];
    else [encoder setFragmentSamplerState:s.value atIndex:s.index];
  }
  for (const auto& b:input.constants) {
    if (vertex) [encoder setVertexBytes:b.value.data() length:b.value.size() atIndex:b.index];
    else [encoder setFragmentBytes:b.value.data() length:b.value.size() atIndex:b.index];
  }
  for (const auto& r:input.resources)
    [encoder useResource:r.value usage:r.usage stages:vertex?MTLRenderStageVertex:MTLRenderStageFragment];
}
template <typename Work> bool Submit(Work& work,id<MTLCommandBuffer> commands,std::string& error) {
  try {return SubmitSceneFrameWork(commands,std::make_shared<const Work>(std::move(work)),error);}
  catch (...) {error="Owned native pass allocation failed";return false;}
}
}
size_t NativeRenderPass::owned_bytes() const noexcept {
  return sizeof(*this)+vertex.owned_bytes()+fragment.owned_bytes();
}
bool NativeRenderPass::Prewarm(std::string& error) const {
  if (!descriptor || (count && !pipeline)) {error="Native image pass has no descriptor or program";return false;}
  id<MTLDevice> device=pipeline.device;
  for (size_t i=0;!device && i<8;++i) device=descriptor.colorAttachments[i].texture.device;
  if (!device) device=descriptor.depthAttachment.texture.device;
  if (!device) device=descriptor.stencilAttachment.texture.device;
  if (!device || (depth && depth.device!=device)) {error="Native image pass has no consistent device";return false;}
  return vertex.Validate(device,error) && fragment.Validate(device,error);
}
bool NativeRenderPass::Accesses(std::vector<FrameTextureAccess>& out) const {
  vertex.Reads(out);fragment.Reads(out);
  const auto replaces=[](MTLLoadAction load){return load==MTLLoadActionClear || load==MTLLoadActionDontCare;};
  for (NSUInteger i=0;i<8;++i) if (id<MTLTexture> texture=descriptor.colorAttachments[i].texture)
    out.push_back({texture,replaces(descriptor.colorAttachments[i].loadAction)});
  if (id<MTLTexture> depth=descriptor.depthAttachment.texture)
    out.push_back({depth,replaces(descriptor.depthAttachment.loadAction) &&
        (!descriptor.stencilAttachment.texture || replaces(descriptor.stencilAttachment.loadAction))});
  else if (id<MTLTexture> stencil=descriptor.stencilAttachment.texture)
    out.push_back({stencil,replaces(descriptor.stencilAttachment.loadAction)});
  return true;
}
bool NativeRenderPass::Encode(const SceneFrameExecution& context,std::string& error) const {
  auto execution_descriptor=descriptor;
  // Attachments whose contents are replaced before anything observes them are
  // not written back (FrameLiveness over this publication).
  if (const auto* liveness=context.liveness) {
    const auto discard=[&](MTLRenderPassAttachmentDescriptor* attachment) {
      return attachment.texture && attachment.storeAction==MTLStoreActionStore &&
          liveness->DiscardableAfter(attachment.texture,context.entry);
    };
    bool any=false;
    for (NSUInteger i=0;i<8;++i) any|=discard(descriptor.colorAttachments[i]);
    const bool depth_discard=discard(descriptor.depthAttachment) &&
        (!descriptor.stencilAttachment.texture || descriptor.stencilAttachment.storeAction==MTLStoreActionStore);
    any|=depth_discard;
    if (any) {
      execution_descriptor=[descriptor copy];
      for (NSUInteger i=0;i<8;++i) if (discard(descriptor.colorAttachments[i])) {
        execution_descriptor.colorAttachments[i].storeAction=MTLStoreActionDontCare;
        DiscardedAttachmentStores().fetch_add(1,std::memory_order_relaxed);
      }
      if (depth_discard) {
        execution_descriptor.depthAttachment.storeAction=MTLStoreActionDontCare;
        if (descriptor.stencilAttachment.texture) execution_descriptor.stencilAttachment.storeAction=MTLStoreActionDontCare;
        DiscardedAttachmentStores().fetch_add(1,std::memory_order_relaxed);
      }
    }
  }
  if (auto* timing=CurrentSceneGpuTiming()) {
    if (execution_descriptor==descriptor) execution_descriptor=[descriptor copy];
    timing->Render(execution_descriptor,label);
  }
  auto encoder=[context.commands renderCommandEncoderWithDescriptor:execution_descriptor];
  if (!encoder) {error="Owned native render encoder creation failed";return false;}
  encoder.label=label;
  if (count) {
    [encoder setRenderPipelineState:pipeline];
    if (depth) [encoder setDepthStencilState:depth];
    [encoder setCullMode:cull];
    if (viewport) [encoder setViewport:*viewport];
    if (scissor) [encoder setScissorRect:*scissor];
    if (stencil) [encoder setStencilReferenceValue:*stencil];
    if (bias) [encoder setDepthBias:(*bias)[0] slopeScale:(*bias)[1] clamp:(*bias)[2]];
    BindRender(encoder,vertex,true);BindRender(encoder,fragment,false);
    [encoder drawPrimitives:primitive vertexStart:first vertexCount:count];
  }
  [encoder endEncoding];return true;
}
bool NativeRenderPass::Submit(id<MTLCommandBuffer> commands,std::string& error) {return gta4_metal::Submit(*this,commands,error);}
bool NativeMsaaResolve::Submit(id<MTLCommandBuffer> commands,std::string& error) {return gta4_metal::Submit(*this,commands,error);}
std::atomic<uint64_t>& FoldedMsaaResolves() noexcept {static std::atomic<uint64_t> value{0};return value;}
bool NativeComputePass::Prewarm(std::string& error) const {
  if (!pipeline || !grid.width || !grid.height || !grid.depth || !group.width || !group.height || !group.depth) {
    error="Owned native compute pass has no program or dispatch extent";return false;
  }
  return inputs.Validate(pipeline.device,error);
}
bool NativeComputePass::Encode(const SceneFrameExecution& context,std::string& error) const {
  id<MTLComputeCommandEncoder> encoder=nil;
  if (auto* timing=CurrentSceneGpuTiming()) {
    auto descriptor=[MTLComputePassDescriptor computePassDescriptor];timing->Compute(descriptor,label);
    encoder=[context.commands computeCommandEncoderWithDescriptor:descriptor];
  } else encoder=[context.commands computeCommandEncoder];
  if (!encoder) {error="Owned native compute encoder creation failed";return false;}
  encoder.label=label;[encoder setComputePipelineState:pipeline];
  for (const auto& b:inputs.buffers) [encoder setBuffer:b.value offset:b.offset atIndex:b.index];
  for (const auto& t:inputs.textures) [encoder setTexture:t.value atIndex:t.index];
  for (const auto& s:inputs.samplers) [encoder setSamplerState:s.value atIndex:s.index];
  for (const auto& b:inputs.constants) [encoder setBytes:b.value.data() length:b.value.size() atIndex:b.index];
  for (const auto& r:inputs.resources) [encoder useResource:r.value usage:r.usage];
  if (grid_is_threadgroups) [encoder dispatchThreadgroups:grid threadsPerThreadgroup:group];
  else [encoder dispatchThreads:grid threadsPerThreadgroup:group];
  [encoder endEncoding];return true;
}
bool NativeComputePass::Submit(id<MTLCommandBuffer> commands,std::string& error) {return gta4_metal::Submit(*this,commands,error);}

void NativeBlitPass::CopyTexture(id<MTLTexture> source,NSUInteger slice,NSUInteger level,MTLOrigin origin,
    MTLSize size,id<MTLTexture> destination,NSUInteger destination_slice,NSUInteger destination_level,MTLOrigin destination_origin) {
  Copy c;c.operation=Operation::kTextureCopy;c.source_texture=source;c.source_slice=slice;c.source_level=level;
  c.source_origin=origin;c.size=size;c.destination_texture=destination;c.destination_slice=destination_slice;
  c.destination_level=destination_level;c.destination_origin=destination_origin;copies.push_back(c);
}
void NativeBlitPass::Upload(id<MTLBuffer> source,NSUInteger offset,NSUInteger row,NSUInteger image,MTLSize size,
    id<MTLTexture> destination,NSUInteger slice,NSUInteger level,MTLOrigin origin,MTLBlitOption options) {
  Copy c;c.operation=Operation::kUpload;c.source_buffer=source;c.source_offset=offset;c.row_bytes=row;c.image_bytes=image;
  c.size=size;c.destination_texture=destination;c.destination_slice=slice;c.destination_level=level;
  c.destination_origin=origin;c.options=options;copies.push_back(c);
}
void NativeBlitPass::Readback(id<MTLTexture> source,NSUInteger slice,NSUInteger level,MTLOrigin origin,MTLSize size,
    id<MTLBuffer> destination,NSUInteger offset,NSUInteger row,NSUInteger image,MTLBlitOption options) {
  Copy c;c.operation=Operation::kReadback;c.source_texture=source;c.source_slice=slice;c.source_level=level;
  c.source_origin=origin;c.size=size;c.destination_buffer=destination;c.destination_offset=offset;
  c.row_bytes=row;c.image_bytes=image;c.options=options;copies.push_back(c);
}
void NativeBlitPass::CopyBuffer(id<MTLBuffer> source,NSUInteger source_offset,id<MTLBuffer> destination,
    NSUInteger destination_offset,NSUInteger bytes) {
  Copy c;c.operation=Operation::kBufferCopy;c.source_buffer=source;c.source_offset=source_offset;
  c.destination_buffer=destination;c.destination_offset=destination_offset;c.buffer_bytes=bytes;copies.push_back(c);
}
void NativeBlitPass::Fill(id<MTLBuffer> destination,NSRange range,uint8_t value) {
  Copy c;c.operation=Operation::kFill;c.destination_buffer=destination;c.destination_offset=range.location;
  c.buffer_bytes=range.length;c.fill=value;copies.push_back(c);
}
bool NativeBlitPass::Prewarm(std::string& error) const {
  const auto reject=[&]{error="Owned native image copy has an incomplete operand or invalid range";return false;};
  for (const auto& c:copies) {
    if (c.operation==Operation::kTextureCopy && (!c.source_texture || !c.destination_texture)) return reject();
    if (c.operation==Operation::kUpload && (!c.source_buffer || !c.destination_texture)) return reject();
    if (c.operation==Operation::kReadback && (!c.source_texture || !c.destination_buffer)) return reject();
    if (c.operation==Operation::kBufferCopy && (!c.source_buffer || !c.destination_buffer)) return reject();
    if (c.operation==Operation::kFill && !c.destination_buffer) return reject();
    if (c.source_texture && c.source_level>=c.source_texture.mipmapLevelCount) return reject();
    if (c.destination_texture && c.destination_level>=c.destination_texture.mipmapLevelCount) return reject();
    if (c.source_buffer && (c.source_offset>c.source_buffer.length || c.buffer_bytes>c.source_buffer.length-c.source_offset)) return reject();
    if (c.destination_buffer && (c.destination_offset>c.destination_buffer.length || c.buffer_bytes>c.destination_buffer.length-c.destination_offset)) return reject();
  }
  return true;
}
bool NativeBlitPass::Encode(const SceneFrameExecution& context,std::string& error) const {
  id<MTLBlitCommandEncoder> encoder=nil;
  if (auto* timing=CurrentSceneGpuTiming()) {
    auto descriptor=[MTLBlitPassDescriptor blitPassDescriptor];timing->Blit(descriptor,label);
    encoder=[context.commands blitCommandEncoderWithDescriptor:descriptor];
  } else encoder=[context.commands blitCommandEncoder];
  if (!encoder) {error="Owned native image-copy encoder creation failed";return false;}
  encoder.label=label;
  for (const auto& c:copies) switch(c.operation) {
    case Operation::kTextureCopy:
      [encoder copyFromTexture:c.source_texture sourceSlice:c.source_slice sourceLevel:c.source_level sourceOrigin:c.source_origin
          sourceSize:c.size toTexture:c.destination_texture destinationSlice:c.destination_slice destinationLevel:c.destination_level
          destinationOrigin:c.destination_origin];break;
    case Operation::kUpload:
      [encoder copyFromBuffer:c.source_buffer sourceOffset:c.source_offset sourceBytesPerRow:c.row_bytes sourceBytesPerImage:c.image_bytes
          sourceSize:c.size toTexture:c.destination_texture destinationSlice:c.destination_slice destinationLevel:c.destination_level
          destinationOrigin:c.destination_origin options:c.options];break;
    case Operation::kReadback:
      [encoder copyFromTexture:c.source_texture sourceSlice:c.source_slice sourceLevel:c.source_level sourceOrigin:c.source_origin
          sourceSize:c.size toBuffer:c.destination_buffer destinationOffset:c.destination_offset destinationBytesPerRow:c.row_bytes
          destinationBytesPerImage:c.image_bytes options:c.options];break;
    case Operation::kBufferCopy:
      [encoder copyFromBuffer:c.source_buffer sourceOffset:c.source_offset toBuffer:c.destination_buffer
          destinationOffset:c.destination_offset size:c.buffer_bytes];break;
    case Operation::kFill:
      [encoder fillBuffer:c.destination_buffer range:NSMakeRange(c.destination_offset,c.buffer_bytes) value:c.fill];break;
  }
  [encoder endEncoding];return true;
}
bool NativeBlitPass::Submit(id<MTLCommandBuffer> commands,std::string& error) {return gta4_metal::Submit(*this,commands,error);}
}  // namespace rex::graphics::gta4_metal
