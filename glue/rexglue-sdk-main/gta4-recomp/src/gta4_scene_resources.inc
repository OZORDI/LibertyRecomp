// Included by gta4_native_hooks.cpp after its private helpers and scene scopes.
// Every original function remains authoritative for guest side effects.

#include <rex/graphics/pipeline/texture/info.h>
#include <rex/graphics/pipeline/texture/util.h>
#include "../../src/graphics/gta4_native/native_buffer_metadata.h"

namespace gta4::scene_resources {
namespace {
scene::AllocationStamp Stamp(const scene::AllocationRegistry::Version& record) {
  if (!record) return {};
  return {record->address, record->size, record->physical_address, 0,
          record->generation, record->content};
}
uint32_t SnapshotWord(std::span<const uint8_t> bytes, size_t offset) {
  uint32_t value;
  std::memcpy(&value, bytes.data() + offset, sizeof(value));
  return __builtin_bswap32(value);
}
scene::BufferAllocationStamps BufferStamps(uint8_t* base, uint32_t handle) {
  scene::BufferAllocationStamps result;
  if (!handle || !scene_host::Readable(base, handle, 32)) return result;
  result.header = Stamp(Allocations().Find(handle, 32));
  auto metadata = rex::graphics::gta4_native::DecodeNativeBufferMetadata(
      LoadU32(base, handle), LoadU32(base, handle + 24), LoadU32(base, handle + 28));
  if (metadata && !metadata->guest_locked && metadata->HasValidPayload(UINT32_MAX))
    result.payload = Stamp(Allocations().Find(metadata->guest_address, metadata->guest_size));
  return result;
}
scene::TextureAllocationStamps TextureStamps(uint32_t handle, const std::array<uint32_t, 6>& words) {
  scene::TextureAllocationStamps stamps{};
  if (!handle) return stamps;
  stamps.header = Stamp(Allocations().Find(handle, 52));
  const auto fetch = std::bit_cast<rex::graphics::xenos::xe_gpu_texture_fetch_t>(words);
  using namespace rex::graphics;
  if (fetch.type != xenos::FetchConstantType::kTexture ||
      !FormatInfo::Get(fetch.format)->bytes_per_block() ||
      (fetch.dimension == xenos::DataDimension::kCube && (fetch.size_2d.stack_depth != 5 || fetch.stacked)) ||
      ((fetch.dimension == xenos::DataDimension::k1D || fetch.dimension == xenos::DataDimension::k3D) && fetch.stacked) ||
      (fetch.mip_min_level && (!fetch.mip_address ||
        (fetch.base_address && fetch.base_address != fetch.mip_address)))) return stamps;
  TextureInfo info{};
  if (!TextureInfo::Prepare(fetch, &info)) return stamps;
  const auto layout = texture_util::GetGuestTextureLayout(info.dimension, info.pitch >> 5,
      info.width + 1, info.height + 1, info.depth + 1, info.is_tiled, info.format,
      info.has_packed_mips, info.memory.base_address != 0, info.mip_max_level);
  // TranslatePhysical masks the GPU fetch address to physical RAM. This is
  // physical-to-physical normalization, not a guessed guest virtual alias.
  if (info.memory.base_address && layout.base.level_data_extent_bytes)
    stamps.base = Stamp(Allocations().FindPhysical(info.memory.base_address & 0x1FFFFFFFu,
        layout.base.level_data_extent_bytes));
  if (info.memory.mip_address && layout.mips_total_extent_bytes)
    stamps.mips = Stamp(Allocations().FindPhysical(info.memory.mip_address & 0x1FFFFFFFu,
        layout.mips_total_extent_bytes));
  return stamps;
}
}  // namespace

// The caller holds the read transaction through synchronous source capture.
void CaptureInputAllocations(uint8_t* base, scene::Input& input, const ReadTransaction& transaction) {
  auto& output = input.context.allocations;
  for (size_t i = 0; i < output.vertices.size(); ++i)
    output.vertices[i] = BufferStamps(base, input.geometry.streams[i].handle);
  output.indices = BufferStamps(base, input.geometry.indices);
  // Texture allocation identity depends only on the published material's
  // bindings and the allocation registry. Placements sharing that material
  // resolve its texture footprints once per registry revision.
  struct Published {
    std::weak_ptr<const scene::TextureBindings> bindings;
    uint64_t revision = 0;
    decltype(scene::BoundAllocations::textures) stamps;
  };
  if (!input.material.textures) {
    output.textures = {};
    return;
  }
  thread_local std::array<Published, 32> cache;
  const uint64_t revision = transaction.revision();
  const auto address = reinterpret_cast<uintptr_t>(input.material.textures.get());
  auto& entry = cache[(address / alignof(scene::TextureBindings)) % cache.size()];
  const bool cacheable = revision && revision != UINT64_MAX;
  if (cacheable && entry.revision == revision && entry.bindings.lock() == input.material.textures) {
    output.textures = entry.stamps;
    return;
  }
  for (size_t i = 0; i < output.textures.size(); ++i) {
    const auto& texture = input.material.Bindings()[i];
    output.textures[i] = TextureStamps(texture.handle, texture.fetch);
  }
  if (cacheable) {
    entry.bindings = input.material.textures;
    entry.revision = revision;
    entry.stamps = output.textures;
  }

}

void CaptureBoundAllocations(uint8_t* base, std::span<const uint8_t> device_snapshot,
                             scene::BoundAllocations& output) {
  output = {};
  if (!scene::UsesSceneBackend() || device_snapshot.size() < kGuestDeviceSize) return;
  auto read = Allocations().Acquire();
  for (size_t i = 0; i < output.vertices.size(); ++i)
    output.vertices[i] = BufferStamps(base, SnapshotWord(device_snapshot, kStreamBufferBase + i * sizeof(uint32_t)));
  output.indices = BufferStamps(base, SnapshotWord(device_snapshot, kIndexBufferOffset));
  for (size_t i = 0; i < output.textures.size(); ++i) {
    const uint32_t handle = SnapshotWord(device_snapshot, kTextureHandleBase + i * sizeof(uint32_t));
    if (!handle) continue;
    std::array<uint32_t, 6> words;
    for (size_t j = 0; j < words.size(); ++j)
      words[j] = SnapshotWord(device_snapshot, kTextureFetchBase + i * sizeof(words) + j * sizeof(uint32_t));
    output.textures[i] = TextureStamps(handle, words);
  }
}

void RefreshBoundAllocations() {
  if (!scene::UsesSceneBackend()) return;
  const ReadTransaction transaction;
  auto& context = scene::current;
  context.allocations = {};
  auto* kernel = REX_KERNEL_STATE();
  auto* memory = kernel ? kernel->memory() : nullptr;
  auto* base = memory ? memory->virtual_membase() : nullptr;
  if (!scene_host::Readable(base, context.device, kGuestDeviceSize)) return;
  CaptureBoundAllocations(base, {base + context.device, kGuestDeviceSize}, context.allocations);
}
}  // namespace gta4::scene_resources

