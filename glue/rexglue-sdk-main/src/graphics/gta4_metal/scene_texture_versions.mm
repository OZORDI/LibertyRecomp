#include "scene_native_pass.h"
#include "scene_texture_versions.h"
#include "resources.h"
#include <TargetConditionals.h>

#include <algorithm>
#include <limits>
#include <new>

namespace rex::graphics::gta4_metal {
namespace scene = gta4_native::scene;
namespace {
bool StencilOnly(MTLPixelFormat format) {
  if (format == MTLPixelFormatX32_Stencil8) return true;
#if TARGET_OS_OSX || TARGET_OS_MACCATALYST
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  return format == MTLPixelFormatX24_Stencil8;
#pragma clang diagnostic pop
#else
  return false;
#endif
}
NSUInteger SliceCount(id<MTLTexture> image) {
  switch (image.textureType) {
    case MTLTextureType1D:
    case MTLTextureType2D:
    case MTLTextureType3D: return 1;
    case MTLTextureType1DArray:
    case MTLTextureType2DArray: return image.arrayLength;
    case MTLTextureTypeCube: return 6;
    case MTLTextureTypeCubeArray:
      return image.arrayLength <= std::numeric_limits<NSUInteger>::max() / 6
          ? image.arrayLength * 6 : 0;
    default: return 0;
  }
}
bool SameSource(const FrozenSceneTexture& version, const SceneTextureSource& source) {
  return version.source_image == source.image && version.source_storage == source.storage &&
      version.identity.host_version == source.generation &&
      version.identity.content_version == source.content &&
      version.subresource_revision == source.subresource_revision &&
      version.alias_generation == source.alias_generation && version.alias_content == source.alias_content &&
      version.producer == source.producer;
}
}  // namespace

std::optional<SceneTextureSource> DescribeSceneTextureSource(uint32_t handle,
    const TextureResource& resource, id<MTLTexture> sampled_view,
    std::shared_ptr<const scene::Submission> producer, size_t maximum_subresources) {
  if (!resource.image || !sampled_view || !resource.generation ||
      (!resource.gpu_produced && !resource.packed_alias)) return std::nullopt;
  NSUInteger first_level = 0, first_slice = 0;
  auto parent = sampled_view;
  size_t nesting = 0;
  while (parent != resource.image) {
    if (!parent.parentTexture || ++nesting > 8 ||
        parent.parentRelativeLevel > NSUIntegerMax - first_level ||
        parent.parentRelativeSlice > NSUIntegerMax - first_slice) return std::nullopt;
    first_level += parent.parentRelativeLevel;
    first_slice += parent.parentRelativeSlice;
    parent = parent.parentTexture;
  }
  if (first_level >= resource.image.mipmapLevelCount ||
      sampled_view.mipmapLevelCount > resource.image.mipmapLevelCount - first_level) return std::nullopt;
  SceneTextureSource result;
  result.image = sampled_view; result.storage = resource.image; result.guest_handle = handle;
  result.generation = resource.generation; result.content = resource.content_serial;
  result.alias_generation = resource.packed_source_generation;
  result.alias_content = resource.packed_source_serial;
  result.producer = std::move(producer);
  const bool volume = sampled_view.textureType == MTLTextureType3D;
  const auto slices = SliceCount(sampled_view);
  const auto parent_slices = SliceCount(resource.image);
  if (!slices || !parent_slices || (!volume &&
      (first_slice >= parent_slices || slices > parent_slices - first_slice)) ||
      (volume && first_slice)) return std::nullopt;
  size_t visited = 0;
  NSUInteger depth = sampled_view.depth;
  for (NSUInteger level = 0; level < sampled_view.mipmapLevelCount; ++level) {
    const auto planes = volume ? depth : slices;
    if (planes > maximum_subresources - visited) return std::nullopt;
    visited += planes;
    for (NSUInteger plane = 0; plane < planes; ++plane) {
      if (first_level + level > UINT32_MAX || first_slice + plane > UINT32_MAX) return std::nullopt;
      const auto key = (uint64_t(first_level + level) << 32) | uint64_t(first_slice + plane);
      const auto written = resource.subresource_writes.find(key);
      if (written != resource.subresource_writes.end())
        result.subresource_revision = std::max(result.subresource_revision, written->second);
      else if (!resource.storage_initialized &&
          std::find(resource.initialized_subresources.begin(), resource.initialized_subresources.end(), key) ==
              resource.initialized_subresources.end()) return std::nullopt;
    }
    depth = std::max(NSUInteger(1), depth / 2);
  }
  result.complete_contents = true;
  return result;
}

SceneTextureFreezeResult SceneTextureVersions::Freeze(id<MTLCommandBuffer> commands,
    uint64_t submission_serial, const SceneTextureSource& source,
    const std::shared_ptr<scene::Budget>& budget, const std::function<void()>& end_render) {
  using Failure = SceneTextureFreezeFailure;
  ++stats_.attempted;
  const auto reject = [](Failure failure) { return SceneTextureFreezeResult{{}, failure}; };
  if (!source.image || !source.storage || !source.generation || !budget)
    return reject(Failure::kSource);
  if (!source.complete_contents) return reject(Failure::kUninitialized);
  if (!commands || !commands.commandQueue || !submission_serial ||
      commands.status >= MTLCommandBufferStatusCommitted || source.image.device != commands.device)
    return reject(Failure::kCommandBuffer);
  if (queue_ && queue_ != commands.commandQueue) return reject(Failure::kOrdering);
  if (source.producer && source.producer->completion.load(std::memory_order_acquire) == scene::Completion::kFailed)
    return reject(Failure::kOrdering);
  if (source.producer && source.producer->serial > submission_serial) return reject(Failure::kOrdering);
  const NSUInteger slices = SliceCount(source.image);
  const NSUInteger levels = source.image.mipmapLevelCount;
  if (!slices || !levels || !source.image.width || !source.image.height || !source.image.depth ||
      source.image.sampleCount != 1 || source.image.framebufferOnly ||
      source.image.storageMode == MTLStorageModeMemoryless ||
      source.image.hazardTrackingMode == MTLHazardTrackingModeUntracked ||
      StencilOnly(source.image.pixelFormat))
    return reject(Failure::kTextureType);
  if (slices > maximum_copy_operations_ || levels > maximum_copy_operations_ / slices)
    return reject(Failure::kWorkBudget);

  std::erase_if(versions_, [](const auto& value) { return value.expired(); });
  for (const auto& weak : versions_) {
    auto version = weak.lock();
    const auto completion = version ? version->completion->completion.load(std::memory_order_acquire)
                                    : scene::Completion::kFailed;
    if (version && SameSource(*version, source) && completion != scene::Completion::kFailed &&
        (completion == scene::Completion::kCompleted || version->copy_commands == commands ||
         version->copy_commands.status >= MTLCommandBufferStatusCommitted)) {
      ++stats_.reused;
      return {std::move(version), Failure::kNone};
    }
  }
  if (versions_.size() >= maximum_versions_ || next_version_ == UINT64_MAX)
    return reject(Failure::kWorkBudget);
  if (!end_render) return reject(Failure::kOrdering);

  @autoreleasepool {
    auto descriptor = [[MTLTextureDescriptor alloc] init];
    descriptor.textureType = source.image.textureType;
    descriptor.pixelFormat = source.image.pixelFormat;
    descriptor.width = source.image.width;
    descriptor.height = source.image.height;
    descriptor.depth = source.image.depth;
    descriptor.arrayLength = source.image.arrayLength;
    descriptor.mipmapLevelCount = levels;
    descriptor.sampleCount = 1;
    descriptor.storageMode = MTLStorageModePrivate;
    descriptor.hazardTrackingMode = MTLHazardTrackingModeTracked;
    descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    // Standalone depth/stencil images can include plane/page padding absent
    // from the heap estimate. Reserve at least the already observed source
    // allocation before creating the copy; the actual result is checked below.
    // A view may conservatively reserve its whole parent allocation.
    const size_t allocation = std::max<size_t>(
        [commands.device heapTextureSizeAndAlignWithDescriptor:descriptor].size,
        source.storage.allocatedSize);
    constexpr size_t metadata = sizeof(FrozenSceneTexture) + sizeof(scene::Submission);
    if (!allocation || allocation > SIZE_MAX - metadata) return reject(Failure::kMemoryBudget);
    try {
      auto charge = budget->Acquire(allocation + metadata);
      if (!charge) return reject(Failure::kMemoryBudget);
      auto version = std::make_shared<FrozenSceneTexture>();
      version->completion = std::make_shared<scene::Submission>();
      version->storage = [commands.device newTextureWithDescriptor:descriptor];
      if (!version->storage || version->storage.allocatedSize > allocation) return reject(Failure::kAllocation);
      version->storage.label = @"Liberty immutable scene texture version";
      version->image = version->storage;
      const auto swizzle = source.image.swizzle;
      if (swizzle.red != MTLTextureSwizzleRed || swizzle.green != MTLTextureSwizzleGreen ||
          swizzle.blue != MTLTextureSwizzleBlue || swizzle.alpha != MTLTextureSwizzleAlpha) {
        version->image = [version->storage newTextureViewWithPixelFormat:descriptor.pixelFormat
            textureType:descriptor.textureType levels:NSMakeRange(0, levels)
            slices:NSMakeRange(0, slices) swizzle:swizzle];
        if (!version->image) return reject(Failure::kAllocation);
      }
      version->charge = std::move(charge);
      version->identity.kind = scene::ResourceKind::kTexture;
      version->identity.host_version = source.generation;
      version->identity.content_version = source.content;
      version->identity.owned_version = next_version_++;
      version->identity.guest_handle = source.guest_handle;
      version->source_image = source.image;
      version->source_storage = source.storage;
      version->copy_commands = commands;
      version->subresource_revision = source.subresource_revision;
      version->alias_generation = source.alias_generation;
      version->alias_content = source.alias_content;
      version->producer = source.producer;
      version->completion->serial = submission_serial;

      // Reserve the weak-cache slot before encoding, so allocation failure
      // cannot leave an untracked publication. No source mutation occurs here.
      versions_.reserve(std::min(maximum_versions_, versions_.size() + 1));
      end_render();
      NativeBlitPass work(SceneWorkKind::kResolve);std::string encode_error;

      work.label = @"Liberty freeze sampled scene input";
      NSUInteger width = source.image.width, height = source.image.height, depth = source.image.depth;
      for (NSUInteger level = 0; level < levels; ++level) {
        for (NSUInteger slice = 0; slice < slices; ++slice) {
          work.CopyTexture(source.image,slice,level,MTLOriginMake(0, 0, 0),MTLSizeMake(width, height, depth)
             ,version->storage,slice,level,MTLOriginMake(0, 0, 0));
        }
        width = std::max(NSUInteger(1), width / 2);
        height = std::max(NSUInteger(1), height / 2);
        depth = std::max(NSUInteger(1), depth / 2);
      }
      if (!work.Submit(commands,encode_error)) return reject(Failure::kEncoder);
      // The GPU's retained Objective-C resource must remain budgeted even when
      // every CPU packet/cache reference is released before completion.
      [commands addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        version->completion->completion.store(completed.status == MTLCommandBufferStatusCompleted
            ? scene::Completion::kCompleted : scene::Completion::kFailed, std::memory_order_release);
      }];
      queue_ = commands.commandQueue;
      versions_.push_back(version);
      ++stats_.created;
      stats_.allocated_bytes += version->storage.allocatedSize;
      stats_.copied_subresources += slices * levels;
      return {std::move(version), Failure::kNone};
    } catch (const std::bad_alloc&) {
      return reject(Failure::kAllocation);
    }
  }
}
}  // namespace rex::graphics::gta4_metal
