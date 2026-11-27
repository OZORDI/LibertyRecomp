#pragma once
#include "scene_frame.h"
#include <array>
#include <optional>
#include <span>
#include <vector>

namespace rex::graphics::gta4_metal {
// Native image-pass operands. Each binding owns its object, and every small
// constant is copied before the producer returns. No encoded selector stream
// or guest command is retained here.
struct NativePassInputs {
  struct Buffer { NSUInteger index=0, offset=0; id<MTLBuffer> value=nil; };
  struct Texture { NSUInteger index=0; id<MTLTexture> value=nil; };
  struct Sampler { NSUInteger index=0; id<MTLSamplerState> value=nil; };
  struct Bytes { NSUInteger index=0; std::vector<uint8_t> value; };
  struct Resource { id<MTLResource> value=nil; MTLResourceUsage usage=MTLResourceUsageRead; };
  std::vector<Buffer> buffers;
  std::vector<Texture> textures;
  std::vector<Sampler> samplers;
  std::vector<Bytes> constants;
  std::vector<Resource> resources;
  void BufferAt(id<MTLBuffer> value,NSUInteger offset,NSUInteger index) {buffers.push_back({index,offset,value});}
  void TextureAt(id<MTLTexture> value,NSUInteger index) {textures.push_back({index,value});}
  void SamplerAt(id<MTLSamplerState> value,NSUInteger index) {samplers.push_back({index,value});}
  void BytesAt(const void*,size_t,NSUInteger);
  void ResourceUse(id<MTLResource> value,MTLResourceUsage usage) {resources.push_back({value,usage});}
  bool Validate(id<MTLDevice>,std::string&) const;
  size_t owned_bytes() const noexcept;
  void Reads(std::vector<FrameTextureAccess>&) const;
};

class NativeRenderPass final : public SceneFrameWork {
 public:
  explicit NativeRenderPass(MTLRenderPassDescriptor* pass,SceneWorkKind kind=SceneWorkKind::kPostProcess)
      : descriptor([pass copy]),kind_(kind) {}
  MTLRenderPassDescriptor* descriptor;
  NSString* label=nil;
  id<MTLRenderPipelineState> pipeline=nil;
  id<MTLDepthStencilState> depth=nil;
  NativePassInputs vertex,fragment;
  std::optional<MTLViewport> viewport;
  std::optional<MTLScissorRect> scissor;
  std::optional<uint32_t> stencil;
  std::optional<std::array<float,3>> bias;
  MTLCullMode cull=MTLCullModeNone;
  MTLPrimitiveType primitive=MTLPrimitiveTypeTriangle;
  NSUInteger first=0,count=0;
  SceneWorkKind kind() const noexcept override {return kind_;}
  size_t owned_bytes() const noexcept override;
  bool Prewarm(std::string&) const override;
  bool Encode(const SceneFrameExecution&,std::string&) const override;
  bool Accesses(std::vector<FrameTextureAccess>&) const override;
  bool Submit(id<MTLCommandBuffer>,std::string&);
 private:
  SceneWorkKind kind_;
};

// A full-surface 4x MSAA colour resolve whose conversion is a plain average of
// the host samples. When it immediately follows a lean or owned scene group
// whose last render pass has `source` attached, that pass resolves into
// `destination` through its store action (PassStores) and this entry encodes
// nothing. `sanitize` (pack_resolve_color flag 1: float16 destinations) clamps
// every sample in tile memory first, so the result equals the shader resolve.
// Encoded on its own it runs the exact shader resolve in `fallback` unchanged.
// Resolves performed by a producing pass's store action (owned or lean path).
std::atomic<uint64_t>& FoldedMsaaResolves() noexcept;
class NativeMsaaResolve final : public SceneFrameWork {
 public:
  id<MTLTexture> source=nil,destination=nil;
  NSUInteger level=0,slice=0;
  bool source_fully_cleared = false, sanitize = false;
  id<MTLLibrary> library=nil;
  std::shared_ptr<const NativeRenderPass> fallback;
  SceneWorkKind kind() const noexcept override {return SceneWorkKind::kResolve;}
  size_t owned_bytes() const noexcept override {return sizeof(*this)+(fallback?fallback->owned_bytes():0);}
  bool Prewarm(std::string& error) const override {
    if (!source || !destination || !fallback) {error="MSAA resolve has no images or fallback";return false;}
    return fallback->Prewarm(error);
  }
  bool Encode(const SceneFrameExecution& execution,std::string& error) const override {
    return fallback->Encode(execution,error);
  }
  bool Accesses(std::vector<FrameTextureAccess>& out) const override {
    out.push_back({source,false});
    return fallback->Accesses(out);
  }
  bool Submit(id<MTLCommandBuffer>,std::string&);
};

class NativeComputePass final : public SceneFrameWork {
 public:
  NSString* label=nil;
  id<MTLComputePipelineState> pipeline=nil;
  NativePassInputs inputs;
  MTLSize grid{0,0,0},group{0,0,0};
  bool grid_is_threadgroups=false;
  SceneWorkKind kind() const noexcept override {return SceneWorkKind::kTemporal;}
  size_t owned_bytes() const noexcept override {return sizeof(*this)+inputs.owned_bytes();}
  bool Prewarm(std::string&) const override;
  bool Encode(const SceneFrameExecution&,std::string&) const override;
  bool Accesses(std::vector<FrameTextureAccess>& out) const override {inputs.Reads(out);return true;}
  bool Submit(id<MTLCommandBuffer>,std::string&);
};

class NativeBlitPass final : public SceneFrameWork {
 public:
  NSString* label=nil;
  enum class Operation { kTextureCopy,kUpload,kReadback,kBufferCopy,kFill };
  struct Copy {
    Operation operation{};
    id<MTLTexture> source_texture=nil,destination_texture=nil;
    id<MTLBuffer> source_buffer=nil,destination_buffer=nil;
    NSUInteger source_slice=0,source_level=0,destination_slice=0,destination_level=0;
    NSUInteger source_offset=0,destination_offset=0,row_bytes=0,image_bytes=0,buffer_bytes=0;
    MTLOrigin source_origin{},destination_origin{};
    MTLSize size{};
    MTLBlitOption options=MTLBlitOptionNone;
    uint8_t fill=0;
  };
  std::vector<Copy> copies;
  explicit NativeBlitPass(SceneWorkKind kind=SceneWorkKind::kResolve) : kind_(kind) {}
  void CopyTexture(id<MTLTexture>,NSUInteger,NSUInteger,MTLOrigin,MTLSize,id<MTLTexture>,NSUInteger,NSUInteger,MTLOrigin);
  void Upload(id<MTLBuffer>,NSUInteger,NSUInteger,NSUInteger,MTLSize,id<MTLTexture>,NSUInteger,NSUInteger,MTLOrigin,MTLBlitOption=MTLBlitOptionNone);
  void Readback(id<MTLTexture>,NSUInteger,NSUInteger,MTLOrigin,MTLSize,id<MTLBuffer>,NSUInteger,NSUInteger,NSUInteger,MTLBlitOption=MTLBlitOptionNone);
  void CopyBuffer(id<MTLBuffer>,NSUInteger,id<MTLBuffer>,NSUInteger,NSUInteger);
  void Fill(id<MTLBuffer>,NSRange,uint8_t);
  SceneWorkKind kind() const noexcept override {return kind_;}
  size_t owned_bytes() const noexcept override {return sizeof(*this)+copies.capacity()*sizeof(Copy);}
  bool Prewarm(std::string&) const override;
  bool Encode(const SceneFrameExecution&,std::string&) const override;
  bool Accesses(std::vector<FrameTextureAccess>& out) const override {
    for (const auto& c:copies) {
      if (c.source_texture) out.push_back({c.source_texture,false});
      if (c.destination_texture) out.push_back({c.destination_texture,false});
    }
    return true;
  }
  bool Submit(id<MTLCommandBuffer>,std::string&);
 private:
  SceneWorkKind kind_;
};
}  // namespace rex::graphics::gta4_metal
