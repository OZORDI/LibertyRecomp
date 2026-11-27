#import <Metal/Metal.h>
#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../glue/rexglue-sdk-main/src/graphics/gta4_metal/scene_texture_versions.h"
#include "../../glue/rexglue-sdk-main/src/graphics/gta4_metal/resources.h"

using namespace rex::graphics::gta4_metal;
namespace scene = rex::graphics::gta4_native::scene;

static id<MTLTexture> Texture(id<MTLDevice> device, uint8_t value) {
  auto descriptor = [[MTLTextureDescriptor alloc] init];
  descriptor.textureType = MTLTextureType2DArray;
  descriptor.pixelFormat = MTLPixelFormatRGBA8Unorm;
  descriptor.width = descriptor.height = 4;
  descriptor.arrayLength = 2;
  descriptor.mipmapLevelCount = 3;
  descriptor.storageMode = MTLStorageModeShared;
  descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
  auto texture = [device newTextureWithDescriptor:descriptor];
  assert(texture);
  for (NSUInteger slice = 0; slice < 2; ++slice) for (NSUInteger level = 0; level < 3; ++level) {
    const NSUInteger width = 4 >> level, height = 4 >> level;
    std::vector<uint8_t> bytes(width * height * 4, value);
    [texture replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:level slice:slice
        withBytes:bytes.data() bytesPerRow:width * 4 bytesPerImage:bytes.size()];
  }
  return texture;
}

static void Copy(id<MTLCommandBuffer> commands, id<MTLTexture> source, id<MTLTexture> destination) {
  auto blit = [commands blitCommandEncoder];
  assert(blit);
  for (NSUInteger slice = 0; slice < 2; ++slice) for (NSUInteger level = 0; level < 3; ++level) {
    const NSUInteger width = 4 >> level, height = 4 >> level;
    [blit copyFromTexture:source sourceSlice:slice sourceLevel:level
        sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
        toTexture:destination destinationSlice:slice destinationLevel:level
        destinationOrigin:MTLOriginMake(0, 0, 0)];
  }
  [blit endEncoding];
}

static id<MTLBuffer> Read(id<MTLCommandBuffer> commands, id<MTLTexture> source) {
  auto buffer = [commands.device newBufferWithLength:3584 options:MTLResourceStorageModeShared];
  assert(buffer);
  auto blit = [commands blitCommandEncoder];
  NSUInteger offset = 0;
  for (NSUInteger slice = 0; slice < 2; ++slice) for (NSUInteger level = 0; level < 3; ++level) {
    const NSUInteger width = 4 >> level, height = 4 >> level;
    [blit copyFromTexture:source sourceSlice:slice sourceLevel:level
        sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(width, height, 1)
        toBuffer:buffer destinationOffset:offset destinationBytesPerRow:256
        destinationBytesPerImage:256 * height];
    offset += 256 * height;
  }
  assert(offset == buffer.length);
  [blit endEncoding];
  return buffer;
}

static void Check(id<MTLBuffer> buffer, uint8_t expected) {
  auto* bytes = static_cast<const uint8_t*>(buffer.contents);
  size_t offset = 0;
  for (NSUInteger slice = 0; slice < 2; ++slice) for (NSUInteger level = 0; level < 3; ++level) {
    const NSUInteger width = 4 >> level, height = 4 >> level;
    for (NSUInteger row = 0; row < height; ++row)
      for (NSUInteger byte = 0; byte < width * 4; ++byte)
        assert(bytes[offset + row * 256 + byte] == expected);
    offset += 256 * height;
  }
}

static void DepthAndStencilVersions(id<MTLCommandQueue> queue) {
  auto descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
      width:4 height:4 mipmapped:NO];
  descriptor.storageMode = MTLStorageModePrivate;
  descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
  auto attachment = [queue.device newTextureWithDescriptor:descriptor];
  assert(attachment);
  auto commands = [queue commandBuffer];
  const auto clear = [&](double depth, uint32_t stencil) {
    auto pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.depthAttachment.texture = pass.stencilAttachment.texture = attachment;
    pass.depthAttachment.loadAction = pass.stencilAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = pass.stencilAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = depth;
    pass.stencilAttachment.clearStencil = stencil;
    auto encoder = [commands renderCommandEncoderWithDescriptor:pass];
    assert(encoder);
    [encoder endEncoding];
  };
  clear(0.25, 7);
  TextureResource resource;
  resource.image = attachment; resource.generation = 1; resource.content_serial = 1;
  resource.gpu_produced = resource.storage_initialized = true;
  auto source = DescribeSceneTextureSource(0x2000, resource, attachment);
  assert(source);
  SceneTextureVersions versions;
  auto budget = std::make_shared<scene::Budget>(33554432);
  auto first = versions.Freeze(commands, 1, *source, budget, [] {});
  if (!first) std::fprintf(stderr, "depth freeze failure=%u format=%lu type=%lu samples=%lu storage=%lu hazard=%lu allocated=%lu\n",
      unsigned(first.failure), static_cast<unsigned long>(attachment.pixelFormat),
      static_cast<unsigned long>(attachment.textureType), static_cast<unsigned long>(attachment.sampleCount),
      static_cast<unsigned long>(attachment.storageMode), static_cast<unsigned long>(attachment.hazardTrackingMode),
      static_cast<unsigned long>(attachment.allocatedSize));
  assert(first);
  clear(0.75, 9);
  source->content = 2;
  auto second = versions.Freeze(commands, 1, *source, budget, [] {});
  assert(second);
  const auto read = [&](id<MTLTexture> image, MTLBlitOption options) {
    auto buffer = [queue.device newBufferWithLength:1024 options:MTLResourceStorageModeShared];
    auto blit = [commands blitCommandEncoder];
    assert(buffer && blit);
    [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
        sourceSize:MTLSizeMake(4, 4, 1) toBuffer:buffer destinationOffset:0
        destinationBytesPerRow:256 destinationBytesPerImage:1024 options:options];
    [blit endEncoding];
    return buffer;
  };
  auto first_depth = read(first.version->image, MTLBlitOptionDepthFromDepthStencil);
  auto first_stencil = read(first.version->image, MTLBlitOptionStencilFromDepthStencil);
  auto second_depth = read(second.version->image, MTLBlitOptionDepthFromDepthStencil);
  auto second_stencil = read(second.version->image, MTLBlitOptionStencilFromDepthStencil);
  [commands commit]; [commands waitUntilCompleted];
  assert(commands.status == MTLCommandBufferStatusCompleted);
  for (size_t row = 0; row < 4; ++row) for (size_t column = 0; column < 4; ++column) {
    float before = 0, after = 0;
    std::memcpy(&before, static_cast<const uint8_t*>(first_depth.contents) + row * 256 + column * sizeof(float), sizeof(float));
    std::memcpy(&after, static_cast<const uint8_t*>(second_depth.contents) + row * 256 + column * sizeof(float), sizeof(float));
    assert(before == 0.25f && after == 0.75f);
    assert(static_cast<const uint8_t*>(first_stencil.contents)[row * 256 + column] == 7);
    assert(static_cast<const uint8_t*>(second_stencil.contents)[row * 256 + column] == 9);
  }
}

