// Retail sub_82A50160 installs its render and sampler setters from tables
// 0x82B25B30 and 0x82B25FF0. Publish the fields a setter actually owns;
// unrelated blend, depth, view and sampler versions stay valid.
#define GTA4_SCENE_RASTER_SETTER(address, group)                               \
  extern "C" void sub_##address(PPCContext& ctx, uint8_t* base) {              \
    const auto device = ctx.r3.u32;                                           \
    __imp__sub_##address(ctx, base);                                          \
    if (scene::UsesSceneBackend())                                            \
      gta4::scene_producer::RasterChanged(base, device,                       \
          gta4::scene_producer::RasterGroup::k##group);                       \
  }
GTA4_SCENE_RASTER_SETTER(82A39208, Setup)
GTA4_SCENE_RASTER_SETTER(82A39238, Setup)
GTA4_SCENE_RASTER_SETTER(82A39268, Alpha)
GTA4_SCENE_RASTER_SETTER(82A392A0, Blend)
GTA4_SCENE_RASTER_SETTER(82A39330, Blend)
GTA4_SCENE_RASTER_SETTER(82A393C0, Blend)
GTA4_SCENE_RASTER_SETTER(82A39450, Blend)
GTA4_SCENE_RASTER_SETTER(82A394E0, Blend)
GTA4_SCENE_RASTER_SETTER(82A39550, Blend)
GTA4_SCENE_RASTER_SETTER(82A395C0, Blend)
GTA4_SCENE_RASTER_SETTER(82A39630, Blend)
GTA4_SCENE_RASTER_SETTER(82A396C8, AlphaReference)
GTA4_SCENE_RASTER_SETTER(82A39730, Alpha)
GTA4_SCENE_RASTER_SETTER(82A39760, BlendConstants)
GTA4_SCENE_RASTER_SETTER(82A39958, Depth)
GTA4_SCENE_RASTER_SETTER(82A39998, Depth)
GTA4_SCENE_RASTER_SETTER(82A399C8, Depth)
GTA4_SCENE_RASTER_SETTER(82A39A00, Depth)
GTA4_SCENE_RASTER_SETTER(82A39A40, Depth)
GTA4_SCENE_RASTER_SETTER(82A39A78, Depth)
GTA4_SCENE_RASTER_SETTER(82A39AA8, Depth)
GTA4_SCENE_RASTER_SETTER(82A39AE0, Depth)
GTA4_SCENE_RASTER_SETTER(82A39B18, Depth)
GTA4_SCENE_RASTER_SETTER(82A39B48, Depth)
GTA4_SCENE_RASTER_SETTER(82A39B78, Depth)
GTA4_SCENE_RASTER_SETTER(82A39BB0, Depth)
GTA4_SCENE_RASTER_SETTER(82A39BE8, Depth)
GTA4_SCENE_RASTER_SETTER(82A39C18, Stencil)
GTA4_SCENE_RASTER_SETTER(82A39C38, Stencil)
GTA4_SCENE_RASTER_SETTER(82A39C58, Stencil)
GTA4_SCENE_RASTER_SETTER(82A39C78, Stencil)
GTA4_SCENE_RASTER_SETTER(82A39C98, Stencil)
GTA4_SCENE_RASTER_SETTER(82A39CB8, Stencil)
GTA4_SCENE_RASTER_SETTER(82A39CD8, Clip)
GTA4_SCENE_RASTER_SETTER(82A39D30, Bias)
GTA4_SCENE_RASTER_SETTER(82A39DF8, Bias)
GTA4_SCENE_RASTER_SETTER(82A39EA0, Setup)
GTA4_SCENE_RASTER_SETTER(82A39ED0, Mask)
GTA4_SCENE_RASTER_SETTER(82A39EF0, Color)
GTA4_SCENE_RASTER_SETTER(82A39F30, Color)
GTA4_SCENE_RASTER_SETTER(82A39F70, Color)
GTA4_SCENE_RASTER_SETTER(82A39FB0, Color)
GTA4_SCENE_RASTER_SETTER(82A3A470, Clip)
GTA4_SCENE_RASTER_SETTER(82A3A860, Setup)
GTA4_SCENE_RASTER_SETTER(82A3A8B8, Alpha)
GTA4_SCENE_RASTER_SETTER(82A3A8E8, Alpha)
GTA4_SCENE_RASTER_SETTER(82A3A9D8, Blend)
GTA4_SCENE_RASTER_SETTER(82A3AA08, Blend)
GTA4_SCENE_RASTER_SETTER(82A3AB30, Blend)
GTA4_SCENE_RASTER_SETTER(82A3BE08, Scissor)
GTA4_SCENE_RASTER_SETTER(82A3BA58, ClipPlane)
GTA4_SCENE_RASTER_SETTER(82A3BBA0, Viewport)
#undef GTA4_SCENE_RASTER_SETTER

