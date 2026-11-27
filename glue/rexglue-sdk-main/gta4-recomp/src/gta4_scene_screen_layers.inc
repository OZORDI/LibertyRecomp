#include "gta4_scene_screen_vertices.h"

namespace scene_screen {
template <size_t N = 4> struct Quad {
  scene::MaterialDispatch material;
  gta4::scene_producer::ScreenVertices<N> vertices;
  uint32_t device = 0, topology = 0;

  void Begin(PPCContext& ctx, uint8_t* base) {
    const uint32_t primitive = ctx.r3.u32, count = ctx.r4.u32;
    scene_geometry::GeometryFrame frame(ctx, base);
    ctx.r31.u64 = primitive;
    ctx.r30.u64 = count;
    SelectImmediateLayout(ctx, base);
    device = LoadU32(base, scene_geometry::kDevice);
    topology = LoadU32(base, 0x82B0B530u + primitive * sizeof(uint32_t));
    ConsumeNativeDrawDirtyState(base, device);
    StoreU32(base, kImmediatePrimitive, primitive);
  }
  void Vertex(size_t index, PPCContext& ctx) {
    gta4::aspect::TransformScreenVertex(ctx);
    vertices.Set(index, ctx);
    ctx.r8.u64 = index + 1;
  }
  void Publish(PPCContext& ctx, uint8_t* base) {
    scene::PrimitiveInput primitive;
    primitive.source = scene::PrimitiveInput::Source::kInline;
    primitive.topology = topology;
    primitive.count = vertices.vertices.size();
    primitive.inline_stride = sizeof(typename gta4::scene_producer::ScreenVertices<N>::Vertex);
    primitive.inline_vertices = vertices.Bytes();
    StoreU32(base, kImmediateVertices, 0);
    StoreU32(base, kImmediateCount, 0);
    StoreU32(base, kImmediateCursor, primitive.count);
    ConsumeNativeDrawDirtyState(base, device);
    temporal_host::Draw(base, device);
    gta4::scene_producer::Draw(base, device, primitive, GetNativeLightingContext(),
                               material.kind == scene::PassSource::kProcedure ? gta4::scene_producer::DrawOwner::kProcedure :
                               gta4::scene_producer::DrawOwner::kScreenLayer, &material);
    ctx.r3.u64 = device;
  }
};
#include "gta4_scene_screen_dispatch.inc"
}  // namespace scene_screen

void gta4::scene_producer::ExecuteScreenLayer(PPCContext& ctx, uint8_t* base, scene::PassSource kind) {
  const bool native = UsesSceneInlineWriter() && !g_pending_draw_primitive_up.vertex_data &&
                      !g_fire_context.occurrence;
  scene_screen::Quad quad{};
  quad.material.kind = kind;
  switch (kind) {
    case scene::PassSource::kTexturedHud:
      if (native) scene_screen::TexturedHud(quad, ctx, base);
      else __imp__sub_8227F2E8(ctx, base);
      return;
    case scene::PassSource::kSolidHud:
      if (native) scene_screen::SolidHud(quad, ctx, base);
      else __imp__sub_8227F458(ctx, base);
      return;
    case scene::PassSource::kLoading:
      if (native) scene_screen::Loading(quad, ctx, base);
      else __imp__sub_82143C88(ctx, base);
      return;
    default: std::terminate();
  }
}
