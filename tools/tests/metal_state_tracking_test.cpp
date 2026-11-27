#include <cassert>
#include <cstdio>
#include <thread>
#include "../../glue/rexglue-sdk-main/gta4-recomp/src/gta4_scene_raster.h"
#include <rex/memory/access_epoch.h>
#include "graphics/gta4_metal/guest_access_cache.h"

static void CheckStridedPermissionReuse() {
  using rex::graphics::gta4_metal::GuestAccessCache;
  using rex::memory::PageAccess;
  constexpr uint32_t count = 16;
  constexpr uint32_t queries = 160;
  const int heap = 0;
  // The old low-bit-only hash evicted every entry in a ring of buffers
  // separated by 256 pages (1 MiB with 4 KiB pages). Also exercise other
  // power-of-two strides, range lengths, base pages, and epoch values.
  for (uint32_t stride : {1u, 16u, 256u, 4096u, 65536u}) {
    for (uint32_t base : {0u, 1u, 31u, 255u, 4096u, 32768u}) {
      for (uint64_t epoch : {1ull, 17ull, 255ull, 256ull, 4095ull, 65536ull}) {
        for (uint32_t width : {0u, 1u, 15u, 255u}) {
          GuestAccessCache cache;
          uint32_t hits = 0;
          for (uint32_t i = 0; i < queries + count; ++i) {
            const auto index = i % count;
            const auto first = base + index * stride;
            const auto last = first + width;
            const auto expected = index % 2 ? PageAccess::kReadOnly : PageAccess::kReadWrite;
            PageAccess access{};
            if (cache.Find(&heap, epoch, first, last, access)) {
              assert(access == expected);
              if (i >= count) ++hits;
            } else {
              cache.Remember(&heap, epoch, epoch, first, last, expected);
            }
          }
          // Bounded caches may collide, but small aligned working sets must
          // retain useful reuse instead of deterministically missing every time.
          assert(hits >= queries / 2);
          if (stride <= 16) assert(hits == queries);
        }
      }
    }
  }
}

static void CheckSceneRaster() {
  using namespace rex::graphics::gta4_native::core;
  using G = gta4::scene_producer::RasterGroup;
  gta4::scene_producer::RasterInputs raster;
  std::array<uint8_t, kScissorBottomOffset + sizeof(uint32_t)> device{};
  struct Update { G group; size_t start, bytes; };
  constexpr Update changes[] = {
    {G::kSetup,kCullModePackedOffset,4}, {G::kAlpha,kAlphaTestFunctionPackedOffset,4},
    {G::kBlend,kBlendControlOffset,4}, {G::kBlend,kHardwareBlendPackedOffsets[0],4},
    {G::kBlend,kHardwareBlendPackedOffsets[1],12}, {G::kAlphaReference,kAlphaReferenceOffset,4},
    {G::kBlendConstants,kBlendConstantsOffset,16}, {G::kDepth,kDepthStencilPackedOffset,4},
    {G::kDepth,kDepthEnableOffset,8}, {G::kStencil,kBackStencilWriteMaskOffset-1,8},
    {G::kClip,kClipControlPackedOffset,4}, {G::kClipPlane,kClipPlane0Offset,16},
    {G::kBias,kDepthBiasOffset,16}, {G::kMask,kSampleMaskOffset,4},
    {G::kColor,kPackedColorWriteMaskOffset,4}, {G::kScissor,kPackedWindowOffset,12},
    {G::kScissor,kScissorEnableOffset,4}, {G::kScissor,kScissorLeftOffset,16},
    {G::kViewport,kViewportXOffset,24},
  };
  raster.Changed(device.data(), G::kAll);
  for (const auto& change : changes) {
    for(size_t i = 0; i < change.bytes; ++i) device[change.start+i] = uint8_t(255-i);
    const auto original = device;
    raster.Changed(device.data(), change.group);
    device.fill(0);
    auto actual = raster.Evaluated(), reference = DecodeFixedState(original);
    assert(std::bit_cast<uint32_t>(actual.alpha_reference) == std::bit_cast<uint32_t>(reference.alpha_reference));
    assert(!std::memcmp(actual.blend_constants.data(),reference.blend_constants.data(),sizeof(actual.blend_constants)));
    actual.alpha_reference = reference.alpha_reference = 0;
    actual.blend_constants = reference.blend_constants = {};
    assert(actual == reference);
    if(change.group == G::kScissor)
      for(size_t i=0;i<change.bytes;i+=sizeof(uint32_t))
        assert(raster.Word(change.start+i) == LoadGuestWord(original,change.start+i));
    device = original;
  }
}

int main() {
  CheckSceneRaster();
  CheckStridedPermissionReuse();
  using namespace rex::graphics::gta4_metal;
  using rex::memory::AccessEpoch;
  using rex::memory::PageAccess;
  AccessEpoch epoch, other;
  GuestAccessCache cache;
  PageAccess access{};
  const auto initial = epoch.Read();
  assert(initial && initial != other.Read());
  cache.Remember(&epoch, initial, initial, 1, 3, PageAccess::kReadWrite);
  assert(cache.Find(&epoch, initial, 1, 3, access) && access == PageAccess::kReadWrite);
  cache.Remember(&epoch, initial, initial, 257, 259, PageAccess::kReadOnly);
  assert(cache.Find(&epoch, initial, 1, 3, access) && access == PageAccess::kReadWrite);
  assert(cache.Find(&epoch, initial, 257, 259, access) && access == PageAccess::kReadOnly);
  assert(!cache.Find(&other, initial, 1, 3, access));
  assert(!cache.Find(&other, initial, 257, 259, access));
  assert(!cache.Find(&epoch, initial, 1, 4, access));
  assert(!cache.Find(&epoch, initial, 257, 260, access));
  {
    AccessEpoch::Change mutation(epoch);
    assert(!epoch.Read());
    assert(!cache.Find(&epoch, epoch.Read(), 1, 3, access));
    assert(!cache.Find(&epoch, epoch.Read(), 257, 259, access));
    { AccessEpoch::Change nested(epoch); assert(!epoch.Read()); }
    assert(!epoch.Read());
    cache.Remember(&epoch, initial, epoch.Read(), 7, 9, PageAccess::kReadWrite);
    assert(!cache.Find(&epoch, initial, 7, 9, access));
  }
  assert(epoch.Read() && epoch.Read() != initial);
  assert(!cache.Find(&epoch, epoch.Read(), 1, 3, access));
  assert(!cache.Find(&epoch, epoch.Read(), 257, 259, access));
  const auto before = epoch.Read();
  std::thread writer([&] { AccessEpoch::Change change(epoch); });
  writer.join();
  cache.Remember(&epoch, before, epoch.Read(), 1, 3, PageAccess::kReadWrite);
  assert(!cache.Find(&epoch, epoch.Read(), 1, 3, access));
  // Collision replacement must never turn a different page range into a hit.
  for (uint32_t page = 0; page < 4096; ++page) {
    cache.Remember(&epoch, epoch.Read(), epoch.Read(), page, page, PageAccess::kReadOnly);
    assert(cache.Find(&epoch, epoch.Read(), page, page, access));
    assert(access == PageAccess::kReadOnly);
  }
  for (uint32_t page = 4096; page < 8192; ++page)
    assert(!cache.Find(&epoch, epoch.Read(), page, page, access));

  std::puts("metal_state_tracking=passed");
}