#define GTA4_SCENE_SAMPLER_SETTER(address)                                     \
  extern "C" void sub_##address(PPCContext& ctx, uint8_t* base) {              \
    const uint32_t device = ctx.r3.u32, stage = ctx.r4.u32;                   \
    __imp__sub_##address(ctx, base);                                          \
    if (scene::UsesSceneBackend())                                            \
      gta4::scene_producer::SamplerChanged(base, device, stage);              \
  }
GTA4_SCENE_SAMPLER_SETTER(82A3AB50)
GTA4_SCENE_SAMPLER_SETTER(82A3AC48)
GTA4_SCENE_SAMPLER_SETTER(82A3ACE0)
GTA4_SCENE_SAMPLER_SETTER(82A3ADD8)
GTA4_SCENE_SAMPLER_SETTER(82A3AE70)
GTA4_SCENE_SAMPLER_SETTER(82A3AEC8)
GTA4_SCENE_SAMPLER_SETTER(82A3AF60)
GTA4_SCENE_SAMPLER_SETTER(82A3AFD8)
GTA4_SCENE_SAMPLER_SETTER(82A3B080)
GTA4_SCENE_SAMPLER_SETTER(82A3B120)
GTA4_SCENE_SAMPLER_SETTER(82A3B1A0)
GTA4_SCENE_SAMPLER_SETTER(82A3B220)
GTA4_SCENE_SAMPLER_SETTER(82A3B290)
GTA4_SCENE_SAMPLER_SETTER(82A3B2E0)
GTA4_SCENE_SAMPLER_SETTER(82A3B330)
GTA4_SCENE_SAMPLER_SETTER(82A3B380)
GTA4_SCENE_SAMPLER_SETTER(82A3B3D8)
GTA4_SCENE_SAMPLER_SETTER(82A3B430)
GTA4_SCENE_SAMPLER_SETTER(82A3B488)
GTA4_SCENE_SAMPLER_SETTER(82A3B4E0)
#undef GTA4_SCENE_SAMPLER_SETTER


// Beginning a title command buffer can bulk-reset the fetch registers.
extern "C" void sub_82A47538(PPCContext& ctx, uint8_t* base) {
  const uint32_t device = ctx.r3.u32;
  __imp__sub_82A47538(ctx, base);
  if (scene::UsesSceneBackend()) gta4::scene_producer::ShaderDefaultsChanged(base, device);
}

extern "C" void sub_82A42250(PPCContext& ctx, uint8_t* base) {
  const auto device = ctx.r3.u32, first = ctx.r4.u32, count = ctx.r6.u32;
  __imp__sub_82A42250(ctx, base);
  if (scene::UsesSceneBackend()) gta4::scene_producer::FloatRegistersChanged(base, device, true, first, count);
}

#define GTA4_SCENE_BOOLEAN_SETTER(address)                                    \
  extern "C" void sub_##address(PPCContext& ctx, uint8_t* base) {              \
    const auto device = ctx.r3.u32;                                           \
    __imp__sub_##address(ctx, base);                                          \
    if (scene::UsesSceneBackend())                                            \
      gta4::scene_producer::BooleanRegistersChanged(base, device);             \
  }
GTA4_SCENE_BOOLEAN_SETTER(82A42338)
GTA4_SCENE_BOOLEAN_SETTER(82A42398)
#undef GTA4_SCENE_BOOLEAN_SETTER
