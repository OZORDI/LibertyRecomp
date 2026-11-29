#pragma once
#include "../core/draw_state.h"
#include "bytes.h"
#include <rex/graphics/gta4_native/scene_context.h>
#include <rex/graphics/gta4_native/gpu_pass_origin.h>
#include <rex/graphics/gta4_native/temporal_commands.h>
#include <array>
#include <memory>
#include <span>
#include <variant>

namespace rex::graphics::gta4_native { struct FireTraceContext; }
namespace rex::graphics::gta4_native::scene {

// Resolved native inputs, not a D3D command or an image of the guest device.
// The source transaction keeps borrowed parameter/UP spans live only through
// CaptureScene. Published scene records must own their bytes and asset versions.
struct LayoutInput {
  uint32_t handle = 0, count = 0, maximum_stream = 0;
  std::array<VertexElement, kMaximumVertexElementCount> elements{};
};
struct StreamInput {
  uint32_t handle = 0, offset = 0, stride = 0;
  bool operator==(const StreamInput&) const = default;
};
struct TextureInput {
  uint32_t handle = 0, font_id = 0;
  std::array<uint32_t,6> fetch{};
};
using TextureBindings = std::array<TextureInput, kTextureStageCount>;
struct PrimitiveInput {
  enum class Source { kVertices, kIndexed, kInline };
  Source source = Source::kVertices;
  uint32_t topology = 0, first = 0, count = 0;
  int32_t base_vertex = 0;
  uint32_t restart_index = 0, inline_stride = 0;
  bool restart = false;
  std::span<const uint8_t> inline_vertices;
};
struct GeometryInput {
  std::shared_ptr<const LayoutInput> layout;
  std::array<StreamInput,kVertexStreamCount> streams{};
  uint32_t indices = 0;
  bool operator==(const GeometryInput&) const = default;
};
struct MaterialInput {
  uint32_t vertex_program = 0, pixel_program = 0;
  core::FixedFunctionState raster;
  std::shared_ptr<const TextureBindings> textures;
  const TextureBindings& Bindings() const {
    static const TextureBindings empty{};
    return textures ? *textures : empty;
  }
  // A material or pose producer can publish immutable host-order banks.
  // Borrowed spans remain supported for synchronous inputs and diagnostics.
  std::shared_ptr<const Bytes> vertex_version, pixel_version;
  std::span<const uint8_t> vertex_constants, pixel_constants;
  uint32_t vertex_booleans = 0, pixel_booleans = 0;
  bool host_constants = false;
  // Existing translated material equations use register banks. Addressing a
  // constant here is bounded to those copied inputs, never the device object.
  uint32_t ConstantWord(size_t guest_offset) const noexcept {
    if (guest_offset >= 0x780 && guest_offset < 0x1780)
      return Word(vertex_constants,guest_offset-0x780);
    if (guest_offset >= 0x1780 && guest_offset < 0x2580)
      return Word(pixel_constants,guest_offset-0x1780);
    return 0;
  }
  uint32_t Word(std::span<const uint8_t> bytes,size_t offset) const noexcept {
    if(!host_constants)return core::LoadGuestWord(bytes,offset);
    uint32_t value=0;if(offset<=bytes.size()&&sizeof(value)<=bytes.size()-offset)std::memcpy(&value,bytes.data()+offset,sizeof(value));
    return value;
  }
};
struct ViewInput {
  std::array<SurfaceDescriptor,kRenderTargetCount> colors{};
  SurfaceDescriptor depth;
  bool operator==(const ViewInput&) const = default;
};
// Ordered image work carries the actual attachment set at the producing
// phase. The renderer never resolves a title device to discover its outputs.
struct AttachmentPass {
  std::shared_ptr<const ViewInput> view;
  std::variant<ClearCommand, ResolveCommand> action;
  DeferredCommand command;
  GpuPassOrigin origin;
};
// Created at a RAGE drawable entry. Nested models and material passes share
// this identity, including when rendering resumes after an intervening pass.
struct DrawableInstance {
  uint64_t occurrence = 0;
  uint32_t drawable = 0, material_owner = 0, bucket = 0, lod = 0;
  void Apply(Context& context) const noexcept {
    context.instance_occurrence = occurrence;
    context.drawable = drawable;
    context.material_owner = material_owner;
    context.bucket = bucket;
    context.lod = lod;
  }
};
enum class PassSource { kNone, kPostProcess, kLoading, kTexturedHud, kSolidHud, kProcedure };
struct MaterialDispatch {
  uint32_t effect_owner = 0, destination_wrapper = 0, technique = 0, pass = 0;
  PassSource kind = PassSource::kNone;
  uint32_t procedure = 0;
};
struct Input {
  MaterialDispatch dispatch;
  std::shared_ptr<const DrawableInstance> drawable_instance;
  uint32_t device = 0;
  PrimitiveInput primitive;
  GeometryInput geometry;
  MaterialInput material;
  std::shared_ptr<const ViewInput> view;
  const ViewInput& View() const {
    static const ViewInput empty{};
    return view ? *view : empty;
  }
  DeferredCommand command;
  Context context;
  GpuPassOrigin origin;
  LightingContext lighting;
  TemporalCommand temporal_instance;
  bool has_temporal_instance = false;
  // Level 1 (gta4_scene_level1.inc): nonzero material-record id of a rigid
  // entity pass executed in SceneToGBuffer; selects the lean Metal path.
  uint32_t level1 = 0;
  const FireTraceContext* fire = nullptr;
  // Optional diagnostic evidence. Normal rendering never consults these bytes.
  std::span<const uint8_t> diagnostic_device;
};
}  // namespace rex::graphics::gta4_native::scene
