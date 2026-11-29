// Native scene source. Game-side state updates terminate here rather than in
// the Metal renderer's title-command dispatcher. Actual evaluated CPU fields
// remain visible to title code that reads them after a material/geometry call.
#include "gta4_scene_raster.h"

namespace gta4::scene_producer {
namespace scene = rex::graphics::gta4_native::scene;
using namespace rex::graphics::gta4_native;
namespace {
thread_local const ReplayGeometryScope* replay_geometry = nullptr;
thread_local const GeometryPass* executing_geometry = nullptr;
thread_local SelectedMaterialScope* selecting_material = nullptr;
thread_local FilteredMaterialScope* filtered_material = nullptr;
std::atomic<uint64_t> filtered_geometry{0}, audited_passes{0}, pass_mismatches{0};
std::atomic<uint64_t> selected_geometry{0}, posed_overlays{0};
const auto bank_budget = std::make_shared<scene::Budget>(64u << 20);
REXCVAR_DEFINE_BOOL(gta4_native_constant_dirty_masks, true, "GTA IV/Graphics",
                    "Reuse scene constant versions from the title's constant dirty groups");
REXCVAR_DEFINE_BOOL(gta4_native_constant_dirty_validate, false, "GTA IV/Diagnostics",
                    "Diagnostic-only byte check of the title's constant dirty groups; "
                    "compares complete banks while enabled");
// Float constants change in 64-byte groups (four registers). The title marks
// group g as bit 63-g of device word 0 (VS, 64 groups) or word 1 (PS, bits
// 63..8): generated .81 sub_82A42168/sub_82A42250 and NativeConstantDirtyLayout
// in gta4_native/graphics_system.cpp. Mark changes from the executed write range.
constexpr size_t kConstantGroupBytes = 64;
struct ConstantChanges {
  uint64_t* pending = nullptr;   // consumed groups; cleared once published
  uint64_t mask = ~uint64_t{0};  // groups that may differ from the last publication
  bool trusted = false;          // false: a snapshot bypassed the dirty groups
};
// Cached replay installs a constant snapshot without marking dirty groups
// (gta4_draw_snapshot.h ScopedReplayDrawState marks only the restore).
thread_local bool replayed_constants = false;
thread_local const char* constant_site = "pass";
struct ConstantSite {
  bool replayed; const char* site;
  ConstantSite(bool replay, const char* name) : replayed(replayed_constants), site(constant_site) {
    replayed_constants = replayed || replay; constant_site = name;
  }
  ~ConstantSite() { replayed_constants = replayed; constant_site = site; }
};
// All counters below are protected by source_mutex, like every bank.
struct DirtyValidation {
  uint64_t publishes = 0, clean = 0, changed = 0, dirty_unchanged = 0, msb_violations = 0,
           lsb_violations = 0;
};
std::array<std::array<DirtyValidation, 2>, 2> dirty_validation{};  // [stage][trusted]
uint64_t dirty_violation_logs = 0;
struct ConstantReuse {
  uint64_t clean = 0, compared = 0, partial = 0, full_compares = 0, full_versions = 0;
} constant_reuse;
struct ParameterBank {
  std::vector<uint8_t> guest;
  std::shared_ptr<const scene::Bytes> version;
  const uint64_t* owner = nullptr;  // pending word covering every change since `version`
  std::shared_ptr<const scene::Bytes> Publish(std::span<const uint8_t> bytes,
                                              ConstantChanges changes = {}) {
    const size_t groups = bytes.size() / kConstantGroupBytes;
    const bool tracked = version && guest.size() == bytes.size() && changes.pending &&
                         owner == changes.pending && groups && groups <= 64 &&
                         bytes.size() % kConstantGroupBytes == 0;
    const uint64_t relevant = tracked ? ~uint64_t{0} << (64 - groups) : 0;
    const uint64_t dirty = changes.mask & relevant;
    const bool validate = REXCVAR_GET(gta4_native_constant_dirty_validate);
    if (tracked && validate) Validate(bytes, dirty, groups, changes.trusted);
    auto result = tracked && changes.trusted && !validate && dirty != relevant &&
                          REXCVAR_GET(gta4_native_constant_dirty_masks)
                      ? PublishGroups(bytes, dirty)
                      : PublishAll(bytes);
    if (result) {
      if (changes.pending) *changes.pending = 0;
      owner = changes.pending;
    }
    return result;
  }
  std::shared_ptr<const scene::Bytes> PublishAll(std::span<const uint8_t> bytes) {
    ++constant_reuse.full_compares;
    if (version && guest.size() == bytes.size() && !std::memcmp(guest.data(), bytes.data(), bytes.size()))
      return version;
    auto lease = bank_budget->Acquire(sizeof(scene::Bytes) + bytes.size());
    if (!lease) return {};
    auto owned = std::make_shared<scene::Bytes>();
    owned->charge = std::move(lease);
    owned->values.resize(bytes.size());
    core::CopyGuestWordsToHost(owned->values.data(), bytes.data(), bytes.size());
    guest.assign(bytes.begin(), bytes.end());
    version = std::move(owned);
    ++constant_reuse.full_versions;
    return version;
  }
  // Only marked groups can differ from `guest`; derive the next version from
  // the previous one and convert just the groups whose bytes changed.
  std::shared_ptr<const scene::Bytes> PublishGroups(std::span<const uint8_t> bytes, uint64_t dirty) {
    if (!dirty) { ++constant_reuse.clean; return version; }
    const auto bit = [](size_t group) { return (uint64_t{1} << 63) >> group; };
    const auto differs = [&](size_t at) {
      return std::memcmp(guest.data() + at, bytes.data() + at, kConstantGroupBytes) != 0;
    };
    while (dirty && !differs(size_t(std::countl_zero(dirty)) * kConstantGroupBytes))
      dirty &= ~bit(size_t(std::countl_zero(dirty)));
    if (!dirty) { ++constant_reuse.compared; return version; }
    auto lease = bank_budget->Acquire(sizeof(scene::Bytes) + bytes.size());
    if (!lease) return {};
    auto owned = std::make_shared<scene::Bytes>();
    owned->charge = std::move(lease);
    owned->values = version->values;
    for (bool first = true; dirty; first = false) {
      const size_t group = size_t(std::countl_zero(dirty));
      const size_t at = group * kConstantGroupBytes;
      if (first || differs(at)) {
        std::memcpy(guest.data() + at, bytes.data() + at, kConstantGroupBytes);
        core::CopyGuestWordsToHost(owned->values.data() + at, bytes.data() + at, kConstantGroupBytes);
      }
      dirty &= ~bit(group);
    }
    version = std::move(owned);
    ++constant_reuse.partial;
    return version;
  }
  void Validate(std::span<const uint8_t> bytes, uint64_t dirty, size_t groups, bool trusted) {
    const size_t stage = groups == 64 ? 0 : 1;
    auto& counts = dirty_validation[stage][trusted];
    ++counts.publishes;
    counts.clean += !dirty;
    for (size_t group = 0; group < groups; ++group) {
      const size_t at = group * kConstantGroupBytes;
      const bool changed = std::memcmp(guest.data() + at, bytes.data() + at, kConstantGroupBytes) != 0;
      const bool msb = (dirty << group) >> 63;
      const bool lsb = (dirty >> (64 - groups + group)) & 1;
      counts.changed += changed;
      counts.dirty_unchanged += msb && !changed;
      counts.lsb_violations += changed && !lsb;
      if (!changed || msb) continue;
      ++counts.msb_violations;
      if (dirty_violation_logs++ < 32)
        REXLOG_WARN("gta4-scene-constant-dirty: violation stage={} group={} site={} trusted={} mask={:016X}",
                    stage ? "pixel" : "vertex", group, constant_site, trusted, dirty);
    }
  }
};
struct ResourceHandles {
  std::array<uint32_t,kTextureStageCount> textures{};
  std::array<uint32_t,kRenderTargetCount> colors{};
  uint32_t depth = 0;
  std::array<uint32_t,kVertexStreamCount> vertices{};
  uint32_t indices = 0;
};
struct ShaderInputs {
  static constexpr size_t kVertexSize = 0x1000, kPixelSize = 0xE00;
  std::array<uint8_t, kVertexSize + kPixelSize> bytes{};
  uint64_t vertex_dirty = ~uint64_t{0}, pixel_dirty = ~uint64_t{0};
  uint32_t vertex_booleans = 0, pixel_booleans = 0;

