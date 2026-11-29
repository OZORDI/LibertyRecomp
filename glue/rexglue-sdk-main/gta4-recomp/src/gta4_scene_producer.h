#pragma once
#include "../../src/graphics/gta4_native/scene/input.h"
#include <optional>
#include "gta4_draw_snapshot.h"

struct PPCContext;
namespace rex::system { class IGraphicsSystem; }
namespace gta4::scene_resources { struct Palette; }
namespace gta4::scene_producer {
void UpdateViewportMatrices(PPCContext& ctx, uint8_t* base);
// Translates explicit diagnostic/legacy capture calls at their synchronous
// source boundary. No title draw/state packet crosses the native scene ABI.
std::optional<bool> Submit(rex::system::IGraphicsSystem*,uint32_t abi,const void*,size_t);
// Native geometry and procedural producers call this directly after evaluating
// their required title-side parameters, without making a legacy draw command.
enum class DrawOwner { kDevice, kMesh, kRange, kRectangle, kImmediate, kTriangleBatch, kCached, kFullscreen, kScreenLayer, kProcedure, kRecipe };
bool Draw(uint8_t* base,uint32_t device,
    const rex::graphics::gta4_native::scene::PrimitiveInput&,
    const rex::graphics::gta4_native::LightingContext&, DrawOwner owner = DrawOwner::kDevice,
    const rex::graphics::gta4_native::scene::MaterialDispatch* fullscreen = nullptr);
// RAGE has selected the primary stream and index buffer on the model pass.
struct CompiledPrimitive {
  rex::graphics::gta4_native::scene::PrimitiveInput primitive;
  rex::graphics::gta4_native::core::FixedFunctionState raster;
};
bool DrawCompiled(uint8_t* base, uint32_t device, const CompiledPrimitive& compiled,
                  const rex::graphics::gta4_native::scene::PrimitiveInput& primitive,
                  const rex::graphics::gta4_native::LightingContext& lighting);
struct IndexedMesh {
  rex::graphics::gta4_native::scene::StreamInput vertices;
  uint32_t indices;
};
bool DrawMesh(uint8_t* base, uint32_t device, const IndexedMesh& mesh,
              const rex::graphics::gta4_native::scene::PrimitiveInput& primitive,
              const rex::graphics::gta4_native::LightingContext& lighting);
// Holds the pass selected for one resolved geometry callback. Nested virtual
// dispatch restores the enclosing pass when it returns.
struct GeometryPass {
  uint32_t device = 0, geometry = 0;
  bool awaits_pose = false;
  std::shared_ptr<const std::vector<uint8_t>> parameter_scratch;
  rex::graphics::gta4_native::scene::MaterialInput material;
  std::shared_ptr<const rex::graphics::gta4_native::scene::ViewInput> view;
};
// The pass evaluator owns this output until its one geometry call completes.
class SelectedMaterialScope {
 public:
  explicit SelectedMaterialScope(uint32_t pass);
  ~SelectedMaterialScope();
  SelectedMaterialScope(const SelectedMaterialScope&) = delete;
  SelectedMaterialScope& operator=(const SelectedMaterialScope&) = delete;
  uint32_t pass;
  GeometryPass selected;
 private:
  SelectedMaterialScope* previous_;
};
class FilteredMaterialScope {
 public:
  FilteredMaterialScope();
  ~FilteredMaterialScope();
  FilteredMaterialScope(const FilteredMaterialScope&) = delete;
  FilteredMaterialScope& operator=(const FilteredMaterialScope&) = delete;
  static void ParametersChanged();
  static void Invalidate();
  static bool Select(uint8_t* base, uint32_t device, GeometryPass& output);
 private:
  FilteredMaterialScope* previous_;
  GeometryPass inherited_;
  bool parameters_changed_ = true;
};
enum class GeometryDispatch { kGeometry, kRigidMaterial, kPosedMaterial };
class GeometryPassScope {
 public:
  GeometryPassScope(uint8_t* base, uint32_t device, uint32_t geometry,
                    GeometryDispatch dispatch = GeometryDispatch::kGeometry, bool selected_call = false,
                    bool filtered_call = false);
  ~GeometryPassScope();
  GeometryPassScope(const GeometryPassScope&) = delete;
  GeometryPassScope& operator=(const GeometryPassScope&) = delete;
 private:
  GeometryPass pass_;
  const GeometryPass* previous_;
};
void ExecuteScreenLayer(PPCContext&, uint8_t* base, rex::graphics::gta4_native::scene::PassSource);
void ExecuteRadarCommand(PPCContext&, uint8_t* base);
void ExecuteRadarSection(PPCContext&, uint8_t* base);
void ExecuteFullscreen(PPCContext&, uint8_t* base);
void MaterialApplied(uint8_t* base, uint32_t device, uint32_t pass);
// Replay installs the list's temporary geometry handles while offsets and
// strides follow selector-filtered binding commands. Nested lists restore
// their caller's version on return.
class ReplayGeometryScope {
 public:
  ReplayGeometryScope(uint32_t device, const gta4::native_replay::CapturedDrawSnapshot& snapshot);
  ~ReplayGeometryScope();
  ReplayGeometryScope(const ReplayGeometryScope&) = delete;
  ReplayGeometryScope& operator=(const ReplayGeometryScope&) = delete;
  uint32_t device;
  const gta4::native_replay::CapturedDrawSnapshot& snapshot;
 private:
  const ReplayGeometryScope* previous_;
};
struct AttachmentState {
  std::shared_ptr<const rex::graphics::gta4_native::scene::ViewInput> view;
  std::array<uint32_t, 4> viewport{};
  std::array<int32_t, 4> scissor{};
  bool scissor_enabled = false;
};
AttachmentState AttachmentFor(uint8_t* base, uint32_t device);
void RecordColorHandle(uint32_t device, uint32_t slot, uint32_t handle);
void RecordDepthHandle(uint32_t device, uint32_t handle);
void RecordTextureBinding(uint8_t* base, uint32_t device, uint32_t stage, uint32_t handle);
void SamplerChanged(uint8_t* base, uint32_t device, uint32_t stage);
void FloatRegistersChanged(uint8_t* base, uint32_t device, bool pixel, uint32_t first, uint32_t count);
void BooleanRegistersChanged(uint8_t* base, uint32_t device);
const gta4::scene_resources::Palette* AppliedPalette(uint32_t device);
rex::graphics::gta4_native::core::FixedFunctionState CurrentRaster(uint32_t device);
void ShaderDefaultsChanged(uint8_t* base, uint32_t device);
enum class RasterGroup { kSetup, kAlpha, kBlend, kAlphaReference, kBlendConstants, kDepth,
                         kStencil, kClip, kClipPlane, kBias, kMask, kColor, kScissor, kViewport, kAll };
void RasterChanged(uint8_t* base, uint32_t device, RasterGroup group);
void InitializeResourceBindings(uint8_t* base, uint32_t device);
void RecordStreamHandle(uint32_t device, uint32_t stream, uint32_t handle);
void RecordIndexHandle(uint32_t device, uint32_t handle);
void BindStream(uint32_t device,uint32_t stream,uint32_t handle,uint32_t offset,uint32_t stride);
void BindLayout(uint32_t device,uint32_t layout);
void BindIndices(uint32_t device,uint32_t indices);
void BindProgram(uint32_t device,bool vertex,uint32_t program);
}
