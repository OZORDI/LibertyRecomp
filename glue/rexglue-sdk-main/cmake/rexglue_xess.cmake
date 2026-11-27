include_guard(GLOBAL)

# Intel XeSS Super Resolution for the native Vulkan renderer. The SDK's Vulkan
# runtime (libxess.dll) is Windows x64 only; XeSS frame generation is D3D12
# only and is therefore not offered. The runtime is loaded dynamically from
# beside the executable, so builds without it report XeSS as unavailable.
option(REXGLUE_ENABLE_XESS "Build native Vulkan Intel XeSS Super Resolution" OFF)
set(REXGLUE_XESS_SOURCE_DIR "" CACHE PATH
    "Unmodified Intel XeSS SDK directory (github.com/intel/xess release, 2.x or newer)")

# Always compile the capability and adapter entry points so unsupported builds
# produce an explicit unavailable result instead of lying about feature support.
function(rexglue_enable_xess target)
    if(NOT REXGLUE_USE_VULKAN)
        return()
    endif()
    target_sources(${target} PRIVATE
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../src/graphics/gta4_native/temporal/xess_bootstrap.cpp"
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../src/graphics/gta4_native/temporal/xess_upscaler.cpp")
    if(TARGET rexglue_xess_sdk)
        target_link_libraries(${target} PRIVATE rexglue_xess_sdk)
        target_compile_definitions(${target} PRIVATE REX_HAS_XESS=1)
    endif()
endfunction()

function(rexglue_stage_xess_runtime target)
    if(NOT TARGET rexglue_xess_sdk)
        return()
    endif()
    get_target_property(runtime_file rexglue_xess_sdk REXGLUE_XESS_RUNTIME_FILE)
    get_target_property(license_file rexglue_xess_sdk REXGLUE_XESS_LICENSE_FILE)
    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${runtime_file}"
            "$<TARGET_FILE_DIR:${target}>"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${license_file}"
            "$<TARGET_FILE_DIR:${target}>/INTEL-XESS-LICENSE.txt"
        VERBATIM)
endfunction()

if(NOT REXGLUE_ENABLE_XESS)
    return()
endif()
if(NOT REXGLUE_USE_VULKAN)
    message(FATAL_ERROR "REXGLUE_ENABLE_XESS requires REXGLUE_USE_VULKAN")
endif()
if(NOT WIN32 OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|x64)$")
    message(FATAL_ERROR "The Intel XeSS Vulkan runtime is distributed for Windows x64 only")
endif()
if(NOT REXGLUE_XESS_SOURCE_DIR)
    message(FATAL_ERROR "Set REXGLUE_XESS_SOURCE_DIR to an unmodified Intel XeSS SDK directory")
endif()

foreach(relative IN ITEMS "inc/xess/xess.h" "inc/xess/xess_vk.h" "bin/libxess.dll")
    if(NOT EXISTS "${REXGLUE_XESS_SOURCE_DIR}/${relative}")
        message(FATAL_ERROR "Missing Intel XeSS SDK file: ${REXGLUE_XESS_SOURCE_DIR}/${relative}")
    endif()
endforeach()
set(_rex_xess_license "")
foreach(candidate IN ITEMS "LICENSE.txt" "LICENSE" "licenses/LICENSE.txt")
    if(NOT _rex_xess_license AND EXISTS "${REXGLUE_XESS_SOURCE_DIR}/${candidate}")
        set(_rex_xess_license "${REXGLUE_XESS_SOURCE_DIR}/${candidate}")
    endif()
endforeach()
if(NOT _rex_xess_license)
    message(FATAL_ERROR "Intel XeSS SDK license file not found in ${REXGLUE_XESS_SOURCE_DIR}")
endif()

# Header-only at link time: entry points are resolved from libxess.dll at
# runtime, so no import library participates in the link.
add_library(rexglue_xess_sdk INTERFACE IMPORTED GLOBAL)
set_target_properties(rexglue_xess_sdk PROPERTIES
    INTERFACE_INCLUDE_DIRECTORIES "${REXGLUE_XESS_SOURCE_DIR}/inc"
    REXGLUE_XESS_RUNTIME_FILE "${REXGLUE_XESS_SOURCE_DIR}/bin/libxess.dll"
    REXGLUE_XESS_LICENSE_FILE "${_rex_xess_license}")