  void Update(std::span<const uint8_t> guest, size_t offset, size_t count) {
    if (offset >= bytes.size()) return;
    count = std::min(count, bytes.size() - offset);
    while (count) {
      const auto group = offset / kConstantGroupBytes;
      const size_t n = std::min(count, kConstantGroupBytes - offset % kConstantGroupBytes);
      if (std::memcmp(bytes.data() + offset, guest.data() + offset, n)) {
        std::memcpy(bytes.data() + offset, guest.data() + offset, n);
        auto& dirty = offset < kVertexSize ? vertex_dirty : pixel_dirty;
        dirty |= (uint64_t{1} << 63) >> (group % 64);
      }
      offset += n; count -= n;
    }
  }
  void Booleans(uint8_t* base, uint32_t device) {
    vertex_booleans = LoadU32(base, device + 0x2780);
    pixel_booleans = LoadU32(base, device + 0x2790);
  }
  ConstantChanges Changes(bool pixel) {
    auto& word = pixel ? pixel_dirty : vertex_dirty;
    return {&word, word, !replayed_constants};
  }
};
struct DeviceInputs {
  ResourceHandles handles;
  RasterInputs raster;
  ShaderInputs shader;
  std::array<std::array<uint32_t, 6>, kTextureStageCount> sampler_words{};
  ParameterBank vertex_parameters, pixel_parameters;
  uint32_t layout=0,vertex_program=0,pixel_program=0;
  std::array<scene::StreamInput,kVertexStreamCount> streams{};
  std::array<uint32_t,kTextureStageCount> raw_handles{};
  std::array<std::array<uint32_t,6>,kTextureStageCount> raw_fetch{};
  std::shared_ptr<const scene::TextureBindings> bindings;
  scene::ViewInput bound_view;
  std::shared_ptr<const scene::ViewInput> published_view;
};
std::mutex source_mutex;
std::unordered_map<uint32_t,DeviceInputs> devices;
std::unordered_map<uint32_t,std::shared_ptr<const scene::LayoutInput>> layouts;
std::unordered_map<uint32_t,uint32_t> fonts;
struct InstanceInput {
  const rex::system::IGraphicsSystem* owner=nullptr;
  TemporalCommand command{};
};
thread_local InstanceInput instance;
std::array<std::atomic<uint64_t>, size_t(DrawOwner::kRecipe) + 1> accepted_draws{};
std::atomic<uint64_t> state_updates{0},legacy_recipe_draws{0},source_failures{0};

std::atomic<uint64_t> material_versions{0}, view_versions{0};

// Ordinary handles are published by binding and allocation callbacks. A cached
// list instead supplies its own immutable bindings for the duration of replay.
const gta4::native_replay::CapturedDrawSnapshot* ReplayBindings(uint32_t device) {
  return replay_geometry && replay_geometry->device == device && replay_geometry->snapshot.valid
             ? &replay_geometry->snapshot : nullptr;
}
void PublishBindings(DeviceInputs& source, uint32_t device) {
  auto handles = source.handles.textures;
  const auto* replay = ReplayBindings(device);
  if (replay) {
    using namespace gta4::native_replay;
    static_assert(kTextureHandleBase >= kReplayFixedStateOffset &&
                  kTextureHandleBase + sizeof(handles) <= kReplayFixedStateOffset + kReplayFixedStateSize);
    for (size_t i = 0; i < handles.size(); ++i)
      handles[i] = core::LoadGuestWord(replay->fixed_state, kTextureHandleBase - kReplayFixedStateOffset + i * sizeof(uint32_t));
  }
  // Ordinary bindings come from the texture owner, sampler setters and shader defaults.
  const auto* fetch = replay ? replay->fetch_state.data() : reinterpret_cast<const uint8_t*>(source.sampler_words.data());
  if (source.bindings &&
      source.raw_handles == handles &&
      !std::memcmp(source.raw_fetch.data(), fetch, sizeof(source.raw_fetch))) return;
  auto bindings = std::make_shared<scene::TextureBindings>();
  source.raw_handles = handles;
  std::memcpy(source.raw_fetch.data(), fetch, sizeof(source.raw_fetch));
  for (size_t i = 0; i < bindings->size(); ++i) {
    auto& binding = (*bindings)[i];
    binding.handle = handles[i];
    if (const auto font = fonts.find(binding.handle); font != fonts.end())
      binding.font_id = font->second;
    for (size_t j = 0; j < binding.fetch.size(); ++j)
      binding.fetch[j] = __builtin_bswap32(source.raw_fetch[i][j]);
  }
  source.bindings = std::move(bindings);
  ++material_versions;
}

void InvalidateFontBindings(uint32_t handle) {
  for (auto& [device, source] : devices) {
    if (!source.bindings) continue;
    if (std::ranges::any_of(*source.bindings, [handle](const auto& binding) {
          return binding.handle == handle;
        })) source.bindings.reset();
  }
}

// Draws inherit the last pass attachment setters. The title also has raw writes
// and can recycle a still-bound surface, so verify the five source words.
void ValidateAttachment(uint8_t* base, uint32_t handle, SurfaceDescriptor& bound) {
  if (bound.handle == handle && (!handle ||
      (bound.flags == LoadU32(base, handle) && bound.base == LoadU32(base, handle + 24) &&
       bound.address == LoadU32(base, handle + 28) &&
       bound.packed_dimensions == LoadU32(base, handle + 36) &&
       bound.format == LoadU32(base, handle + 40)))) return;
  bound = CaptureSurfaceDescriptor(base, handle);
}

std::shared_ptr<const scene::ViewInput> PublishView(DeviceInputs& source, uint8_t* base,
                                                    uint32_t device) {
  // A title allocation may replace an attached surface header in place. Read
  // the effective descriptors before reusing the immutable attachment set.
  using namespace gta4::native_replay;
  const auto* replay = ReplayBindings(device);
  const auto bound = [&](size_t offset, uint32_t live) {
    return replay ? core::LoadGuestWord(replay->fixed_state, offset - kReplayFixedStateOffset) : live;
  };
  constexpr size_t color_offset = kRenderTargetBase * sizeof(uint32_t);
  static_assert(color_offset >= kReplayFixedStateOffset &&
                kDepthStencilOffset + sizeof(uint32_t) <= kReplayFixedStateOffset + kReplayFixedStateSize);
  for (size_t i = 0; i < source.bound_view.colors.size(); ++i)
    ValidateAttachment(base, bound(color_offset + i * sizeof(uint32_t), source.handles.colors[i]), source.bound_view.colors[i]);
  ValidateAttachment(base, bound(kDepthStencilOffset, source.handles.depth), source.bound_view.depth);
  if (!source.published_view || *source.published_view != source.bound_view) {
    source.published_view = std::make_shared<const scene::ViewInput>(source.bound_view);
    ++view_versions;
  }
  return source.published_view;
}

void PublishParameters(DeviceInputs& source, scene::MaterialInput& material,
                       const gta4::native_replay::CapturedDrawSnapshot* replay = nullptr) {
  const std::span<const uint8_t> bytes = replay ? std::span<const uint8_t>(replay->shader_constants) : std::span<const uint8_t>(source.shader.bytes);
  const auto vertex = bytes.first(ShaderInputs::kVertexSize);
  const auto pixel = bytes.subspan(ShaderInputs::kVertexSize);
  auto v = source.vertex_parameters.Publish(vertex, replay ? ConstantChanges{} : source.shader.Changes(false));
  auto p = source.pixel_parameters.Publish(pixel, replay ? ConstantChanges{} : source.shader.Changes(true));
  if (v && p) {
    material.vertex_constants = v->values;
    material.pixel_constants = p->values;
    material.vertex_version = std::move(v);
    material.pixel_version = std::move(p);
    material.host_constants = true;
  } else {
    material.vertex_version.reset(); material.pixel_version.reset();
    material.host_constants = false;
    // Synchronous admission can drain the bounded worker queue and acquire
    // parameter storage there if all title-published versions are in flight.
    material.vertex_constants = vertex;
    material.pixel_constants = pixel;
  }
}

using ParameterScratch = std::shared_ptr<const std::vector<uint8_t>>;
ParameterScratch FreezeParameters(scene::MaterialInput& material) {
  if (material.host_constants) return {};
  auto bytes = std::make_shared<std::vector<uint8_t>>();
  const size_t vertex_size = material.vertex_constants.size();
  bytes->reserve(vertex_size + material.pixel_constants.size());
  bytes->assign(material.vertex_constants.begin(), material.vertex_constants.end());
  bytes->insert(bytes->end(), material.pixel_constants.begin(), material.pixel_constants.end());
  const std::span<const uint8_t> frozen(*bytes);
  material.vertex_constants = frozen.first(vertex_size);
  material.pixel_constants = frozen.subspan(vertex_size);
  return bytes;
}

void PublishPass(DeviceInputs& source, uint32_t device, scene::MaterialInput& material) {
  const auto* replay = ReplayBindings(device);
  if (replay) {
    material.raster = core::DecodeFixedState(replay->fixed_state, gta4::native_replay::kReplayFixedStateOffset);
    material.raster.clip_plane_bits = source.raster.Evaluated().clip_plane_bits;
  } else material.raster = source.raster.Evaluated();
  material.vertex_booleans = replay ? core::LoadGuestWord(replay->vertex_booleans, 0) : source.shader.vertex_booleans;
  material.pixel_booleans = replay ? core::LoadGuestWord(replay->pixel_booleans, 0) : source.shader.pixel_booleans;
  material.vertex_program = source.vertex_program;
  material.pixel_program = source.pixel_program;
  PublishBindings(source, device);
  material.textures = source.bindings;
  PublishParameters(source, material, replay);
}

// Opt-in live differential against the pre-migration submission boundary.
std::atomic<uint64_t> audited_attachments{0}, attachment_mismatches{0};
void CheckPublishedPass(uint8_t* base, const scene::Input& input, const DeviceInputs& source,
                        const gta4::native_replay::CapturedDrawSnapshot* compiled = nullptr) {
  if (!VerifyScenePasses()) return;
  const auto device = input.device;
  const auto& material = input.material;
  std::span<const uint8_t> guest{base + device, kGuestDeviceSize};
  std::vector<uint8_t> reference_bytes;
  std::optional<gta4::native_replay::ScopedReplayDrawState> replay;
  if (compiled) {
    reference_bytes.assign(guest.begin(), guest.end());
    replay.emplace(reference_bytes.data(), *compiled);
    guest = reference_bytes;
  }
  auto actual = material.raster;
  auto reference = core::DecodeFixedState(guest);
  bool raster = !std::memcmp(actual.blend_constants.data(), reference.blend_constants.data(),
                             sizeof(actual.blend_constants)) &&
                std::bit_cast<uint32_t>(actual.alpha_reference) == std::bit_cast<uint32_t>(reference.alpha_reference);
  actual.blend_constants = reference.blend_constants = {};
  actual.alpha_reference = reference.alpha_reference = 0;
  raster &= actual == reference;
  const auto bank_equal = [&](std::span<const uint8_t> bank, size_t offset) {
    if (!material.host_constants) return std::memcmp(bank.data(), guest.data() + offset, bank.size()) == 0;
    for (size_t i = 0; i < bank.size(); i += sizeof(uint32_t))
      if (material.Word(bank, i) != core::LoadGuestWord(guest, offset + i)) return false;
    return true;
  };
  const bool vertex = bank_equal(material.vertex_constants, 0x780);
  const bool pixel = bank_equal(material.pixel_constants, 0x1780);
  bool bindings = true;
  for (size_t i = 0; i < material.Bindings().size(); ++i) {
    const auto& binding = material.Bindings()[i];
    const auto handle = core::LoadGuestWord(guest, kTextureHandleBase + i * sizeof(uint32_t));
    const auto font = fonts.find(handle);
    bindings &= binding.handle == handle && binding.font_id == (font == fonts.end() ? 0 : font->second);
    for (size_t j = 0; j < binding.fetch.size(); ++j)
      bindings &= binding.fetch[j] == core::LoadGuestWord(guest, kTextureFetchBase + i * sizeof(binding.fetch) + j * sizeof(uint32_t));
  }
  bool view = input.View().depth == CaptureSurfaceDescriptor(base, core::LoadGuestWord(guest, kDepthStencilOffset));
  for (size_t i = 0; i < input.View().colors.size(); ++i)
    view &= input.View().colors[i] == CaptureSurfaceDescriptor(base, core::LoadGuestWord(guest, (kRenderTargetBase + i) * sizeof(uint32_t)));
  const bool programs = material.vertex_program == source.vertex_program && material.pixel_program == source.pixel_program;
  const bool booleans = material.vertex_booleans == core::LoadGuestWord(guest, 0x2780) &&
                        material.pixel_booleans == core::LoadGuestWord(guest, 0x2790);
  bool geometry = input.geometry.indices == core::LoadGuestWord(guest, kIndexBufferOffset);
  for (size_t i = 0; i < input.geometry.streams.size(); ++i)
    geometry &= input.geometry.streams[i].handle == core::LoadGuestWord(guest, kStreamBufferBase + i * sizeof(uint32_t));
  ++audited_passes;
  if (!(raster && vertex && pixel && bindings && view && programs && booleans && geometry) &&
      pass_mismatches.fetch_add(1) < 8) {
    REXLOG_ERROR("gta4-scene-pass-mismatch: geometry={:08X} dc={:08X} raster={} vertex={} pixel={} bindings={} view={} programs={} booleans={} streams={}",
        input.context.geometry, input.command.method, raster, vertex, pixel, bindings, view, programs, booleans, geometry);
    if (!raster && !compiled) {
      for (uint32_t off : {10272u,10276u,10280u,10284u,10432u,10436u,10440u,10460u,10464u,10468u,
                           10472u,10476u,10492u,10496u,10500u,10548u,10552u,10556u,10564u,10568u,
                           10584u,10588u,10592u,10752u,10832u,10836u,10840u,10844u,11844u,11848u,
                           11868u,11872u,12640u,12644u,12648u,12652u,12656u,12660u}) {
        const auto value = source.raster.Word(off);
        if (value != core::LoadGuestWord(guest, off))
          REXLOG_ERROR("gta4-scene-raster-difference: offset={} scene={:08X} retail={:08X}", off, value, core::LoadGuestWord(guest, off));
      }
    }
    if (!bindings) for (size_t stage = 0; stage < material.Bindings().size(); ++stage) {
      const auto& binding = material.Bindings()[stage];
      for (size_t j = 0; j < binding.fetch.size(); ++j) {
        const auto original = core::LoadGuestWord(guest, kTextureFetchBase + stage * sizeof(binding.fetch) + j * sizeof(uint32_t));
        if (binding.fetch[j] != original)
          REXLOG_ERROR("gta4-scene-sampler-difference: stage={} word={} scene={:08X} retail={:08X}", stage, j, binding.fetch[j], original);
      }
    }
  }
}

bool DefineLayout(const RegisterVertexDeclarationCommand& command) {
  if(!command.declaration || !command.element_count || command.element_count>std::size(command.elements) ||
      command.maximum_stream>=kVertexStreamCount)return false;
  std::lock_guard lock(source_mutex);
  auto found=layouts.find(command.declaration);
  if(found!=layouts.end() && found->second->count==command.element_count &&
      found->second->maximum_stream==command.maximum_stream) {
    bool same=true;
    for(size_t i=0;i<command.element_count;++i) {
      const auto& a=found->second->elements[i];const auto& b=command.elements[i];
      same &= a.stream==b.stream && a.offset==b.offset && a.type==b.type && a.method==b.method &&
          a.usage==b.usage && a.usage_index==b.usage_index;
    }
    if(same)return true;
  }
  auto layout=std::make_shared<scene::LayoutInput>();
  layout->handle=command.declaration;layout->count=command.element_count;
  layout->maximum_stream=command.maximum_stream;std::copy(std::begin(command.elements),std::end(command.elements),layout->elements.begin());
  layouts.insert_or_assign(command.declaration,std::move(layout));
  return true;
}

bool CaptureAndSubmit(rex::system::IGraphicsSystem* graphics,uint8_t* base,uint32_t device,
    const scene::PrimitiveInput& primitive,const LightingContext& lighting,
    const FireTraceContext* fire=nullptr,const scene::Context* replay_context=nullptr,
    const GpuPassOrigin* replay_origin=nullptr, const IndexedMesh* mesh=nullptr,
    DrawOwner owner=DrawOwner::kRecipe, const CompiledPrimitive* compiled=nullptr,
    const scene::MaterialDispatch* fullscreen=nullptr) {
  if(!primitive.count && !mesh)return true;
  auto reject = [&](const char* reason) {
    const auto failures = source_failures.fetch_add(1, std::memory_order_relaxed) + 1;
    if (failures <= 8) REXLOG_ERROR("gta4-scene-source: rejected device={:08X} owner={} reason={}",
                                     device, uint32_t(owner), reason);
    return false;
  };
  if (!graphics || !scene_host::Readable(base, device, kGuestDeviceSize))
    return reject("unavailable device");
  // Covers the complete synchronous source capture, not subsequent GPU work.
  const gta4::scene_resources::ReadTransaction transaction;
  scene::Input input;
  ParameterScratch parameter_scratch;
  if (fullscreen) input.dispatch = *fullscreen;
  input.device=device;input.primitive=primitive;input.lighting=lighting;
  input.command = scene::executing_command;
  input.context=replay_context?*replay_context:scene::current;
  if (const auto* drawable = scene_host::DrawableScope::Active(input.context))
    input.drawable_instance = drawable->instance();
  input.origin=replay_origin?*replay_origin:gta4::gpu_pass::current;
  input.fire=fire;
  const std::span<const uint8_t> guest{base+device,kGuestDeviceSize};
  {
    const ConstantSite site(owner == DrawOwner::kCached || replay_context,
                            owner == DrawOwner::kCached ? "cached" : replay_context ? "replay" : "draw");
    std::lock_guard lock(source_mutex);
    const auto found=devices.find(device);
    if(found==devices.end())return reject("unregistered device");
    if (mesh) {
      // Later procedural draws inherit the bindings left by this mesh.
      found->second.streams.front() = mesh->vertices;
      found->second.handles.vertices.front() = mesh->vertices.handle;
      found->second.handles.indices = mesh->indices;
      if (!primitive.count) return true;
    }
    const auto& source=found->second;
    const auto layout=layouts.find(source.layout);
    if(layout==layouts.end())return reject("undefined vertex layout");
    input.geometry.layout=layout->second;
    input.geometry.streams=source.streams;
    const auto& handles = source.handles;
    if (replay_geometry && replay_geometry->device == device && replay_geometry->snapshot.valid) {
      using namespace gta4::native_replay;
      const auto& fixed = replay_geometry->snapshot.fixed_state;
      static_assert(kIndexBufferOffset >= kReplayFixedStateOffset &&
                    kStreamBufferBase + sizeof(handles.vertices) <= kReplayFixedStateOffset + kReplayFixedStateSize);
      for (size_t i = 0; i < input.geometry.streams.size(); ++i)
        input.geometry.streams[i].handle = core::LoadGuestWord(fixed, kStreamBufferBase - kReplayFixedStateOffset + i * sizeof(uint32_t));
      input.geometry.indices = core::LoadGuestWord(fixed, kIndexBufferOffset - kReplayFixedStateOffset);
    } else {
      for (size_t i = 0; i < input.geometry.streams.size(); ++i)
        input.geometry.streams[i].handle = handles.vertices[i];
      input.geometry.indices = handles.indices;
    }
    if (compiled) {
      const auto* snapshot = ReplayBindings(device);
      if (!snapshot) return reject("missing compiled pass inputs");
      auto& material = input.material;
      material.raster = compiled->raster;
      // Clip-plane coefficients precede the range owned by retail cached
      // lists. A light or reflection view can replace them between executions.
      material.raster.clip_plane_bits = found->second.raster.Evaluated().clip_plane_bits;
      const std::span<const uint8_t> constants = snapshot->shader_constants;
      material.vertex_constants = constants.first(0x1000);
      material.pixel_constants = constants.subspan(0x1000);
      material.vertex_booleans = core::LoadGuestWord(snapshot->vertex_booleans, 0);
      material.pixel_booleans = core::LoadGuestWord(snapshot->pixel_booleans, 0);
      material.vertex_program = source.vertex_program;
      material.pixel_program = source.pixel_program;
      PublishBindings(found->second, device);
      material.textures = source.bindings;
      input.view = PublishView(found->second, base, device);
    } else if (mesh && executing_geometry && executing_geometry->device == device &&
        executing_geometry->geometry == input.context.geometry) {
      input.material = executing_geometry->material;
      parameter_scratch = executing_geometry->parameter_scratch;
      input.view = executing_geometry->view;
      input.level1 = level1::Tag();
    } else {
      PublishPass(found->second, device, input.material);
      input.view = PublishView(found->second, base, device);
    }
    if (!compiled && !parameter_scratch) parameter_scratch = FreezeParameters(input.material);
    CheckPublishedPass(base, input, source, compiled ? ReplayBindings(device) : nullptr);
  }
  if (!replay_context) gta4::scene_resources::CaptureInputAllocations(base, input, transaction);
  if(instance.owner==graphics){input.temporal_instance=instance.command;input.has_temporal_instance=true;}
  if(fire)input.diagnostic_device=guest;
  if (!graphics->SubmitTitleScene(kTitleId, input)) return reject("Metal capture");
  accepted_draws[size_t(owner)].fetch_add(1, std::memory_order_relaxed);
  return true;
}
}
AttachmentState AttachmentFor(uint8_t* base, uint32_t device) {
  const gta4::scene_resources::ReadTransaction transaction;
  std::lock_guard lock(source_mutex);
  auto found = devices.find(device);
  if (found == devices.end()) return {};
  auto& source = found->second;
  AttachmentState result;
  result.view = PublishView(source, base, device);
  result.scissor_enabled = source.raster.Word(core::kScissorEnableOffset) != 0;
  for (size_t i = 0; i < result.viewport.size(); ++i) {
    result.viewport[i] = source.raster.Word(core::kViewportXOffset + i * sizeof(uint32_t));
    result.scissor[i] = std::bit_cast<int32_t>(source.raster.Word(core::kScissorLeftOffset + i * sizeof(uint32_t)));
  }
  if (VerifyScenePasses()) {
    bool equal = result.scissor_enabled == (LoadU32(base, device + core::kScissorEnableOffset) != 0);
    for (size_t i = 0; i < result.viewport.size(); ++i) {
      equal &= result.viewport[i] == LoadU32(base, device + core::kViewportXOffset + i * sizeof(uint32_t));
      equal &= uint32_t(result.scissor[i]) == LoadU32(base, device + core::kScissorLeftOffset + i * sizeof(uint32_t));
      const auto handle = LoadU32(base, device + (kRenderTargetBase + i) * sizeof(uint32_t));
      equal &= result.view->colors[i] == CaptureSurfaceDescriptor(base, handle);
    }
    equal &= result.view->depth == CaptureSurfaceDescriptor(base, LoadU32(base, device + kDepthStencilOffset));
    ++audited_attachments;
    if (!equal && attachment_mismatches.fetch_add(1) < 8)
      REXLOG_ERROR("gta4-scene-source: attachment mismatch device={:08X}", device);
  }
  return result;
}

SelectedMaterialScope::SelectedMaterialScope(uint32_t pass)
    : pass(pass), previous_(selecting_material) { selecting_material = this; }
SelectedMaterialScope::~SelectedMaterialScope() { selecting_material = previous_; }

FilteredMaterialScope::FilteredMaterialScope() : previous_(filtered_material) { filtered_material = this; }
FilteredMaterialScope::~FilteredMaterialScope() { filtered_material = previous_; }
void FilteredMaterialScope::ParametersChanged() {
  if (filtered_material) filtered_material->parameters_changed_ = true;
}
void FilteredMaterialScope::Invalidate() {
  if (filtered_material) { filtered_material->inherited_ = {}; filtered_material->parameters_changed_ = true; }
}
bool FilteredMaterialScope::Select(uint8_t* base, uint32_t device, GeometryPass& output) {
  if (!filtered_material) return false;
  auto& inherited = filtered_material->inherited_;
  if (inherited.device != device || filtered_material->parameters_changed_) {
    if (!scene_host::Readable(base, device, kGuestDeviceSize)) return false;
    const gta4::scene_resources::ReadTransaction transaction;
    std::lock_guard lock(source_mutex);
    auto source = devices.find(device);
    if (source == devices.end()) return false;
    if (inherited.device != device) {
      inherited = {};
      PublishPass(source->second, device, inherited.material);
      inherited.view = PublishView(source->second, base, device);
      inherited.device = device;
    } else {
      PublishParameters(source->second, inherited.material, ReplayBindings(device));
    }
    inherited.parameter_scratch = FreezeParameters(inherited.material);
    filtered_material->parameters_changed_ = !inherited.material.host_constants;
  }
  output = inherited;
  ++filtered_geometry;
  return true;
}

GeometryPassScope::GeometryPassScope(uint8_t* base, uint32_t device, uint32_t geometry,
                                     GeometryDispatch dispatch, bool selected_call, bool filtered_call)
    : previous_(executing_geometry) {
  if (dispatch == GeometryDispatch::kGeometry && previous_ &&
      previous_->device == device && previous_->geometry == geometry && !previous_->awaits_pose) return;
  executing_geometry = nullptr;
  if (!geometry || !device) return;
  if (selected_call && selecting_material &&
      selecting_material->selected.device == device) {
    pass_ = std::move(selecting_material->selected);
    selecting_material->selected = {};
    ++selected_geometry;
  } else if (!filtered_call || !FilteredMaterialScope::Select(base, device, pass_)) {
    if (!scene_host::Readable(base, device, kGuestDeviceSize)) return;
    const gta4::scene_resources::ReadTransaction transaction;
    std::lock_guard lock(source_mutex);
    auto source = devices.find(device);
    if (source == devices.end()) return;
    if (dispatch == GeometryDispatch::kGeometry && previous_ && previous_->awaits_pose &&
        previous_->device == device && previous_->geometry == geometry) {
      pass_ = *previous_;
      // The verified skin callback changed only the vertex register window.
      // Preserve the original pass, pixel equations, textures and attachments.
      auto vertex = source->second.vertex_parameters.Publish(std::span(source->second.shader.bytes).first(ShaderInputs::kVertexSize),
                                                             source->second.shader.Changes(false));
      if (vertex && pass_.material.pixel_version) {
        pass_.material.vertex_version = vertex;
        pass_.material.vertex_constants = vertex->values;
      } else {
        pass_.material.vertex_version.reset(); pass_.material.pixel_version.reset();
        pass_.material.host_constants = false;
        PublishParameters(source->second, pass_.material, ReplayBindings(device));
        pass_.parameter_scratch = FreezeParameters(pass_.material);
      }
      ++posed_overlays;
    } else {
      PublishPass(source->second, device, pass_.material);
      pass_.view = PublishView(source->second, base, device);
      pass_.parameter_scratch = FreezeParameters(pass_.material);
    }
  }
  pass_.device = device;
  pass_.geometry = geometry;
  pass_.awaits_pose = dispatch == GeometryDispatch::kPosedMaterial;
  executing_geometry = &pass_;
}
GeometryPassScope::~GeometryPassScope() { executing_geometry = previous_; }

void MaterialApplied(uint8_t* base, uint32_t device, uint32_t pass) {
  if (!scene_host::Readable(base, device, kGuestDeviceSize)) return;
  const gta4::scene_resources::ReadTransaction transaction;
  std::lock_guard lock(source_mutex);
  auto source = devices.find(device);
  if (source == devices.end()) return;
  if (selecting_material && selecting_material->pass == pass && !g_active_native_capture.active) {
    auto& output = selecting_material->selected;
    output = {};
    PublishPass(source->second, device, output.material);
    level1::CacheMaterial(output.material, source->second.raw_handles, source->second.raw_fetch);
    output.view = PublishView(source->second, base, device);
    output.parameter_scratch = FreezeParameters(output.material);
    output.device = device;
  } else {
    PublishBindings(source->second, device);
  }
}
ReplayGeometryScope::ReplayGeometryScope(uint32_t device, const gta4::native_replay::CapturedDrawSnapshot& snapshot)
    : device(device), snapshot(snapshot), previous_(replay_geometry) { replay_geometry = this; }
ReplayGeometryScope::~ReplayGeometryScope() { replay_geometry = previous_; }

void InitializeResourceBindings(uint8_t* base, uint32_t device) {
  if (!scene_host::Readable(base, device, kGuestDeviceSize)) return;
  std::lock_guard lock(source_mutex);
  auto& source = devices[device];
  source.raster.Changed(base + device, RasterGroup::kAll);
  source.shader.Booleans(base, device);
  source.shader.Update({base + device + 0x780, source.shader.bytes.size()}, 0, source.shader.bytes.size());
  std::memcpy(source.sampler_words.data(), base + device + kTextureFetchBase, sizeof(source.sampler_words));
  auto& handles = source.handles;
  for (size_t i = 0; i < handles.vertices.size(); ++i)
    handles.vertices[i] = LoadU32(base, device + kStreamBufferBase + uint32_t(i * sizeof(uint32_t)));
  handles.indices = LoadU32(base, device + kIndexBufferOffset);
  for (size_t i = 0; i < handles.colors.size(); ++i)
    handles.colors[i] = LoadU32(base, device + (kRenderTargetBase + i) * sizeof(uint32_t));
  handles.depth = LoadU32(base, device + kDepthStencilOffset);
  for (size_t i = 0; i < handles.textures.size(); ++i)
    handles.textures[i] = LoadU32(base, device + kTextureHandleBase + i * sizeof(uint32_t));
}
void RecordColorHandle(uint32_t device, uint32_t slot, uint32_t handle) {
  if (slot >= kRenderTargetCount) return;
  std::lock_guard lock(source_mutex);
  devices[device].handles.colors[slot] = handle;
}
void RecordDepthHandle(uint32_t device, uint32_t handle) {
  std::lock_guard lock(source_mutex);
  devices[device].handles.depth = handle;
}
void RecordTextureBinding(uint8_t* base, uint32_t device, uint32_t stage, uint32_t handle) {
  if (stage >= kTextureStageCount) return;
  std::lock_guard lock(source_mutex);
  auto& source = devices[device];
  source.handles.textures[stage] = handle;
  auto& words = source.sampler_words[stage];
  if (handle) std::memcpy(words.data(), base + device + kTextureFetchBase + stage * sizeof(words), sizeof(words));
}
void SamplerChanged(uint8_t* base, uint32_t device, uint32_t stage) {
  if (stage >= kTextureStageCount) return;
  std::lock_guard lock(source_mutex);
  auto& words = devices[device].sampler_words[stage];
  std::memcpy(words.data(), base + device + kTextureFetchBase + stage * sizeof(words), sizeof(words));
}
void ShaderDefaultsChanged(uint8_t* base, uint32_t device) {
  std::lock_guard lock(source_mutex);
  auto& source = devices[device];
  std::memcpy(source.sampler_words.data(), base + device + kTextureFetchBase, sizeof(source.sampler_words));
  source.raster.Changed(base + device, RasterGroup::kAll);
  source.shader.Booleans(base, device);
  source.shader.Update({base + device + 0x780, source.shader.bytes.size()}, 0, source.shader.bytes.size());
}
void FloatRegistersChanged(uint8_t* base, uint32_t device, bool pixel, uint32_t first, uint32_t count) {
  std::lock_guard lock(source_mutex);
  auto& shader = devices[device].shader;
  const size_t offset = size_t(first) * 16 + (pixel ? ShaderInputs::kVertexSize : 0);
  shader.Update({base + device + 0x780, shader.bytes.size()}, offset, size_t(count) * 16);
}
void BooleanRegistersChanged(uint8_t* base, uint32_t device) {
  std::lock_guard lock(source_mutex);
  devices[device].shader.Booleans(base, device);
}
const gta4::scene_resources::Palette* AppliedPalette(uint32_t device) {
  if (!gta4::scene_resources::current_palette) return nullptr;
  std::lock_guard lock(source_mutex);
  const auto it = devices.find(device);
  return it == devices.end() ? nullptr : gta4::scene_resources::AppliedPalette(std::span(it->second.shader.bytes).first(ShaderInputs::kVertexSize));
}
core::FixedFunctionState CurrentRaster(uint32_t device) {
  std::lock_guard lock(source_mutex);
  return devices[device].raster.Evaluated();
}
void RasterChanged(uint8_t* base, uint32_t device, RasterGroup group) {
  std::lock_guard lock(source_mutex);
  devices[device].raster.Changed(base + device, group);
}
void RecordStreamHandle(uint32_t device, uint32_t stream, uint32_t handle) {
  std::lock_guard lock(source_mutex);
  devices[device].handles.vertices[stream] = handle;
}
void RecordIndexHandle(uint32_t device, uint32_t handle) {
  std::lock_guard lock(source_mutex);
  devices[device].handles.indices = handle;
}
void BindStream(uint32_t device,uint32_t stream,uint32_t handle,uint32_t offset,uint32_t stride) {
  if(stream>=kVertexStreamCount)return;
  std::lock_guard lock(source_mutex);
  auto& source = devices[device];
  source.streams[stream] = {handle,offset,stride};
  if (!replay_geometry) source.handles.vertices[stream] = handle;
  ++state_updates;
}
void BindLayout(uint32_t device,uint32_t layout) {
  std::lock_guard lock(source_mutex);devices[device].layout=layout;++state_updates;
}
void BindIndices(uint32_t device,uint32_t indices) {
  std::lock_guard lock(source_mutex);
  auto& source = devices[device];
  if (!replay_geometry) source.handles.indices = indices;
  ++state_updates;
}
void BindProgram(uint32_t device,bool vertex,uint32_t program) {
  std::lock_guard lock(source_mutex);auto& source=devices[device];
  (vertex?source.vertex_program:source.pixel_program)=program;++state_updates;
}
bool Draw(uint8_t* base,uint32_t device,const scene::PrimitiveInput& primitive,
    const LightingContext& lighting, DrawOwner owner, const scene::MaterialDispatch* fullscreen) {
  return CaptureAndSubmit(GetNativeGraphicsSystem(),base,device,primitive,lighting,
      FireTraceConfig().enabled&&g_fire_context.occurrence?&g_fire_context:nullptr, nullptr, nullptr, nullptr, owner, nullptr, fullscreen);
}
bool DrawCompiled(uint8_t* base, uint32_t device, const CompiledPrimitive& compiled,
                  const scene::PrimitiveInput& primitive, const LightingContext& lighting) {
  return CaptureAndSubmit(GetNativeGraphicsSystem(), base, device, primitive, lighting,
                          nullptr, nullptr, nullptr, nullptr, DrawOwner::kCached, &compiled);
}
bool DrawMesh(uint8_t* base, uint32_t device, const IndexedMesh& mesh,
              const scene::PrimitiveInput& primitive, const LightingContext& lighting) {
  const auto* fire = FireTraceConfig().enabled && g_fire_context.occurrence ? &g_fire_context : nullptr;
  return CaptureAndSubmit(GetNativeGraphicsSystem(), base, device, primitive, lighting,
                          fire, nullptr, nullptr, &mesh, DrawOwner::kMesh);
}
std::optional<bool> Submit(rex::system::IGraphicsSystem* graphics,uint32_t abi,const void* data,size_t size) {
  if(!graphics || graphics->GetTitleSceneAbi(kTitleId)!=scene::kPublicationAbi)return {};
  FireTraceContext fire{};GpuPassOrigin origin{};std::optional<scene::Context> context;
  bool have_fire=false,have_origin=false;
  for(unsigned nesting=0;abi!=kTitleCommandAbi && nesting<7;++nesting) {
    if(abi==kFireTraceEnvelopeAbi){if(!UnpackFireTraceEnvelope(data,size,abi,fire))return false;have_fire=true;}
    else if(abi==kTvTraceEnvelopeAbi){TvTraceContext tv;if(!UnpackTvTraceEnvelope(data,size,abi,tv))return false;}
    else if(abi==kPhoneTraceEnvelopeAbi){PhoneTraceContext phone;if(!UnpackPhoneTraceEnvelope(data,size,abi,phone))return false;}
    else if(abi==kGpuPassEnvelopeAbi){if(!UnpackGpuPassEnvelope(data,size,abi,origin))return false;have_origin=true;}
    else if(abi==scene::kEnvelopeAbi){if(!scene::Unpack(data,size,abi,context.emplace()))return false;}
    else return {};
  }
  if(abi!=kTitleCommandAbi || !data || size<sizeof(CommandHeader))return {};
  CommandHeader header;std::memcpy(&header,data,sizeof(header));
  const auto read=[&]<class T>(T& value) {if(size!=sizeof(T))return false;std::memcpy(&value,data,sizeof(T));return true;};
  if(header.size!=size)return false;
  switch(header.type) {
    case CommandType::kClear:
    case CommandType::kResolve: {
      scene::AttachmentPass pass;
      uint32_t device = 0;
      if (header.type == CommandType::kClear) {
        auto& clear = pass.action.emplace<ClearCommand>();
        if (!read(clear)) return false;
        device = clear.device;
      } else {
        auto& resolve = pass.action.emplace<ResolveCommand>();
        if (!read(resolve)) return false;
        device = resolve.device;
      }
      auto* kernel = REX_KERNEL_STATE();
      auto* memory = kernel ? kernel->memory() : nullptr;
      auto* base = memory ? memory->virtual_membase() : nullptr;
      if (!scene_host::Readable(base, device, kGuestDeviceSize)) return false;
      const gta4::scene_resources::ReadTransaction transaction;
      {
        std::lock_guard lock(source_mutex);
        auto source = devices.find(device);
        if (source == devices.end()) return false;
        pass.view = PublishView(source->second, base, device);
      }
      pass.command = scene::executing_command;
      pass.origin = have_origin ? origin : gta4::gpu_pass::current;
      const bool accepted = graphics->SubmitTitleAttachmentPass(kTitleId,pass);
      if (accepted)
        (header.type==CommandType::kClear ? attachment_counts.adapter_clears : attachment_counts.adapter_resolves).fetch_add(1,std::memory_order_relaxed);
      return accepted;
    }
    case CommandType::kRegisterVertexDeclaration:{RegisterVertexDeclarationCommand c;return read(c)&&DefineLayout(c);}
    case CommandType::kSetVertexDeclaration:{SetVertexDeclarationCommand c;if(!read(c))return false;BindLayout(c.device,c.declaration);return true;}
    case CommandType::kSetVertexStream:{SetVertexStreamCommand c;if(!read(c)||c.stream>=kVertexStreamCount)return false;BindStream(c.device,c.stream,c.buffer,c.offset,c.stride);return true;}
    case CommandType::kSetIndexBuffer:{SetIndexBufferCommand c;if(!read(c))return false;BindIndices(c.device,c.buffer);return true;}
    case CommandType::kSetVertexShader:case CommandType::kSetPixelShader:{SetShaderCommand c;if(!read(c))return false;BindProgram(c.device,header.type==CommandType::kSetVertexShader,c.shader);return true;}
    case CommandType::kSetTexture:{
      SetTextureCommand c;if(!read(c)||c.stage>=kTextureStageCount||c.vector_font_id>3)return false;
      if (c.texture && c.vector_font_id) {
        std::lock_guard lock(source_mutex);
        auto& font = fonts[c.texture];
        if (font != c.vector_font_id) { font = c.vector_font_id; InvalidateFontBindings(c.texture); }
      }
      ++state_updates;return true;
    }
    case CommandType::kSetRenderTarget: {
      SetRenderTargetCommand c;
      if (!read(c) || c.index >= kRenderTargetCount) return false;
      std::lock_guard lock(source_mutex);
      devices[c.device].bound_view.colors[c.index] = c.surface;
      ++state_updates; return true;
    }
    case CommandType::kSetDepthStencil: {
      SetDepthStencilCommand c;
      if (!read(c)) return false;
      std::lock_guard lock(source_mutex);
      devices[c.device].bound_view.depth = c.surface;
      ++state_updates; return true;
    }
    case CommandType::kSetRenderState:{SetRenderStateCommand c;return read(c);}
    case CommandType::kTemporalUpdate:{
      TemporalCommand c;if(!read(c))return false;
      if(c.event!=TemporalEvent::kInstance)return {};
      instance={graphics,c};return true;
    }
    case CommandType::kDeviceCreated:case CommandType::kDeviceDestroyed:{
      DeviceCommand c;if(!read(c))return false;
      {std::lock_guard lock(source_mutex);if(header.type==CommandType::kDeviceDestroyed || c.mode!=2)devices.erase(c.device);if(header.type==CommandType::kDeviceCreated)devices.try_emplace(c.device);}
      instance={};return {};
    }
    case CommandType::kReleaseResource:{
      ReleaseResourceCommand c;if(!read(c))return false;
      {std::lock_guard lock(source_mutex);layouts.erase(c.resource);if (fonts.erase(c.resource)) InvalidateFontBindings(c.resource);}
      return {};
    }
    case CommandType::kPresent:{
      PresentCommand c;if(!read(c))return false;
      if (c.submitted_frame <= 3 || c.submitted_frame % 300 == 0) {
        const auto count = [](DrawOwner source) { return accepted_draws[size_t(source)].load(std::memory_order_relaxed); };
        const auto mesh = count(DrawOwner::kMesh), range = count(DrawOwner::kRange);
        const auto procedures = count(DrawOwner::kProcedure);
        const auto rect = count(DrawOwner::kRectangle), device = count(DrawOwner::kDevice);
        const auto cached = count(DrawOwner::kCached), triangles = count(DrawOwner::kTriangleBatch);
        const auto fullscreen = count(DrawOwner::kFullscreen), screen_layers = count(DrawOwner::kScreenLayer);
        const auto immediate = count(DrawOwner::kImmediate), recipe = count(DrawOwner::kRecipe);
        REXLOG_INFO("gta4-scene-source: frame={} native-inputs={} local-state-updates={} legacy-recipes={} failures={} mesh={} range={} rectangle={} immediate={} triangle-batch={} fullscreen={} screen-layers={} procedures={} device={} cached={} recipe={} material-versions={} view-versions={} parameter-bytes={} parameter-peak-bytes={} material-geometry={} pose-overlays={} filtered-geometry={} audited-passes={} pass-mismatches={} audited-attachments={} attachment-mismatches={}",
            c.submitted_frame, mesh + range + rect + immediate + triangles + fullscreen + screen_layers + procedures + device + cached + recipe, state_updates.load(),
            legacy_recipe_draws.load(), source_failures.load(), mesh, range, rect, immediate, triangles, fullscreen, screen_layers, procedures, device, cached, recipe, material_versions.load(), view_versions.load(), bank_budget->live(), bank_budget->peak(), selected_geometry.load(), posed_overlays.load(), filtered_geometry.load(), audited_passes.load(), pass_mismatches.load(), audited_attachments.load(), attachment_mismatches.load());
        std::lock_guard lock(source_mutex);
        REXLOG_INFO("gta4-scene-attachment: frame={} pass-clears={} pass-resolves={} device-clears={} device-resolves={} adapter-clears={} adapter-resolves={}",
            c.submitted_frame,attachment_counts.pass_clears.load(),attachment_counts.pass_resolves.load(),
            attachment_counts.device_clears.load(),attachment_counts.device_resolves.load(),
            attachment_counts.adapter_clears.load(),attachment_counts.adapter_resolves.load());
        const auto& r = constant_reuse;
        REXLOG_INFO("gta4-scene-constants: frame={} clean={} compared={} partial-versions={} full-compares={} full-versions={}",
                    c.submitted_frame, r.clean, r.compared, r.partial, r.full_compares, r.full_versions);
        if (REXCVAR_GET(gta4_native_constant_dirty_validate))
          for (size_t stage = 0; stage < 2; ++stage)
            for (size_t trusted = 0; trusted < 2; ++trusted) {
              const auto& v = dirty_validation[stage][trusted];
              REXLOG_INFO("gta4-scene-constant-dirty: frame={} stage={} chain={} publishes={} clean={} changed-groups={} dirty-unchanged-groups={} msb-violations={} lsb-violations={}",
                          c.submitted_frame, stage ? "pixel" : "vertex", trusted ? "live" : "replayed",
                          v.publishes, v.clean, v.changed, v.dirty_unchanged, v.msb_violations, v.lsb_violations);
            }
      }
      return {};
    }
    case CommandType::kDrawPrimitive:case CommandType::kDrawPrimitiveUp:case CommandType::kDrawIndexedPrimitive:break;
    default:return {};
  }
  auto* kernel=REX_KERNEL_STATE();auto* memory=kernel?kernel->memory():nullptr;
  auto* base=memory?memory->virtual_membase():nullptr;
  if(!base)return false;
  uint32_t device=0;scene::PrimitiveInput primitive;LightingContext lighting;
  if(header.type==CommandType::kDrawPrimitive){
    DrawPrimitiveCommand c;if(!read(c))return false;device=c.device;lighting=c.lighting;
    primitive.topology=c.primitive_type;primitive.first=c.start_vertex;primitive.count=c.vertex_count;
  }else if(header.type==CommandType::kDrawPrimitiveUp){
    DrawPrimitiveUpCommand c;if(!read(c))return false;device=c.device;lighting=c.lighting;
    primitive.source=scene::PrimitiveInput::Source::kInline;primitive.topology=c.primitive_type;
    primitive.count=c.vertex_count;primitive.inline_stride=c.stride;
    if(!scene_host::Readable(base,c.vertex_data,c.vertex_data_size))return false;
    primitive.inline_vertices={base+c.vertex_data,c.vertex_data_size};
  }else {
    DrawIndexedPrimitiveCommand c;if(!read(c))return false;device=c.device;lighting=c.lighting;
    primitive.source=scene::PrimitiveInput::Source::kIndexed;primitive.topology=c.primitive_type;
    primitive.count=c.index_count;primitive.first=c.start_index;primitive.base_vertex=c.base_vertex;
    primitive.restart=c.primitive_restart_enabled;primitive.restart_index=c.primitive_restart_index;
  }
  ++legacy_recipe_draws;
  return CaptureAndSubmit(graphics,base,device,primitive,lighting,have_fire?&fire:nullptr,
      context?&*context:nullptr,have_origin?&origin:nullptr);
}
}  // namespace gta4::scene_producer