int main() {
  @autoreleasepool {
    auto device = MTLCreateSystemDefaultDevice();
    if (!device) { std::fputs("Metal device unavailable\n", stderr); return 77; }
    auto queue = [device newCommandQueue];
    auto commands = [queue commandBuffer];
    auto original = Texture(device, 21);
    auto replacement = Texture(device, 42);
    TextureResource described;
    described.image = original; described.generation = 11; described.content_serial = 9;
    described.gpu_produced = true;
    described.subresource_writes.emplace(4294967297, 9);
    described.initialized_subresources.push_back(8589934593);
    auto subset = [original newTextureViewWithPixelFormat:original.pixelFormat
        textureType:MTLTextureType2DArray levels:NSMakeRange(1, 2) slices:NSMakeRange(1, 1)];
    assert(subset);
    auto described_subset = DescribeSceneTextureSource(0x1000, described, subset);
    assert(described_subset && described_subset->complete_contents && described_subset->subresource_revision == 9);
    assert(!DescribeSceneTextureSource(0x1000, described, original));
    assert(!DescribeSceneTextureSource(0x1000, described, replacement));
    described.storage_initialized = true;
    assert(DescribeSceneTextureSource(0x1000, described, original));
    SceneTextureVersions versions;
    auto budget = std::make_shared<scene::Budget>(33554432);
    SceneTextureSource source;
    source.image = original; source.storage = original;
    source.generation = 1; source.content = 1; source.complete_contents = true;
    uint32_t boundaries = 0;
    const auto end = [&] { ++boundaries; };
    auto first = versions.Freeze(commands, 1, source, budget, end);
    assert(first && first.version->image != original);
    auto unchanged = versions.Freeze(commands, 1, source, budget, end);
    assert(unchanged && unchanged.version == first.version && boundaries == 1);
    Copy(commands, replacement, original);
    source.content = 2;
    auto second = versions.Freeze(commands, 1, source, budget, end);
    assert(second && second.version != first.version && boundaries == 2);
    auto first_bytes = Read(commands, first.version->image);
    auto second_bytes = Read(commands, second.version->image);
    assert(versions.statistics().created == 2 && versions.statistics().reused == 1);

    source.content = 3;
    auto exhausted = versions.Freeze(commands, 1, source, std::make_shared<scene::Budget>(0), end);
    assert(!exhausted && exhausted.failure == SceneTextureFreezeFailure::kMemoryBudget && boundaries == 2);
    source.complete_contents = false;
    auto undefined = versions.Freeze(commands, 1, source, budget, end);
    assert(!undefined && undefined.failure == SceneTextureFreezeFailure::kUninitialized && boundaries == 2);
    source.complete_contents = true;
    SceneTextureVersions bounded_work(1, 1);
    auto excess_work = bounded_work.Freeze(commands, 1, source, budget, end);
    assert(!excess_work && excess_work.failure == SceneTextureFreezeFailure::kWorkBudget);

    auto complete = first.version->completion;
    first.version.reset(); unchanged.version.reset(); second.version.reset(); versions.Clear();
    source = {}; original = nil; replacement = nil;
    assert(budget->live() && complete->completion.load() == scene::Completion::kEncoded);
    [commands commit]; [commands waitUntilCompleted];
    assert(commands.status == MTLCommandBufferStatusCompleted);
    assert(complete->completion.load() == scene::Completion::kCompleted);
    Check(first_bytes, 21); Check(second_bytes, 42);
    // Completion handler ownership is released with the completed command.
    commands = nil;
    DepthAndStencilVersions(queue);
    std::puts("scene texture versions: GPU mutation, mip/layer and depth/stencil copies, reuse, bounded admission and in-flight retention passed");
  }
}
