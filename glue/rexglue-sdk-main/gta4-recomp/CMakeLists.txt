cmake_minimum_required(VERSION 3.25)
project(gta4_recomp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/generated/sources.cmake")
    message(FATAL_ERROR
        "gta4-recomp generated sources are missing. Build rexglue and run "
        "'rexglue codegen gta4_manifest.toml'.")
endif()

include(generated/sources.cmake)

# Desktop executable: a macOS app bundle, or a plain Linux executable with its
# runtime, GPU plugins and resources beside it (docs/port_plan/linux.md).
set(GTA4_RECOMP_DESKTOP_APP OFF)
if(LIBERTY_RECOMP_TARGET_PLATFORM STREQUAL "desktop" AND
   (APPLE OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    set(GTA4_RECOMP_DESKTOP_APP ON)
endif()

if(GTA4_RECOMP_DESKTOP_APP)
    find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
    find_package(CURL REQUIRED)
    find_package(OpenSSL 3.0 REQUIRED COMPONENTS Crypto)
    # The Apple SDK is already supplied through CMAKE_OSX_SYSROOT. Re-adding
    # its usr/include directory through CURL::libcurl makes Homebrew libc++
    # combine headers outside and inside the sysroot, which breaks fundamental
    # Darwin typedefs with current Xcode SDKs.
    if(CURL_INCLUDE_DIR MATCHES "/MacOSX[^/]*/usr/include$")
        set_property(TARGET CURL::libcurl PROPERTY INTERFACE_INCLUDE_DIRECTORIES "")
    endif()

    set(LIBERTY_GC_MACOS_ENTITLEMENTS
        "${CMAKE_CURRENT_SOURCE_DIR}/res/macos/LibertyRecomp.entitlements")
    set(LIBERTY_BUTTON_PROMPT_SOURCE
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/LibertyRecompLib/private/button_prompts")
    set(LIBERTY_BUTTON_PROMPT_RESOURCES)
    foreach(LIBERTY_BUTTON_PROMPT_VARIANT
            xbox360 xbox_one xbox_series_x ps3 ps4 ps5 switch steam_controller steam_deck)
        set(LIBERTY_BUTTON_PROMPT_RESOURCE
            "${LIBERTY_BUTTON_PROMPT_SOURCE}/${LIBERTY_BUTTON_PROMPT_VARIANT}/buttons_360.xtd")
        list(APPEND LIBERTY_BUTTON_PROMPT_RESOURCES "${LIBERTY_BUTTON_PROMPT_RESOURCE}")
        set_source_files_properties("${LIBERTY_BUTTON_PROMPT_RESOURCE}" PROPERTIES
            MACOSX_PACKAGE_LOCATION "Resources/button_prompts/${LIBERTY_BUTTON_PROMPT_VARIANT}")
    endforeach()

    set(LIBERTY_VECTOR_FONT_RESOURCES)
    set(LIBERTY_VECTOR_FONT_SOURCE
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/LibertyRecompLib/font_atlases")
    foreach(LIBERTY_VECTOR_FONT_NAME font1 font2 font3)
        set(LIBERTY_VECTOR_FONT_RESOURCE
            "${LIBERTY_VECTOR_FONT_SOURCE}/${LIBERTY_VECTOR_FONT_NAME}.png")
        list(APPEND LIBERTY_VECTOR_FONT_RESOURCES "${LIBERTY_VECTOR_FONT_RESOURCE}")
        set_source_files_properties("${LIBERTY_VECTOR_FONT_RESOURCE}" PROPERTIES
            MACOSX_PACKAGE_LOCATION "Resources/font_atlases")
    endforeach()
    set(LIBERTY_VECTOR_FONT_MANIFEST
        "${LIBERTY_VECTOR_FONT_SOURCE}/manifest.json")
    list(APPEND LIBERTY_VECTOR_FONT_RESOURCES "${LIBERTY_VECTOR_FONT_MANIFEST}")
    set_source_files_properties("${LIBERTY_VECTOR_FONT_MANIFEST}" PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources/font_atlases")
    foreach(LIBERTY_VECTOR_FONT_EPISODE tlad tbogt)
        foreach(LIBERTY_VECTOR_FONT_NAME font1 font2 font3)
            set(LIBERTY_VECTOR_FONT_RESOURCE
                "${LIBERTY_VECTOR_FONT_SOURCE}/${LIBERTY_VECTOR_FONT_EPISODE}/${LIBERTY_VECTOR_FONT_NAME}.png")
            list(APPEND LIBERTY_VECTOR_FONT_RESOURCES "${LIBERTY_VECTOR_FONT_RESOURCE}")
            set_source_files_properties("${LIBERTY_VECTOR_FONT_RESOURCE}" PROPERTIES
                MACOSX_PACKAGE_LOCATION
                    "Resources/font_atlases/${LIBERTY_VECTOR_FONT_EPISODE}")
        endforeach()
        set(LIBERTY_VECTOR_FONT_EPISODE_MANIFEST
            "${LIBERTY_VECTOR_FONT_SOURCE}/${LIBERTY_VECTOR_FONT_EPISODE}/manifest.json")
        list(APPEND LIBERTY_VECTOR_FONT_RESOURCES
            "${LIBERTY_VECTOR_FONT_EPISODE_MANIFEST}")
        set_source_files_properties("${LIBERTY_VECTOR_FONT_EPISODE_MANIFEST}" PROPERTIES
            MACOSX_PACKAGE_LOCATION
                "Resources/font_atlases/${LIBERTY_VECTOR_FONT_EPISODE}")
    endforeach()

    # Touch-control icons, one PNG per action icon id. Regenerate them with
    # tools/prepare_touch_icons.py; the overlay loads Resources/touch_icons.
    file(GLOB LIBERTY_TOUCH_ICON_RESOURCES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/res/touch_icons/*.png")
    set_source_files_properties(${LIBERTY_TOUCH_ICON_RESOURCES} PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources/touch_icons")

    set(LIBERTY_RPF_AES_KEY_SOURCE
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/LibertyRecompLib/aes_key.bin")
    set(LIBERTY_RPF_AES_KEY_RESOURCES)
    if(EXISTS "${LIBERTY_RPF_AES_KEY_SOURCE}")
        list(APPEND LIBERTY_RPF_AES_KEY_RESOURCES
            "${LIBERTY_RPF_AES_KEY_SOURCE}")
        set_source_files_properties("${LIBERTY_RPF_AES_KEY_SOURCE}" PROPERTIES
            MACOSX_PACKAGE_LOCATION "Resources")
    else()
        message(STATUS
            "LibertyRecompLib/aes_key.bin is not present; the app will build "
            "without the optional game-install key resource")
    endif()

    set(LIBERTY_DESKTOP_ICON
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/LibertyRecomp/res/macos/game_icon.icns")
    set_source_files_properties("${LIBERTY_DESKTOP_ICON}" PROPERTIES
        MACOSX_PACKAGE_LOCATION "Resources")

    set(scene_triangle_writers "${CMAKE_CURRENT_BINARY_DIR}/gta4_scene_triangle_writers.inc")
    add_custom_command(OUTPUT "${scene_triangle_writers}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/lower_scene_triangle_writers.py"
                --generated "${CMAKE_CURRENT_SOURCE_DIR}/generated" --output "${scene_triangle_writers}"
        DEPENDS tools/lower_scene_triangle_writers.py generated/gta4_recomp.16.cpp generated/gta4_recomp.17.cpp
        VERBATIM)

    set(scene_target_passes "${CMAKE_CURRENT_BINARY_DIR}/gta4_scene_target_passes.inc")
    add_custom_command(OUTPUT "${scene_target_passes}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/lower_scene_target_passes.py"
                --generated "${CMAKE_CURRENT_SOURCE_DIR}/generated" --output "${scene_target_passes}"
        DEPENDS tools/lower_scene_target_passes.py generated/gta4_recomp.10.cpp generated/gta4_recomp.32.cpp
                generated/gta4_recomp.65.cpp generated/gta4_recomp.66.cpp
        VERBATIM)

    set(scene_screen_dispatch "${CMAKE_CURRENT_BINARY_DIR}/gta4_scene_screen_dispatch.inc")
    add_custom_command(OUTPUT "${scene_screen_dispatch}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/lower_scene_screen_layers.py"
                --generated "${CMAKE_CURRENT_SOURCE_DIR}/generated" --output "${scene_screen_dispatch}"
        DEPENDS tools/lower_scene_screen_layers.py generated/gta4_recomp.0.cpp generated/gta4_recomp.10.cpp
        VERBATIM)

    set(scene_procedures "${CMAKE_CURRENT_BINARY_DIR}/gta4_scene_procedures.inc")
    add_custom_command(OUTPUT "${scene_procedures}"
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/lower_scene_procedures.py"
                --generated "${CMAKE_CURRENT_SOURCE_DIR}/generated" --output "${scene_procedures}"
        DEPENDS tools/lower_scene_procedures.py
                generated/gta4_recomp.0.cpp generated/gta4_recomp.2.cpp generated/gta4_recomp.4.cpp
                generated/gta4_recomp.5.cpp generated/gta4_recomp.6.cpp generated/gta4_recomp.9.cpp
                generated/gta4_recomp.10.cpp generated/gta4_recomp.11.cpp generated/gta4_recomp.12.cpp
                generated/gta4_recomp.13.cpp generated/gta4_recomp.17.cpp generated/gta4_recomp.18.cpp
                generated/gta4_recomp.19.cpp generated/gta4_recomp.20.cpp generated/gta4_recomp.32.cpp
                generated/gta4_recomp.56.cpp generated/gta4_recomp.57.cpp generated/gta4_recomp.65.cpp
        VERBATIM)

    set(GTA4_RECOMP_APP_SOURCES
        "${scene_procedures}"
        "${scene_triangle_writers}"
        "${scene_screen_dispatch}"
        "${scene_target_passes}"
        src/main.cpp
        src/gta4_app.cpp
        src/gta4_frontend_hooks.cpp
        src/gta4_font_selection_trace.cpp
        src/gta4_presentation_options.cpp
        src/gta4_presentation_hooks.cpp
        src/gta4_aspect_hooks.cpp
        src/gta4_quicksave_hooks.cpp
        src/gta4_input_hooks.cpp
        src/gta4_sony_feedback.cpp
        src/gta4_sony_event_hooks.cpp
        src/gta4_loading_parallax_fix.cpp
        src/gta4_motion_bridge.cpp
        src/gta4_motion_hooks.cpp
        src/gta4_motion_vehicle_hooks.cpp
        src/gta4_audio_lifetime_trace.cpp
        src/gta4_audio_ramped_mix.cpp
        src/gta4_lzx_hooks.cpp
        src/gta4_multiplayer_64_hooks.cpp
        src/gta4_online_hooks.cpp
        src/gta4_native_hooks.cpp
        src/gta4_scene_resources.cpp
        src/gta4_population_hooks.cpp
        src/gta4_streaming_diagnostics.cpp
        src/gta4_streaming_hooks.cpp
        src/gta4_touch_coordinator.cpp
        src/gta4_transition_hooks.cpp
        src/install/gta4_install_dialog.cpp
        src/install/gta4_installer.cpp
        src/install/gta4_rpf_extractor.cpp
        src/install/gta4_source_inspector.cpp
        src/legal_screen_trace.cpp
        src/rpf_button_prompts.cpp
        src/input/text_chat_dialog.cpp
        src/input/context_touch_controls.cpp
        src/input/context_touch_context.cpp
        src/input/context_touch_camera_hooks.cpp
        src/input/context_touch_settings.cpp
        src/input/context_touch_draw.cpp
        src/input/context_touch_layout.cpp
        src/input/context_touch_activity.cpp
        src/input/context_touch_activity_context.cpp
        src/input/context_touch_activity_layout.cpp
        src/input/context_touch_overlay.cpp
        src/gta4_touch_guest_hooks.cpp
        src/network/community_multiplayer.cpp
        src/network/gta4_voice_audio.cpp
        "${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/crypto/rijndael-alg-fst.c"
        ${GENERATED_SOURCES}
    )

    if(APPLE)
        add_executable(LibertyRecomp MACOSX_BUNDLE
            ${GTA4_RECOMP_APP_SOURCES}
            "${LIBERTY_DESKTOP_ICON}"
            src/achievement_bridge_gc.mm
            src/input/user_music_player.mm
            src/network/gta4_microphone_permission.mm
            "${LIBERTY_GC_MACOS_ENTITLEMENTS}"
            ${LIBERTY_BUTTON_PROMPT_RESOURCES}
            ${LIBERTY_VECTOR_FONT_RESOURCES}
            ${LIBERTY_TOUCH_ICON_RESOURCES}
            ${LIBERTY_RPF_AES_KEY_RESOURCES}
        )
    else()
        # Portable versions of the three Objective-C++ features. Resources are
        # staged in step 4 of docs/port_plan/linux.md.
        add_executable(LibertyRecomp
            ${GTA4_RECOMP_APP_SOURCES}
            src/achievement_bridge_none.cpp
            src/input/user_music_player_none.cpp
            src/network/gta4_microphone_permission_none.cpp
        )
    endif()

    # The startup registrar is one very large straight-line function. Avoid
    # optimizer memory/swap spikes for that file only; all gameplay translation
    # units retain the release optimization level. Generated source is untouched.
    set_property(SOURCE generated/gta4_register.cpp APPEND PROPERTY COMPILE_OPTIONS
        "$<$<CONFIG:Release>:-O0>")

    if(APPLE)
        set_source_files_properties(
            src/achievement_bridge_gc.mm
            src/network/gta4_microphone_permission.mm
            src/input/user_music_player.mm
            PROPERTIES
            COMPILE_OPTIONS "-fobjc-arc"
        )
    endif()

    target_include_directories(LibertyRecomp PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/generated
        ${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/crypto
        ${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/imgui
        ${CMAKE_CURRENT_SOURCE_DIR}/../thirdparty/inja/third_party/include
    )
    # This hook shares the native temporal camera/history policy headers.
    set_property(SOURCE src/gta4_native_hooks.cpp APPEND PROPERTY INCLUDE_DIRECTORIES
        "${CMAKE_CURRENT_SOURCE_DIR}/../src" "${CMAKE_CURRENT_BINARY_DIR}")

    set_source_files_properties(src/gta4_sony_feedback.cpp src/gta4_sony_event_hooks.cpp
        PROPERTIES COMPILE_DEFINITIONS GTA4_SONY_PRIMARY_PLAYER_ALIAS)

    # Offer vendor temporal upscalers in the frontend only when this build
    # contains them; the renderer's capability query still gates each device.
    if(TARGET rexglue_fidelityfx_vulkan)
        target_compile_definitions(LibertyRecomp PRIVATE LIBERTY_HAS_FSR3=1)
    endif()
    if(TARGET rexglue_dlss_sdk)
        target_compile_definitions(LibertyRecomp PRIVATE LIBERTY_HAS_DLSS=1)
    endif()
    if(TARGET rexglue_xess_sdk)
        target_compile_definitions(LibertyRecomp PRIVATE LIBERTY_HAS_XESS=1)
    endif()

    target_compile_definitions(LibertyRecomp PRIVATE
        GTA4_TOUCH_PRIMARY_PLAYER_ALIAS=1
        GTA4_RECOMP_ASSET_XEX="${CMAKE_CURRENT_SOURCE_DIR}/assets/default_v8.xex"
        GTA4_BUTTON_PROMPT_ASSET_ROOT="${LIBERTY_BUTTON_PROMPT_SOURCE}"
        GTA4_RPF_AES_KEY_SOURCE="${LIBERTY_RPF_AES_KEY_SOURCE}"
    )

    # Compile just the upstream viewport code used by the scene renderer.
    # A native object avoids pulling the viewer, Bevy or a Rust runtime into the app.
    find_program(scene_rustc rustc REQUIRED)
    set(scene_rust_src "${CMAKE_CURRENT_SOURCE_DIR}/src/gta4_scene_view.rs")
    set(scene_upstream "${LIBERTY_RECOMP_WORKSPACE_ROOT}/third_party/large-steal-car-4")
    set(scene_archs "${CMAKE_OSX_ARCHITECTURES}")
    if(NOT scene_archs)
        set(scene_archs "${CMAKE_SYSTEM_PROCESSOR}")
    endif()
    set(scene_objects)
    foreach(arch IN LISTS scene_archs)
        string(REPLACE "arm64" "aarch64" rust_arch "${arch}")
        set(obj "${CMAKE_CURRENT_BINARY_DIR}/scene_view_${arch}.o")
        if(APPLE)
            set(scene_rust_launcher "${CMAKE_COMMAND}" -E env
                "MACOSX_DEPLOYMENT_TARGET=${CMAKE_OSX_DEPLOYMENT_TARGET}")
            set(scene_rust_target "${rust_arch}-apple-darwin")
        else()
            set(scene_rust_launcher)
            set(scene_rust_target "${rust_arch}-unknown-linux-gnu")
        endif()
        add_custom_command(OUTPUT "${obj}"
            COMMAND ${scene_rust_launcher}
                "${scene_rustc}" --edition=2024 --crate-type=lib --emit=obj -C opt-level=3 -C panic=abort
                --target "${scene_rust_target}" "${scene_rust_src}" -o "${obj}"
            DEPENDS "${scene_rust_src}" "${scene_upstream}/viewports.rs" "${scene_upstream}/grcviewport.rs"
            VERBATIM)
        list(APPEND scene_objects "${obj}")
    endforeach()
    list(LENGTH scene_objects scene_arch_count)
    if(scene_arch_count GREATER 1)
        set(scene_obj "${CMAKE_CURRENT_BINARY_DIR}/scene_view.o")
        add_custom_command(OUTPUT "${scene_obj}" COMMAND lipo -create ${scene_objects} -output "${scene_obj}"
            DEPENDS ${scene_objects} VERBATIM)
    else()
        set(scene_obj ${scene_objects})
    endif()
    set_source_files_properties("${scene_obj}" PROPERTIES GENERATED TRUE EXTERNAL_OBJECT TRUE)
    target_sources(LibertyRecomp PRIVATE "${scene_obj}")

    target_link_libraries(LibertyRecomp PRIVATE
        rex::runtime
        xxHash::xxhash
        CURL::libcurl
        OpenSSL::Crypto
        SDL3::SDL3
        utf8cpp
        z
    )
    if(APPLE)
        target_link_libraries(LibertyRecomp PRIVATE
            "-framework AVFoundation"
            "-framework GameKit"
        )
    endif()

    if(APPLE)
        include("${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/metal/MetalShaderArchive.cmake")
        liberty_add_metal_shader_archive(LibertyRecomp "${LIBERTY_RECOMP_WORKSPACE_ROOT}")
    endif()
    liberty_stage_vulkan_temporal_archive(LibertyRecomp)

    if(APPLE)
        get_property(LIBERTY_METAL_PASS_LIBRARY GLOBAL PROPERTY REX_METAL_PASSES_LIBRARY)
        if(LIBERTY_METAL_PASS_LIBRARY)
            set_source_files_properties("${LIBERTY_METAL_PASS_LIBRARY}" PROPERTIES
                GENERATED TRUE MACOSX_PACKAGE_LOCATION "Resources/metal")
            target_sources(LibertyRecomp PRIVATE "${LIBERTY_METAL_PASS_LIBRARY}")
            add_dependencies(LibertyRecomp rexui_metal_passes)
            set_property(TARGET LibertyRecomp APPEND PROPERTY LINK_DEPENDS "${LIBERTY_METAL_PASS_LIBRARY}")
        endif()

        rexglue_configure_target(LibertyRecomp GPU_PLUGINS xenos gta4-native gta4-metal)
    else()
        # gta4-metal is built only on Apple platforms.
        rexglue_configure_target(LibertyRecomp GPU_PLUGINS xenos gta4-native)
        set_target_properties(LibertyRecomp PROPERTIES
            OUTPUT_NAME "LibertyRecomp"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/LibertyRecomp"
        )

        # Stage the bundle resources beside the executable. Each file's
        # MACOSX_PACKAGE_LOCATION ("Resources/<dir>") names its place in the
        # macOS bundle; Linux uses the same layout under resources/ (see
        # src/gta4_resource_paths.h).
        set(GTA4_RECOMP_LINUX_RESOURCES
            ${LIBERTY_BUTTON_PROMPT_RESOURCES}
            ${LIBERTY_VECTOR_FONT_RESOURCES}
            ${LIBERTY_TOUCH_ICON_RESOURCES}
            ${LIBERTY_RPF_AES_KEY_RESOURCES}
        )
        set(GTA4_RECOMP_RESOURCE_COMMANDS)
        foreach(resource IN LISTS GTA4_RECOMP_LINUX_RESOURCES)
            get_source_file_property(resource_location "${resource}" MACOSX_PACKAGE_LOCATION)
            if(NOT resource_location MATCHES "^Resources(/|$)")
                message(FATAL_ERROR "No bundle location for resource ${resource}")
            endif()
            string(REGEX REPLACE "^Resources" "resources" resource_location "${resource_location}")
            set(resource_dir "$<TARGET_FILE_DIR:LibertyRecomp>/${resource_location}")
            list(APPEND GTA4_RECOMP_RESOURCE_COMMANDS
                COMMAND "${CMAKE_COMMAND}" -E make_directory "${resource_dir}"
                COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${resource}" "${resource_dir}/")
        endforeach()
        add_custom_command(TARGET LibertyRecomp POST_BUILD
            ${GTA4_RECOMP_RESOURCE_COMMANDS}
            COMMENT "Staging LibertyRecomp resources..."
            VERBATIM)
        # Restage when only a resource changes, as the macOS bundle does.
        set_property(TARGET LibertyRecomp APPEND PROPERTY LINK_DEPENDS
            ${GTA4_RECOMP_LINUX_RESOURCES})

        # Install (component LibertyRecomp):
        #   <prefix>/lib/LibertyRecomp/  the staged folder: executable, SDK
        #                                libraries ($ORIGIN RUNPATH), resources/
        #   <prefix>/bin/LibertyRecomp   symlink to the executable, which finds
        #                                its folder through /proc/self/exe
        #   <prefix>/share/applications and share/icons/hicolor
        # The game keeps all mutable data under $XDG_DATA_HOME/LibertyRecomp,
        # so the prefix may be read-only.
        include(GNUInstallDirs)
        set(GTA4_RECOMP_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/LibertyRecomp")
        set(GTA4_RECOMP_APP_ID "io.github.ozordi.libertyrecomp")
        install(DIRECTORY "${CMAKE_BINARY_DIR}/LibertyRecomp/"
            DESTINATION "${GTA4_RECOMP_INSTALL_DIR}"
            USE_SOURCE_PERMISSIONS
            COMPONENT LibertyRecomp
            PATTERN "logs" EXCLUDE)
        file(RELATIVE_PATH GTA4_RECOMP_BIN_LINK
            "/prefix/${CMAKE_INSTALL_BINDIR}"
            "/prefix/${GTA4_RECOMP_INSTALL_DIR}/LibertyRecomp")
        install(CODE "
            set(_gta4_bin \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\")
            file(MAKE_DIRECTORY \"\${_gta4_bin}\")
            message(STATUS \"Installing: \${_gta4_bin}/LibertyRecomp -> ${GTA4_RECOMP_BIN_LINK}\")
            file(CREATE_LINK \"${GTA4_RECOMP_BIN_LINK}\" \"\${_gta4_bin}/LibertyRecomp\" SYMBOLIC)
            " COMPONENT LibertyRecomp)
        install(FILES
            "${LIBERTY_RECOMP_WORKSPACE_ROOT}/LibertyRecomp/res/linux/${GTA4_RECOMP_APP_ID}.desktop"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/applications"
            COMPONENT LibertyRecomp)
        foreach(icon_size 16 24 32 48 64 128 256 512)
            install(FILES
                "${LIBERTY_RECOMP_WORKSPACE_ROOT}/LibertyRecomp/res/icons/png/${icon_size}.png"
                DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/${icon_size}x${icon_size}/apps"
                RENAME "${GTA4_RECOMP_APP_ID}.png"
                COMPONENT LibertyRecomp)
        endforeach()
    endif()

    if(APPLE)

    # rexglue_configure_target stages the Vulkan loader and its companion
    # runtime from the selected SDK.  MoltenVK itself is built from the
    # workspace, however, and may contain title-required fixes that are not in
    # the installed SDK copy.  Make the workspace build authoritative in the
    # same runtime directory after the generic staging command has run.
    if(TARGET MoltenVK)
        add_dependencies(LibertyRecomp MoltenVK)
        # The target dependency establishes build order, but by itself it does
        # not rerun this target's POST_BUILD events when only MoltenVK changes.
        # Make the driver a file-level link dependency so the app is relinked
        # and the authoritative workspace driver is restaged after the generic
        # SDK runtime staging step.
        set_property(TARGET LibertyRecomp APPEND PROPERTY LINK_DEPENDS
            "$<TARGET_FILE:MoltenVK>"
        )
        add_custom_command(TARGET LibertyRecomp POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "$<TARGET_BUNDLE_CONTENT_DIR:LibertyRecomp>/Resources/vulkan/lib"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:MoltenVK>"
                "$<TARGET_BUNDLE_CONTENT_DIR:LibertyRecomp>/Resources/vulkan/lib/libMoltenVK.dylib"
            COMMENT "Staging the workspace MoltenVK runtime..."
            VERBATIM
        )
    endif()

    set_target_properties(LibertyRecomp PROPERTIES
        OUTPUT_NAME "Liberty Recompiled"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/LibertyRecomp"
        MACOSX_BUNDLE_INFO_PLIST
            "${CMAKE_CURRENT_SOURCE_DIR}/res/macos/MacOSXBundleInfo.plist.in"
        MACOSX_BUNDLE_GUI_IDENTIFIER "${LIBERTY_MACOS_BUNDLE_IDENTIFIER}"
        MACOSX_BUNDLE_BUNDLE_NAME "Liberty Recompiled"
        MACOSX_BUNDLE_ICON_FILE "game_icon.icns"
        MACOSX_BUNDLE_BUNDLE_VERSION "1.0.0"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "1.0.0"
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${LIBERTY_MACOS_BUNDLE_IDENTIFIER}"
    )

    # An icon-only update must rerun the bundle signing step too.
    set_property(TARGET LibertyRecomp APPEND PROPERTY LINK_DEPENDS "${LIBERTY_DESKTOP_ICON}")
    # Atlas-only updates also change the bundle seal. Relink so the existing
    # post-build signing step runs after CMake copies the new font resources.
    set_property(TARGET LibertyRecomp APPEND PROPERTY LINK_DEPENDS
        ${LIBERTY_VECTOR_FONT_RESOURCES} ${LIBERTY_TOUCH_ICON_RESOURCES})

    set(LIBERTY_MACOS_RUNTIME_BUNDLER
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/cmake/BundleMacOSRuntime.cmake")
    set(LIBERTY_MACOS_BUNDLE_VERIFIER
        "${LIBERTY_RECOMP_WORKSPACE_ROOT}/tools/verify_macos_bundle.py")
    set_property(TARGET LibertyRecomp APPEND PROPERTY LINK_DEPENDS
        "${LIBERTY_MACOS_RUNTIME_BUNDLER}" "${LIBERTY_MACOS_BUNDLE_VERIFIER}")
    get_filename_component(_liberty_compiler_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
    get_filename_component(_liberty_compiler_prefix "${_liberty_compiler_bin}" DIRECTORY)
    add_custom_command(TARGET LibertyRecomp POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            "-DAPP_BUNDLE=$<TARGET_BUNDLE_DIR:LibertyRecomp>"
            "-DSIGN_IDENTITY=${LIBERTY_MACOS_CODE_SIGN_IDENTITY}"
            "-DRUNTIME_SEARCH_DIRS=${_liberty_compiler_prefix}/lib/c++;${_liberty_compiler_prefix}/lib/unwind;$<TARGET_FILE_DIR:OpenSSL::Crypto>"
            -P "${LIBERTY_MACOS_RUNTIME_BUNDLER}"
        COMMENT "Embedding and signing non-system macOS runtime dependencies..."
        VERBATIM)

    if(LIBERTY_MACOS_CODE_SIGN_IDENTITY)
        set_target_properties(LibertyRecomp PROPERTIES
            XCODE_ATTRIBUTE_CODE_SIGN_ENTITLEMENTS "${LIBERTY_GC_MACOS_ENTITLEMENTS}"
        )
        add_custom_command(TARGET LibertyRecomp POST_BUILD
            COMMAND /usr/bin/codesign
                --force
                --sign "${LIBERTY_MACOS_CODE_SIGN_IDENTITY}"
                --entitlements "${LIBERTY_GC_MACOS_ENTITLEMENTS}"
                "$<TARGET_BUNDLE_DIR:LibertyRecomp>"
            COMMENT "Signing macOS bundle with Game Center and audio-input entitlements..."
        )
    else()
        # Game Center is a restricted entitlement. Attaching it to an ad-hoc
        # signature causes AMFI to kill the process before main. Unsandboxed
        # microphone access is authorized by TCC using the bundle usage
        # description, so development bundles must be signed without the
        # restricted entitlement set.
        add_custom_command(TARGET LibertyRecomp POST_BUILD
            COMMAND /usr/bin/codesign
                --force
                --sign "-"
                "$<TARGET_BUNDLE_DIR:LibertyRecomp>"
            COMMENT "Ad-hoc signing macOS development bundle..."
        )
    endif()
    add_custom_command(TARGET LibertyRecomp POST_BUILD
        COMMAND "${Python3_EXECUTABLE}" "${LIBERTY_MACOS_BUNDLE_VERIFIER}"
            "$<TARGET_BUNDLE_DIR:LibertyRecomp>" --arch "${CMAKE_OSX_ARCHITECTURES}"
        COMMENT "Verifying macOS runtime closure, architecture, minimum OS, and signature..."
        VERBATIM)
    endif()  # APPLE bundle packaging
else()
    add_library(gta4_recomp INTERFACE)
    target_include_directories(gta4_recomp INTERFACE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/generated
    )
    set(GTA4_RECOMP_GENERATED_SOURCES ${GENERATED_SOURCES} PARENT_SCOPE)
endif()

if(TARGET LibertyRecomp AND COMMAND rexglue_stage_dlss_runtime)
    rexglue_stage_dlss_runtime(LibertyRecomp)
endif()
if(TARGET LibertyRecomp AND COMMAND rexglue_stage_xess_runtime)
    rexglue_stage_xess_runtime(LibertyRecomp)
endif()

if(TARGET rex::rexglue)
    add_custom_target(gta4_codegen
        COMMAND $<TARGET_FILE:rex::rexglue> codegen
                ${CMAKE_CURRENT_SOURCE_DIR}/gta4_manifest.toml
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        COMMENT "Generating recompiled code for GTA IV"
        VERBATIM
    )
endif()
