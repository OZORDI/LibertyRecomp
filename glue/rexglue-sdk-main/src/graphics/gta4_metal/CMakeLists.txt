# One title renderer implementation is linked by the plugin and GPU contract tests.
# Offline shader conversion is not part of this runtime library.
find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
set(METAL_RENDERER_GENERATED "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(METAL_NATIVE_HEADER "${METAL_RENDERER_GENERATED}/metal_native_library.h")
add_custom_command(OUTPUT "${METAL_NATIVE_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${REXGLUE_ROOT}/tools/compile_metal_library.py"
        --source "${CMAKE_CURRENT_SOURCE_DIR}/shaders/native.metal"
        --output "${METAL_NATIVE_HEADER}" --symbol kMetalNativeLibrary --strict-math
        --sdk macosx --deployment-target "${CMAKE_OSX_DEPLOYMENT_TARGET}"
    DEPENDS shaders/native.metal shaders/postfx_reduce.metal shaders/sun_lighting.metal "${REXGLUE_ROOT}/tools/compile_metal_library.py"
    COMMENT "Compiling Metal attachment-operation shaders" VERBATIM)
set(METAL_TEMPORAL_HEADER "${METAL_RENDERER_GENERATED}/metal_temporal_library.h")
add_custom_command(OUTPUT "${METAL_TEMPORAL_HEADER}"
    COMMAND "${Python3_EXECUTABLE}" "${REXGLUE_ROOT}/tools/compile_metal_library.py"
        --source "${CMAKE_CURRENT_SOURCE_DIR}/shaders/temporal.metal"
        --output "${METAL_TEMPORAL_HEADER}" --symbol kMetalTemporalLibrary
        --strict-math
        --sdk macosx --deployment-target "${CMAKE_OSX_DEPLOYMENT_TARGET}"
    DEPENDS shaders/temporal.metal shaders/temporal_exposure.metal shaders/temporal_motion_coverage.metal "${REXGLUE_ROOT}/tools/compile_metal_library.py"
    COMMENT "Compiling native temporal reconstruction and UI shaders" VERBATIM)
add_library(rex-gta4-metal-scene-frame STATIC scene_frame.mm scene_native_pass.mm scene_pass_store.mm scene_gpu_timing.mm)
set_source_files_properties(scene_frame.mm scene_native_pass.mm scene_pass_store.mm scene_gpu_timing.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
set_target_properties(rex-gta4-metal-scene-frame PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_include_directories(rex-gta4-metal-scene-frame PUBLIC "${REXGLUE_ROOT}/src")
target_link_libraries(rex-gta4-metal-scene-frame PUBLIC "-framework Metal" "-framework Foundation")

add_library(rex-gta4-metal-temporal STATIC temporal/effects.mm temporal/library.mm temporal/motion_coverage.mm "${METAL_TEMPORAL_HEADER}")
set_source_files_properties(temporal/effects.mm temporal/library.mm temporal/motion_coverage.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
set_target_properties(rex-gta4-metal-temporal PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_include_directories(rex-gta4-metal-temporal PUBLIC "${REXGLUE_ROOT}/src" PRIVATE "${METAL_RENDERER_GENERATED}")
target_link_libraries(rex-gta4-metal-temporal PUBLIC rex-gta4-metal-scene-frame "-framework Metal" "-framework MetalFX" "-framework Foundation")

set(METAL_RENDERER_SOURCES renderer.mm scene_input.mm scene_runtime.mm scene_source_memory.mm pipelines.mm scene_pipeline.mm draw.mm scene_capture.mm scene_encoder.mm scene_consumer.mm
    scene_renderer.mm scene_lean.mm scene_retirement.mm scene_texture_versions.mm scene_resource_tracking.mm attachment_passes.mm modern_sky_probe.mm
    resolve.mm depth_passes.mm readback.mm present.mm post_processing.mm depth_of_field.mm sun_shafts.mm sun_lighting.mm shaders.mm
    resources.mm resource_buffers.mm resource_textures.mm resource_samplers.mm resource_fonts.mm
    texture_preparation.mm temporal/live.mm)
set_source_files_properties(${METAL_RENDERER_SOURCES} graphics_system.mm
    PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
add_library(rex-gta4-metal-renderer STATIC ${METAL_RENDERER_SOURCES}
    guest_state.cpp shader_archive.cpp ../gta4_native/core/font_atlas.cpp
    ../gta4_native/scene/pass_graph.cpp "${METAL_NATIVE_HEADER}")
set_target_properties(rex-gta4-metal-renderer PROPERTIES CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
target_include_directories(rex-gta4-metal-renderer PUBLIC "${REXGLUE_ROOT}/src"
    PRIVATE "${METAL_RENDERER_GENERATED}" "${LIBERTY_RECOMP_WORKSPACE_ROOT}/LibertyRecompLib")
target_compile_definitions(rex-gta4-metal-renderer PRIVATE
    GTA4_NATIVE_FONT_ASSET_ROOT="${LIBERTY_RECOMP_WORKSPACE_ROOT}/LibertyRecompLib/font_atlases")
target_link_libraries(rex-gta4-metal-renderer PUBLIC rexruntime xxHash::xxhash rex-gta4-metal-temporal
    "-framework Metal" "-framework QuartzCore" "-framework Foundation")

add_library(rexgpu-gta4-metal SHARED plugin_main.cpp graphics_system.mm)
add_library(rex::gpu-gta4-metal ALIAS rexgpu-gta4-metal)
set_target_properties(rexgpu-gta4-metal PROPERTIES EXPORT_NAME gpu-gta4-metal
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_link_libraries(rexgpu-gta4-metal PRIVATE rex-gta4-metal-renderer)

if(REXGLUE_BUILD_TESTS)
    add_executable(rex-scene-pass-graph-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_pass_graph_test.cpp"
        ../gta4_native/scene/pass_graph.cpp)
    add_executable(rex-scene-identity-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_identity_test.cpp")
    add_executable(rex-scene-resource-lifetime-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_resource_lifetime_test.cpp"
        "${REXGLUE_ROOT}/gta4-recomp/src/gta4_scene_resources.cpp")
    add_executable(rex-scene-resource-tracking-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_resource_tracking_test.cpp")
    foreach(scene_test rex-scene-pass-graph-test rex-scene-identity-test rex-scene-resource-lifetime-test rex-scene-resource-tracking-test)
        target_include_directories(${scene_test} PRIVATE "${REXGLUE_ROOT}/include" "${REXGLUE_ROOT}/src"
            "${REXGLUE_ROOT}/gta4-recomp/src")
        target_compile_options(${scene_test} PRIVATE -UNDEBUG)
    endforeach()
    set(SCENE_MODEL_REFERENCE "${CMAKE_CURRENT_BINARY_DIR}/scene_model_ppc_reference.inc")
    add_custom_command(OUTPUT "${SCENE_MODEL_REFERENCE}"
        COMMAND "${Python3_EXECUTABLE}" "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/extract_scene_model_reference.py"
            --generated "${REXGLUE_ROOT}/gta4-recomp/generated" --output "${SCENE_MODEL_REFERENCE}"
        DEPENDS "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/extract_scene_model_reference.py"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.4.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.5.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.6.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.7.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.13.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.18.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.32.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.81.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.80.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.27.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.46.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.65.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.66.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.78.cpp"
        VERBATIM)
    add_executable(rex-scene-model-traversal-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_model_traversal_test.cpp" "${SCENE_MODEL_REFERENCE}")
    target_include_directories(rex-scene-model-traversal-test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
        "${REXGLUE_ROOT}/gta4-recomp/src" "${REXGLUE_ROOT}/include" "${REXGLUE_ROOT}/thirdparty/simde")
    target_compile_options(rex-scene-model-traversal-test PRIVATE -UNDEBUG)
    set(SCENE_GEOMETRY_REFERENCE "${CMAKE_CURRENT_BINARY_DIR}/scene_geometry_ppc_reference.inc")
    add_custom_command(OUTPUT "${SCENE_GEOMETRY_REFERENCE}"
        COMMAND "${Python3_EXECUTABLE}" "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/extract_scene_geometry_reference.py"
            --generated "${REXGLUE_ROOT}/gta4-recomp/generated" --output "${SCENE_GEOMETRY_REFERENCE}"
        DEPENDS "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/extract_scene_geometry_reference.py"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.65.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.66.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.78.cpp"
        VERBATIM)
    add_executable(rex-scene-geometry-traversal-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_geometry_traversal_test.cpp" "${SCENE_GEOMETRY_REFERENCE}")
    target_include_directories(rex-scene-geometry-traversal-test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
        "${REXGLUE_ROOT}/gta4-recomp/src" "${REXGLUE_ROOT}/include" "${REXGLUE_ROOT}/thirdparty/simde")
    target_compile_options(rex-scene-geometry-traversal-test PRIVATE -UNDEBUG)
    set(SCENE_MATERIAL_REFERENCE "${CMAKE_CURRENT_BINARY_DIR}/scene_material_ppc_reference.inc")
    add_custom_command(OUTPUT "${SCENE_MATERIAL_REFERENCE}"
        COMMAND "${Python3_EXECUTABLE}" "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/extract_scene_material_reference.py"
            --generated "${REXGLUE_ROOT}/gta4-recomp/generated" --output "${SCENE_MATERIAL_REFERENCE}"
        DEPENDS "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/extract_scene_material_reference.py"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.65.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.78.cpp"
        VERBATIM)
    add_executable(rex-scene-material-evaluation-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_material_evaluation_test.cpp" "${SCENE_MATERIAL_REFERENCE}")
    target_include_directories(rex-scene-material-evaluation-test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
        "${REXGLUE_ROOT}/gta4-recomp/src" "${REXGLUE_ROOT}/include" "${REXGLUE_ROOT}/thirdparty/simde")
    target_compile_options(rex-scene-material-evaluation-test PRIVATE -UNDEBUG)
    set(SCENE_MATERIAL_BINDINGS_REFERENCE "${CMAKE_CURRENT_BINARY_DIR}/scene_material_bindings_ppc_reference.inc")
    add_custom_command(OUTPUT "${SCENE_MATERIAL_BINDINGS_REFERENCE}"
        COMMAND "${Python3_EXECUTABLE}" "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/extract_scene_material_reference.py"
            --bindings --generated "${REXGLUE_ROOT}/gta4-recomp/generated" --output "${SCENE_MATERIAL_BINDINGS_REFERENCE}"
        DEPENDS "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/extract_scene_material_reference.py"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.65.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.66.cpp"
            "${REXGLUE_ROOT}/gta4-recomp/generated/gta4_recomp.78.cpp"
        VERBATIM)
    add_executable(rex-scene-material-bindings-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_material_bindings_test.cpp" "${SCENE_MATERIAL_BINDINGS_REFERENCE}")
    target_include_directories(rex-scene-material-bindings-test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
        "${REXGLUE_ROOT}/gta4-recomp/src" "${REXGLUE_ROOT}/include" "${REXGLUE_ROOT}/thirdparty/simde")
    target_compile_options(rex-scene-material-bindings-test PRIVATE -UNDEBUG)
    foreach(scene_test rex-scene-pass-graph-test rex-scene-identity-test
        rex-scene-resource-lifetime-test rex-scene-resource-tracking-test
        rex-scene-model-traversal-test rex-scene-geometry-traversal-test
        rex-scene-material-evaluation-test rex-scene-material-bindings-test)
        target_sources(${scene_test} PRIVATE "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_backend_fixture.cpp")
    endforeach()
    add_executable(rex-scene-texture-versions-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_texture_versions_gpu_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/scene_texture_versions_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_options(rex-scene-texture-versions-test PRIVATE -UNDEBUG)
    target_link_libraries(rex-scene-texture-versions-test PRIVATE rex-gta4-metal-renderer)
    add_executable(rex-metal-pipeline-lookup-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_pipeline_lookup_test.cpp")
    target_include_directories(rex-metal-pipeline-lookup-test PRIVATE "${REXGLUE_ROOT}/src")
    target_compile_options(rex-metal-pipeline-lookup-test PRIVATE -UNDEBUG)
    add_executable(rex-metal-shader-metadata-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_shader_metadata_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_shader_metadata_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(rex-metal-shader-metadata-test PRIVATE rex-gta4-metal-renderer)
    add_executable(rex-metal-state-tracking-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_state_tracking_test.cpp")
    target_include_directories(rex-metal-state-tracking-test PRIVATE
        "${REXGLUE_ROOT}/include" "${REXGLUE_ROOT}/src")
    target_compile_options(rex-metal-state-tracking-test PRIVATE -UNDEBUG)
    add_executable(rex-metal-encoder-residency-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_encoder_residency_gpu_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_encoder_residency_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_include_directories(rex-metal-encoder-residency-test PRIVATE "${REXGLUE_ROOT}/src")
    target_link_libraries(rex-metal-encoder-residency-test PRIVATE "-framework Metal" "-framework Foundation")
    add_executable(rex-metal-upload-arena-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_upload_arena_cpu_test.mm"
        "${REXGLUE_ROOT}/src/ui/metal/upload_arena.mm" "${REXGLUE_ROOT}/src/ui/metal/frame_ring.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_upload_arena_cpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_compile_options(rex-metal-upload-arena-test PRIVATE -fobjc-arc)
    target_include_directories(rex-metal-upload-arena-test PRIVATE "${REXGLUE_ROOT}/src")
    target_link_libraries(rex-metal-upload-arena-test PRIVATE "-framework Metal" "-framework Foundation")
    add_executable(rex-metal-constant-cache-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_constant_cache_test.cpp")
    target_include_directories(rex-metal-constant-cache-test PRIVATE "${REXGLUE_ROOT}/src")
    target_compile_options(rex-metal-constant-cache-test PRIVATE -UNDEBUG)
    add_executable(rex-metal-modern-sky-probe-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_modern_sky_probe_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_modern_sky_probe_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(rex-metal-modern-sky-probe-test PRIVATE rex-gta4-metal-renderer)
    add_executable(rex-metal-render-phase-stack-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_render_phase_stack_test.cpp")
    target_include_directories(rex-metal-render-phase-stack-test PRIVATE
        "${REXGLUE_ROOT}/include" "${REXGLUE_ROOT}/src")
    add_executable(rex-metal-temporal-pacing-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_pacing_test.cpp")
    target_link_libraries(rex-metal-temporal-pacing-test PRIVATE rexruntime)
    add_executable(rex-metal-temporal-draw-policy-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_draw_policy_test.cpp")
    target_include_directories(rex-metal-temporal-draw-policy-test PRIVATE
        "${REXGLUE_ROOT}/include" "${REXGLUE_ROOT}/src")
    add_executable(rex-metal-temporal-queue-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_queue_gpu_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_queue_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(rex-metal-temporal-queue-test PRIVATE rex-gta4-metal-renderer)
    add_executable(rex-metal-temporal-live-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_live_gpu_test.mm"
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_coverage_gpu_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_live_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(rex-metal-temporal-live-test PRIVATE rex-gta4-metal-renderer)
    add_executable(rex-metal-temporal-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_gpu_test.mm"
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_coverage_gpu_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_gpu_test.mm"
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_coverage_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(rex-metal-temporal-test PRIVATE rex-gta4-metal-temporal)
    add_executable(rex-metal-temporal-motion-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_motion_gpu_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_temporal_motion_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(rex-metal-temporal-motion-test PRIVATE rex-gta4-metal-temporal)
    add_executable(rex-metal-sun-shafts-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_sun_shafts_gpu_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_sun_shafts_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(rex-metal-sun-shafts-test PRIVATE rex-gta4-metal-renderer)
    add_executable(rex-metal-dof-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_dof_gpu_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_dof_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(rex-metal-dof-test PRIVATE rex-gta4-metal-renderer)
    add_executable(rex-metal-output-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_output_gpu_test.mm"
        "${REXGLUE_ROOT}/src/ui/metal/immediate_drawer.mm")
    # The production presenter and drawer share hidden context RTTI in rexui.
    # Keep the test-created context and its drawer in the same module too.
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_output_gpu_test.mm"
        "${REXGLUE_ROOT}/src/ui/metal/immediate_drawer.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    set_target_properties(rex-metal-output-test PROPERTIES CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON)
    target_link_libraries(rex-metal-output-test PRIVATE rex-gta4-metal-renderer)
    add_executable(rex-metal-renderer-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_renderer_gpu_test.mm")
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_renderer_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(rex-metal-renderer-test PRIVATE rex-gta4-metal-renderer)
    add_executable(rex-metal-resources-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_resources_gpu_test.mm"
        )
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_resources_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_include_directories(rex-metal-resources-test PRIVATE "${REXGLUE_ROOT}/src")
    target_link_libraries(rex-metal-resources-test PRIVATE rex-gta4-metal-renderer "-framework Metal" "-framework Foundation")
    add_executable(rex-metal-frontend-test EXCLUDE_FROM_ALL
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_frontend_gpu_test.mm"
        guest_state.cpp)
    set_source_files_properties("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/tests/metal_frontend_gpu_test.mm"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_include_directories(rex-metal-frontend-test PRIVATE "${REXGLUE_ROOT}/src")
    target_link_libraries(rex-metal-frontend-test PRIVATE rexruntime
        "-framework Metal" "-framework Foundation")
endif()
