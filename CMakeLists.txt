cmake_minimum_required(VERSION 3.20)
project(open_reflex LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(OPEN_REFLEX_BUILD_TESTS "Build open-reflex unit and invariant tests" ON)
option(OPEN_REFLEX_BUILD_VULKAN "Build Vulkan runtime backend and GPU selftest" ON)
option(OPEN_REFLEX_BUILD_DX12 "Build D3D12 runtime backend, provider DLL, and GPU selftest" ON)
option(OPEN_REFLEX_BUILD_OVERLAY "Build optional zero-injection pure-rotation WGC overlay (Windows)" OFF)
set(OPEN_REFLEX_VULKAN_INCLUDE_DIR "" CACHE PATH "Path to Vulkan headers (contains vulkan/vulkan.h)")
set(OPEN_REFLEX_GLSLC "" CACHE FILEPATH "Path to glslc shader compiler")
set(OPEN_REFLEX_DXC "" CACHE FILEPATH "Path to dxc HLSL shader compiler")
set(OPEN_REFLEX_NGX_SDK_DIR "" CACHE PATH "Optional path to public NGX SDK (for black-box bench_vs_ngx only)")

add_library(open_reflex_core STATIC
    src/math.cpp
    src/frame_warp.cpp
    src/latency_pacer.cpp
)
target_include_directories(open_reflex_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
if(MSVC)
    target_compile_options(open_reflex_core PRIVATE /W4 /permissive-)
else()
    target_compile_options(open_reflex_core PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(OPEN_REFLEX_BUILD_VULKAN AND OPEN_REFLEX_VULKAN_INCLUDE_DIR)
    add_library(open_reflex_vulkan STATIC
        src/vulkan_backend.cpp
    )
    target_include_directories(open_reflex_vulkan PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${OPEN_REFLEX_VULKAN_INCLUDE_DIR}
    )
    target_link_libraries(open_reflex_vulkan PUBLIC open_reflex_core)
    if(MSVC)
        target_compile_options(open_reflex_vulkan PRIVATE /W4 /permissive-)
    else()
        target_compile_options(open_reflex_vulkan PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(WIN32 AND OPEN_REFLEX_BUILD_DX12 AND OPEN_REFLEX_DXC)
    set(DXIL_DIR "${CMAKE_CURRENT_BINARY_DIR}/dxil")
    file(MAKE_DIRECTORY "${DXIL_DIR}")
    set(HLSL_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders/dx12")
    set(DXIL_HEADERS)
    foreach(SH gather scatter resolve scatter32_depth scatter32_coord resolve32)
        set(DXIL_FILE "${DXIL_DIR}/latewarp_${SH}.dxil")
        set(HDR_FILE "${DXIL_DIR}/latewarp_${SH}_dxil.h")
        if(SH STREQUAL "scatter" OR SH STREQUAL "resolve")
            set(HLSL_PROFILE "cs_6_6")
        else()
            set(HLSL_PROFILE "cs_6_0")
        endif()
        add_custom_command(
            OUTPUT "${DXIL_FILE}"
            COMMAND "${OPEN_REFLEX_DXC}" -T "${HLSL_PROFILE}" -E main -O3 -I "${HLSL_SRC_DIR}" "${HLSL_SRC_DIR}/latewarp_${SH}.hlsl" -Fo "${DXIL_FILE}"
            DEPENDS "${HLSL_SRC_DIR}/latewarp_${SH}.hlsl" "${HLSL_SRC_DIR}/latewarp_common.hlsli"
            COMMENT "Compiling latewarp_${SH}.hlsl (${HLSL_PROFILE})..."
        )
        add_custom_command(
            OUTPUT "${HDR_FILE}"
            COMMAND "${CMAKE_COMMAND}"
                -DINPUT_FILE="${DXIL_FILE}"
                -DOUTPUT_FILE="${HDR_FILE}"
                -DSYMBOL_NAME="g_latewarp_${SH}_dxil"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
            DEPENDS "${DXIL_FILE}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
            COMMENT "Embedding latewarp_${SH}.dxil..."
        )
        list(APPEND DXIL_HEADERS "${HDR_FILE}")
    endforeach()
    add_custom_target(open_reflex_dxil DEPENDS ${DXIL_HEADERS})

    add_library(open_reflex_dx12 STATIC
        src/dx12_backend.cpp
    )
    target_include_directories(open_reflex_dx12 PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_link_libraries(open_reflex_dx12 PUBLIC open_reflex_core d3d12 dxgi)
    if(MSVC)
        target_compile_options(open_reflex_dx12 PRIVATE /W4 /permissive-)
    endif()

    add_library(open_latewarp_provider SHARED
        src/latewarp_provider.cpp
    )
    add_dependencies(open_latewarp_provider open_reflex_dxil)
    target_include_directories(open_latewarp_provider PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${DXIL_DIR}
    )
    target_compile_definitions(open_latewarp_provider PRIVATE OPEN_REFLEX_PROVIDER_EXPORTS)
    target_link_libraries(open_latewarp_provider PRIVATE open_reflex_dx12)
    if(MSVC)
        target_compile_options(open_latewarp_provider PRIVATE /W4 /permissive-)
    endif()
endif()

if(OPEN_REFLEX_BUILD_TESTS)
    enable_testing()
    add_executable(test_open_reflex tests/test_open_reflex.cpp)
    target_link_libraries(test_open_reflex PRIVATE open_reflex_core)
    if(MSVC)
        target_compile_options(test_open_reflex PRIVATE /W4 /permissive-)
    else()
        target_compile_options(test_open_reflex PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME test_open_reflex COMMAND test_open_reflex)

    if(OPEN_REFLEX_BUILD_VULKAN AND TARGET open_reflex_vulkan AND OPEN_REFLEX_GLSLC)
        set(SPV_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders")
        file(MAKE_DIRECTORY "${SPV_DIR}")
        set(SHADER_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/shaders/vulkan")
        set(SPV_OUTS)
        foreach(SH latewarp_gather.comp latewarp_scatter.comp latewarp_resolve.comp latewarp_scatter32_depth.comp latewarp_scatter32_coord.comp latewarp_resolve32.comp)
            set(SPV_FILE "${SPV_DIR}/${SH}.spv")
            if(SH STREQUAL "latewarp_scatter.comp" OR SH STREQUAL "latewarp_resolve.comp")
                set(GLSL_ENV "vulkan1.2")
            else()
                set(GLSL_ENV "vulkan1.1")
            endif()
            add_custom_command(
                OUTPUT "${SPV_FILE}"
                COMMAND "${OPEN_REFLEX_GLSLC}" --target-env=${GLSL_ENV} -O -I "${SHADER_SRC_DIR}" "${SHADER_SRC_DIR}/${SH}" -o "${SPV_FILE}"
                DEPENDS "${SHADER_SRC_DIR}/${SH}" "${SHADER_SRC_DIR}/latewarp_common.glsl"
                COMMENT "Compiling ${SH} to SPIR-V (${GLSL_ENV})..."
            )
            list(APPEND SPV_OUTS "${SPV_FILE}")
        endforeach()
        add_custom_target(open_reflex_spirv DEPENDS ${SPV_OUTS})

        add_executable(test_vulkan_warp_selftest tests/test_vulkan_warp_selftest.cpp)
        add_dependencies(test_vulkan_warp_selftest open_reflex_spirv)
        target_link_libraries(test_vulkan_warp_selftest PRIVATE open_reflex_vulkan)
        target_compile_definitions(test_vulkan_warp_selftest PRIVATE
            OPEN_REFLEX_SPV_DIR="${SPV_DIR}"
        )
        if(MSVC)
            target_compile_options(test_vulkan_warp_selftest PRIVATE /W4 /permissive-)
        else()
            target_compile_options(test_vulkan_warp_selftest PRIVATE -Wall -Wextra -Wpedantic)
        endif()
        add_test(NAME test_vulkan_warp_selftest COMMAND test_vulkan_warp_selftest)
        set_tests_properties(test_vulkan_warp_selftest PROPERTIES SKIP_RETURN_CODE 77)
    endif()

    if(WIN32 AND TARGET open_latewarp_provider)
        add_executable(test_dx12_warp_selftest tests/test_dx12_warp_selftest.cpp)
        add_dependencies(test_dx12_warp_selftest open_latewarp_provider open_reflex_dxil)
        target_link_libraries(test_dx12_warp_selftest PRIVATE open_reflex_dx12)
        target_compile_definitions(test_dx12_warp_selftest PRIVATE
            OPEN_REFLEX_DXIL_DIR="${DXIL_DIR}"
        )
        if(MSVC)
            target_compile_options(test_dx12_warp_selftest PRIVATE /W4 /permissive-)
        endif()
        add_test(NAME test_dx12_warp_selftest COMMAND test_dx12_warp_selftest)
        set_tests_properties(test_dx12_warp_selftest PROPERTIES SKIP_RETURN_CODE 77)

        if(OPEN_REFLEX_NGX_SDK_DIR AND EXISTS "${OPEN_REFLEX_NGX_SDK_DIR}/include/nvsdk_ngx.h")
            add_executable(bench_vs_ngx EXCLUDE_FROM_ALL tests/bench_vs_ngx.cpp)
            add_dependencies(bench_vs_ngx open_reflex_dxil)
            target_include_directories(bench_vs_ngx PRIVATE "${OPEN_REFLEX_NGX_SDK_DIR}/include")
            target_link_libraries(bench_vs_ngx PRIVATE open_reflex_dx12 "${OPEN_REFLEX_NGX_SDK_DIR}/lib/Windows_x86_64/nvsdk_ngx_d.lib")
            target_compile_definitions(bench_vs_ngx PRIVATE OPEN_REFLEX_DXIL_DIR="${DXIL_DIR}")
            if(MSVC)
                target_compile_options(bench_vs_ngx PRIVATE /W4 /permissive-)
            endif()
        endif()
    endif()
endif()

if(WIN32 AND OPEN_REFLEX_BUILD_OVERLAY AND OPEN_REFLEX_DXC)
    set(OVERLAY_DXIL_DIR "${CMAKE_CURRENT_BINARY_DIR}/overlay_dxil")
    file(MAKE_DIRECTORY "${OVERLAY_DXIL_DIR}")
    set(ROT_DXIL "${OVERLAY_DXIL_DIR}/rot_warp.dxil")
    set(ROT_HDR "${OVERLAY_DXIL_DIR}/rot_warp_dxil.h")
    set(ROT_VS_DXIL "${OVERLAY_DXIL_DIR}/rot_warp_vs.dxil")
    set(ROT_VS_HDR "${OVERLAY_DXIL_DIR}/rot_warp_vs_dxil.h")
    set(ROT_PS_DXIL "${OVERLAY_DXIL_DIR}/rot_warp_ps.dxil")
    set(ROT_PS_HDR "${OVERLAY_DXIL_DIR}/rot_warp_ps_dxil.h")
    set(PROBE_DXIL "${OVERLAY_DXIL_DIR}/luma_probe.dxil")
    set(PROBE_HDR "${OVERLAY_DXIL_DIR}/luma_probe_dxil.h")
    add_custom_command(
        OUTPUT "${ROT_DXIL}"
        COMMAND "${OPEN_REFLEX_DXC}" -T cs_6_0 -E main -O3 "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp.hlsl" -Fo "${ROT_DXIL}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp.hlsl"
        COMMENT "Compiling rot_warp.hlsl (cs_6_0)..."
    )
    add_custom_command(
        OUTPUT "${ROT_HDR}"
        COMMAND "${CMAKE_COMMAND}"
            -DINPUT_FILE="${ROT_DXIL}"
            -DOUTPUT_FILE="${ROT_HDR}"
            -DSYMBOL_NAME="g_rot_warp_dxil"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
        DEPENDS "${ROT_DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
        COMMENT "Embedding rot_warp.dxil..."
    )
    add_custom_command(
        OUTPUT "${ROT_VS_DXIL}"
        COMMAND "${OPEN_REFLEX_DXC}" -T vs_6_0 -E vsMain -O3 "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp_gfx.hlsl" -Fo "${ROT_VS_DXIL}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp_gfx.hlsl"
        COMMENT "Compiling rot_warp_gfx.hlsl (vs_6_0)..."
    )
    add_custom_command(
        OUTPUT "${ROT_VS_HDR}"
        COMMAND "${CMAKE_COMMAND}"
            -DINPUT_FILE="${ROT_VS_DXIL}"
            -DOUTPUT_FILE="${ROT_VS_HDR}"
            -DSYMBOL_NAME="g_rot_warp_vs_dxil"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
        DEPENDS "${ROT_VS_DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
        COMMENT "Embedding rot_warp_vs.dxil..."
    )
    add_custom_command(
        OUTPUT "${ROT_PS_DXIL}"
        COMMAND "${OPEN_REFLEX_DXC}" -T ps_6_0 -E psMain -O3 "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp_gfx.hlsl" -Fo "${ROT_PS_DXIL}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp_gfx.hlsl"
        COMMENT "Compiling rot_warp_gfx.hlsl (ps_6_0)..."
    )
    add_custom_command(
        OUTPUT "${ROT_PS_HDR}"
        COMMAND "${CMAKE_COMMAND}"
            -DINPUT_FILE="${ROT_PS_DXIL}"
            -DOUTPUT_FILE="${ROT_PS_HDR}"
            -DSYMBOL_NAME="g_rot_warp_ps_dxil"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
        DEPENDS "${ROT_PS_DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
        COMMENT "Embedding rot_warp_ps.dxil..."
    )
    add_custom_command(
        OUTPUT "${PROBE_DXIL}"
        COMMAND "${OPEN_REFLEX_DXC}" -T cs_6_0 -E main -O3 "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/luma_probe.hlsl" -Fo "${PROBE_DXIL}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/luma_probe.hlsl"
        COMMENT "Compiling luma_probe.hlsl (cs_6_0)..."
    )
    add_custom_command(
        OUTPUT "${PROBE_HDR}"
        COMMAND "${CMAKE_COMMAND}"
            -DINPUT_FILE="${PROBE_DXIL}"
            -DOUTPUT_FILE="${PROBE_HDR}"
            -DSYMBOL_NAME="g_luma_probe_dxil"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
        DEPENDS "${PROBE_DXIL}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
        COMMENT "Embedding luma_probe.dxil..."
    )
    add_custom_target(open_framewarp_overlay_dxil DEPENDS "${ROT_HDR}" "${ROT_VS_HDR}" "${ROT_PS_HDR}" "${PROBE_HDR}")
    add_executable(open-framewarp-overlay
        apps/rot_overlay/main.cpp
        apps/rot_overlay/mouse_input.cpp
        apps/rot_overlay/delay_estimator.cpp
        apps/rot_overlay/capture.cpp
        apps/rot_overlay/overlay_dx12.cpp
    )
    add_dependencies(open-framewarp-overlay open_framewarp_overlay_dxil)
    target_include_directories(open-framewarp-overlay PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay
        ${OVERLAY_DXIL_DIR}
    )
    target_compile_definitions(open-framewarp-overlay PRIVATE NOMINMAX)
    target_link_libraries(open-framewarp-overlay PRIVATE d3d12 d3d11 dxgi dwmapi windowsapp)
    if(MSVC)
        target_compile_options(open-framewarp-overlay PRIVATE /W4 /EHsc)
    endif()
endif()

message(STATUS "=== Open Reflex Configuration Summary ===")
message(STATUS "  Core library & CPU tests : ON")
if(TARGET open_reflex_vulkan)
    if(TARGET test_vulkan_warp_selftest)
        message(STATUS "  Vulkan backend           : ON (library + SPIR-V + selftest)")
    else()
        message(STATUS "  Vulkan backend           : PARTIAL (library only; set -DOPEN_REFLEX_GLSLC=... for shaders/tests)")
    endif()
else()
    message(STATUS "  Vulkan backend           : OFF (set -DOPEN_REFLEX_VULKAN_INCLUDE_DIR=... and -DOPEN_REFLEX_GLSLC=...)")
endif()
if(TARGET open_reflex_dx12)
    message(STATUS "  DX12 backend & provider  : ON (library + DXIL + open_latewarp_provider.dll)")
else()
    message(STATUS "  DX12 backend & provider  : OFF (Windows only; set -DOPEN_REFLEX_DXC=...)")
endif()
if(TARGET open-framewarp-overlay)
    message(STATUS "  Pure-rotation overlay    : ON (open-framewarp-overlay.exe)")
else()
    message(STATUS "  Pure-rotation overlay    : OFF (set -DOPEN_REFLEX_BUILD_OVERLAY=ON)")
endif()

option(OPEN_REFLEX_BUILD_RESHADE_ADDON "Build standalone DLSS-free ReShade DX12 addon (open_framewarp.addon64)" OFF)
set(OPEN_REFLEX_RESHADE_INCLUDE_DIR "" CACHE PATH "Path to ReShade add-on include directory (contains reshade.hpp)")
if(WIN32 AND OPEN_REFLEX_BUILD_RESHADE_ADDON AND TARGET open_latewarp_provider)
    set(_ORFX_RESHADE_INC "${OPEN_REFLEX_RESHADE_INCLUDE_DIR}")
    if(NOT _ORFX_RESHADE_INC AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/refs/reflex2-framewarp-reshade/deps/reshade/include/reshade.hpp")
        set(_ORFX_RESHADE_INC "${CMAKE_CURRENT_SOURCE_DIR}/refs/reflex2-framewarp-reshade/deps/reshade/include")
    endif()
    if(_ORFX_RESHADE_INC AND EXISTS "${_ORFX_RESHADE_INC}/reshade.hpp")
        add_library(open_framewarp_addon SHARED
            apps/reshade_addon/addon_main.cpp
            apps/rot_overlay/mouse_input.cpp
        )
        add_dependencies(open_framewarp_addon open_latewarp_provider)
        target_include_directories(open_framewarp_addon PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay
            "${_ORFX_RESHADE_INC}"
        )
        target_compile_definitions(open_framewarp_addon PRIVATE NOMINMAX)
        target_link_libraries(open_framewarp_addon PRIVATE open_reflex_core d3d12 dxgi user32)
        set_target_properties(open_framewarp_addon PROPERTIES
            OUTPUT_NAME "open_framewarp"
            SUFFIX ".addon64"
            PREFIX ""
        )
        if(MSVC)
            target_compile_options(open_framewarp_addon PRIVATE /W4 /EHsc)
        endif()
        message(STATUS "  DLSS-free ReShade addon  : ON (open_framewarp.addon64)")
    else()
        message(STATUS "  DLSS-free ReShade addon  : OFF (reshade.hpp not found; set -DOPEN_REFLEX_RESHADE_INCLUDE_DIR=...)")
    endif()
else()
    message(STATUS "  DLSS-free ReShade addon  : OFF (set -DOPEN_REFLEX_BUILD_RESHADE_ADDON=ON)")
endif()
if(TARGET bench_vs_ngx)
    message(STATUS "  bench_vs_ngx (optional)  : ENABLED (EXCLUDE_FROM_ALL)")
else()
    message(STATUS "  bench_vs_ngx (optional)  : OFF")
endif()
message(STATUS "=========================================")