namespace scene_resource_hooks {
void ReleaseDirectResource(uint8_t* base, uint32_t resource) {
  if (!IsNativeMode() || !resource || !scene_host::Readable(base, resource, sizeof(uint32_t))) return;
  // Generated VB/IB and texture teardown only call D3DResource_Release when
  // this bit is set. Its clear branch frees through the title allocator.
  if (LoadU32(base, resource) & 0x100000u) return;
  {
    std::lock_guard lock(g_native_resource_lock_mutex);
    g_native_resource_locks.erase(resource);
  }
  ReleaseResourceCommand command;
  command.resource = resource;
  SubmitNativeCommand(command);
}
}  // namespace scene_resource_hooks

extern "C" void sub_82651798(PPCContext& ctx, uint8_t* base) {
  // generated .44: r3 is the allocation; TLS allocator virtual +12 receives it
  // in r4. The caller's r4 alignment argument is not part of the free contract.
  gta4::scene_resources::FreeCall retirement(ctx.r3.u32,
      rex::graphics::gta4_native::scene::UsesSceneBackend(), gta4::scene_resources::PhysicalMapping);
  __imp__sub_82651798(ctx, base);
}

extern "C" void sub_828BEB08(PPCContext& ctx, uint8_t* base) {
  // generated .65: r3 points to the resource-pointer slot, not the resource.
  // Invalidate before the original may free backing and header allocations.
  if (scene_host::Readable(base, ctx.r3.u32, sizeof(uint32_t)))
    scene_resource_hooks::ReleaseDirectResource(base, LoadU32(base, ctx.r3.u32));
  __imp__sub_828BEB08(ctx, base);
}

extern "C" void sub_828ED118(PPCContext& ctx, uint8_t* base) {
  // generated .66: resource wrapper +28; base destructor also releases +16/+24.
  constexpr uint32_t offset = 28;
  if (scene_host::Readable(base, ctx.r3.u32, offset + sizeof(uint32_t)))
    scene_resource_hooks::ReleaseDirectResource(base, LoadU32(base, ctx.r3.u32 + offset));
  __imp__sub_828ED118(ctx, base);
}

extern "C" void sub_82902018(PPCContext& ctx, uint8_t* base) {
  // generated .67: resource wrapper +12; base destructor frees data at +8.
  constexpr uint32_t offset = 12;
  if (scene_host::Readable(base, ctx.r3.u32, offset + sizeof(uint32_t)))
    scene_resource_hooks::ReleaseDirectResource(base, LoadU32(base, ctx.r3.u32 + offset));
  __imp__sub_82902018(ctx, base);
}

#include "gta4_scene_skin.inc"

extern "C" void sub_828E57B0(PPCContext& ctx, uint8_t* base) {
  scene_host::Scope geometry(scene_host::Scope::Kind::kGeometry, ctx, base);
  if (rex::graphics::gta4_native::scene::UsesSceneBackend())
    rex::graphics::gta4_native::scene::current.kind =
        rex::graphics::gta4_native::scene::GeometryKind::kPosed;
  gta4::scene_resources::PaletteScope palette(ctx.r3.u32, ctx.r4.u32);
  if (rex::graphics::gta4_native::scene::UsesSceneBackend()) scene_skin::Draw(ctx, base);
  else __imp__sub_828E57B0(ctx, base);
}

extern "C" void sub_828BFE48(PPCContext& ctx, uint8_t* base) {
  using namespace gta4::scene_resources;
  if (current_palette) {
    // sub_828E57B0 copies geometry-remapped 48-byte records to its stack,
    // then calls here with c64 and three float4 registers per remap entry.
    current_palette->valid = false;
    const uint32_t count = ctx.r5.u32;
    if (count && count <= kPaletteMaximumRegisters) {
      const size_t bytes = size_t(count) * kPaletteRegisterBytes;
      if (scene_host::Readable(base, ctx.r4.u32, bytes))
        CapturePalette(ctx.r3.u32, count, {base + ctx.r4.u32, bytes});
    }
  }
  __imp__sub_828BFE48(ctx, base);
  gta4::scene_producer::FilteredMaterialScope::ParametersChanged();
}
