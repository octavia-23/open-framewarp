cmake_minimum_required(VERSION 3.20)
project(open_reflex LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(OPEN_REFLEX_BUILD_TESTS "Build open-reflex unit and invariant tests" ON)
option(OPEN_REFLEX_BUILD_LAYER "Build the opt-in vkroots presentation layer" OFF)
set(OPEN_REFLEX_VKROOTS_DIR "" CACHE PATH "Directory containing vkroots.h")
set(OPEN_REFLEX_LAYER_HEADERS "" CACHE PATH "Vulkan 1.4 headers for vkroots (include directory)")
option(OPEN_REFLEX_BUILD_VULKAN "Build Vulkan runtime backend and GPU selftest" ON)
option(OPEN_REFLEX_BUILD_DX12 "Build D3D12 runtime backend, provider DLL, and GPU selftest" ON)
option(OPEN_REFLEX_BUILD_OVERLAY "Build optional zero-injection pure-rotation WGC overlay (Windows)" OFF)
option(OPEN_REFLEX_BUILD_RESHADE_ADDON "Build standalone DLSS-free ReShade DX12 addon (open_framewarp.addon64)" OFF)
set(OPEN_REFLEX_VULKAN_INCLUDE_DIR "" CACHE PATH "Path to Vulkan headers (contains vulkan/vulkan.h)")
set(OPEN_REFLEX_GLSLC "" CACHE FILEPATH "Path to glslc shader compiler")
set(OPEN_REFLEX_DXC "" CACHE FILEPATH "Path to dxc HLSL shader compiler")
set(OPEN_REFLEX_NGX_SDK_DIR "" CACHE PATH "Optional path to public NGX SDK (for black-box bench_vs_ngx only)")

add_library(open_reflex_core STATIC
    src/math.cpp
    src/motion_pose.cpp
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

if(OPEN_REFLEX_BUILD_LAYER)
    if(NOT EXISTS "${OPEN_REFLEX_VKROOTS_DIR}/vkroots.h" OR
       NOT EXISTS "${OPEN_REFLEX_LAYER_HEADERS}/vulkan/vk_layer.h")
        message(FATAL_ERROR "Set OPEN_REFLEX_VKROOTS_DIR and OPEN_REFLEX_LAYER_HEADERS for the Vulkan layer")
    endif()
    add_library(VkLayer_open_reflex SHARED apps/vulkan_layer/layer.cpp src/latency_pacer.cpp)
    target_include_directories(VkLayer_open_reflex PRIVATE include)
    target_include_directories(VkLayer_open_reflex SYSTEM PRIVATE
        "${OPEN_REFLEX_VKROOTS_DIR}" "${OPEN_REFLEX_LAYER_HEADERS}")
    set_target_properties(VkLayer_open_reflex PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
    if(MSVC)
        target_compile_options(VkLayer_open_reflex PRIVATE /bigobj /EHsc /wd4129 /wd4068)
        target_link_options(VkLayer_open_reflex PRIVATE /EXPORT:vkNegotiateLoaderLayerInterfaceVersion)
    endif()
    file(GENERATE OUTPUT "$<TARGET_FILE_DIR:VkLayer_open_reflex>/VkLayer_open_reflex.json"
         INPUT "${CMAKE_CURRENT_SOURCE_DIR}/apps/vulkan_layer/VkLayer_open_reflex.json.in")
    set(_layer_stage "${CMAKE_CURRENT_BINARY_DIR}/layer-release")
    file(MAKE_DIRECTORY "${_layer_stage}")
    add_custom_target(open_reflex_layer_release
        COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:VkLayer_open_reflex>" .
        COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE_DIR:VkLayer_open_reflex>/VkLayer_open_reflex.json" .
        COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_SOURCE_DIR}/apps/vulkan_layer/README.md" .
        COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" .
        COMMAND "${CMAKE_COMMAND}" -E copy "${OPEN_REFLEX_VKROOTS_DIR}/LICENSES/MIT.txt" vkroots-MIT.txt
        COMMAND "${CMAKE_COMMAND}" -E tar cf "${CMAKE_CURRENT_BINARY_DIR}/open-reflex-layer.zip"
                --format=zip "$<TARGET_FILE_NAME:VkLayer_open_reflex>" VkLayer_open_reflex.json README.md LICENSE vkroots-MIT.txt
        WORKING_DIRECTORY "${_layer_stage}"
        DEPENDS VkLayer_open_reflex
        VERBATIM)
    if(UNIX AND NOT ANDROID)
        include(GNUInstallDirs)
        file(READ "${CMAKE_CURRENT_SOURCE_DIR}/apps/vulkan_layer/VkLayer_open_reflex.json.in" _layer_manifest)
        string(REGEX REPLACE "\"library_path\": \"[^\"]+\""
               "\"library_path\": \"${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_LIBDIR}/$<TARGET_FILE_NAME:VkLayer_open_reflex>\""
               _layer_manifest "${_layer_manifest}")
        file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/install/VkLayer_open_reflex.json"
             CONTENT "${_layer_manifest}")
        install(TARGETS VkLayer_open_reflex LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
        install(FILES "${CMAKE_CURRENT_BINARY_DIR}/install/VkLayer_open_reflex.json"
                DESTINATION share/vulkan/implicit_layer.d)
        install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/apps/vulkan_layer/org.freedesktop.Platform.VulkanLayer.openreflex.metainfo.xml"
                DESTINATION share/metainfo)
        install(FILES LICENSE "${OPEN_REFLEX_VKROOTS_DIR}/LICENSES/MIT.txt"
                DESTINATION share/licenses/open-reflex)
    endif()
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

    add_library(open_latewarp_provider_vk SHARED
        src/latewarp_provider_vk.cpp
    )
    target_include_directories(open_latewarp_provider_vk
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
        PRIVATE ${OPEN_REFLEX_VULKAN_INCLUDE_DIR}
    )
    target_compile_definitions(open_latewarp_provider_vk PRIVATE OPEN_REFLEX_PROVIDER_VK_EXPORTS)
    target_link_libraries(open_latewarp_provider_vk PRIVATE open_reflex_vulkan)
    set_target_properties(open_latewarp_provider_vk PROPERTIES
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN YES
    )
    if(ANDROID)
        target_link_options(open_latewarp_provider_vk PRIVATE -Wl,--exclude-libs,ALL)
    endif()
    if(MSVC)
        target_compile_options(open_latewarp_provider_vk PRIVATE /W4 /permissive-)
    else()
        target_compile_options(open_latewarp_provider_vk PRIVATE -Wall -Wextra -Wpedantic)
    endif()

    add_library(open_reflex_winlator_shim STATIC
        apps/android_winlator/winlator_framewarp_shim.cpp
    )
    target_include_directories(open_reflex_winlator_shim PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/apps/android_winlator
        ${OPEN_REFLEX_VULKAN_INCLUDE_DIR}
    )
    target_link_libraries(open_reflex_winlator_shim PUBLIC open_reflex_core)
    if(MSVC)
        target_compile_options(open_reflex_winlator_shim PRIVATE /W4 /permissive-)
    else()
        target_compile_options(open_reflex_winlator_shim PRIVATE -Wall -Wextra -Wpedantic)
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

    add_library(open_reflex_feature15 SHARED
        src/latewarp_feature15.cpp
    )
    target_include_directories(open_reflex_feature15 PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_compile_definitions(open_reflex_feature15 PRIVATE OPEN_REFLEX_FEATURE15_EXPORTS)
    target_link_libraries(open_reflex_feature15 PRIVATE open_latewarp_provider d3d12)
    if(MSVC)
        target_compile_options(open_reflex_feature15 PRIVATE /W4 /permissive-)
    endif()
endif()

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
        if(SH MATCHES "^latewarp_(gather|resolve|resolve32)\\.comp$")
            foreach(OUTPUT_FORMAT rgba8 rgb10_a2 bgra8)
                set(VARIANT_SPV "${SPV_DIR}/${SH}.${OUTPUT_FORMAT}.spv")
                if(OUTPUT_FORMAT STREQUAL "bgra8")
                    set(OUTPUT_DEFINE "-DOPEN_REFLEX_FORMATLESS_OUTPUT=1")
                else()
                    set(OUTPUT_DEFINE "-DOPEN_REFLEX_OUTPUT_FORMAT=${OUTPUT_FORMAT}")
                endif()
                add_custom_command(
                    OUTPUT "${VARIANT_SPV}"
                    COMMAND "${OPEN_REFLEX_GLSLC}" --target-env=${GLSL_ENV} -O -I "${SHADER_SRC_DIR}"
                            "${OUTPUT_DEFINE}" "${SHADER_SRC_DIR}/${SH}" -o "${VARIANT_SPV}"
                    DEPENDS "${SHADER_SRC_DIR}/${SH}" "${SHADER_SRC_DIR}/latewarp_common.glsl"
                    COMMENT "Compiling ${SH} (${OUTPUT_FORMAT}) to SPIR-V..."
                )
                list(APPEND SPV_OUTS "${VARIANT_SPV}")
            endforeach()
        endif()
    endforeach()
    add_custom_target(open_reflex_spirv DEPENDS ${SPV_OUTS})
endif()

if(OPEN_REFLEX_BUILD_TESTS)
    enable_testing()
    if(TARGET VkLayer_open_reflex)
        add_executable(test_layer_timing tests/test_vulkan_timing.cpp)
        target_include_directories(test_layer_timing PRIVATE "${OPEN_REFLEX_LAYER_HEADERS}")
        target_link_libraries(test_layer_timing PRIVATE open_reflex_core)
        add_test(NAME test_layer_timing COMMAND test_layer_timing)
    endif()
    add_executable(test_open_reflex tests/test_open_reflex.cpp)
    target_link_libraries(test_open_reflex PRIVATE open_reflex_core)
    if(MSVC)
        target_compile_options(test_open_reflex PRIVATE /W4 /permissive-)
    else()
        target_compile_options(test_open_reflex PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME test_open_reflex COMMAND test_open_reflex)

    add_executable(test_latency_pacer tests/test_latency_pacer.cpp)
    target_link_libraries(test_latency_pacer PRIVATE open_reflex_core)
    if(MSVC)
        target_compile_options(test_latency_pacer PRIVATE /W4 /permissive-)
    else()
        target_compile_options(test_latency_pacer PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME test_latency_pacer COMMAND test_latency_pacer)

    if(TARGET open_latewarp_provider_vk AND TARGET open_reflex_winlator_shim)
        add_executable(test_android_winlator_shim tests/test_android_winlator_shim.cpp)
        target_link_libraries(test_android_winlator_shim PRIVATE open_reflex_winlator_shim open_latewarp_provider_vk open_reflex_vulkan)
        if(MSVC)
            target_compile_options(test_android_winlator_shim PRIVATE /W4 /permissive-)
        else()
            target_compile_options(test_android_winlator_shim PRIVATE -Wall -Wextra -Wpedantic)
        endif()
        add_test(NAME test_android_winlator_shim COMMAND test_android_winlator_shim)
    endif()

    if(TARGET open_reflex_spirv)
        add_executable(test_vulkan_warp_selftest tests/test_vulkan_warp_selftest.cpp)
        add_executable(test_vulkan_timing tests/test_vulkan_timing.cpp)
        target_link_libraries(test_vulkan_timing PRIVATE open_reflex_vulkan)
        add_test(NAME test_vulkan_timing COMMAND test_vulkan_timing)
        add_dependencies(test_vulkan_warp_selftest open_reflex_spirv)
        target_link_libraries(test_vulkan_warp_selftest PRIVATE open_reflex_vulkan ${CMAKE_DL_LIBS})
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

        if(TARGET open_latewarp_provider_vk)
            add_executable(test_latewarp_provider_vk_gpu tests/test_latewarp_provider_vk_gpu.cpp)
            add_dependencies(test_latewarp_provider_vk_gpu open_reflex_spirv)
            target_include_directories(test_latewarp_provider_vk_gpu PRIVATE "${OPEN_REFLEX_VULKAN_INCLUDE_DIR}")
            target_link_libraries(test_latewarp_provider_vk_gpu PRIVATE open_latewarp_provider_vk open_reflex_core ${CMAKE_DL_LIBS})
            target_compile_definitions(test_latewarp_provider_vk_gpu PRIVATE OPEN_REFLEX_SPV_DIR="${SPV_DIR}")
            if(MSVC)
                target_compile_options(test_latewarp_provider_vk_gpu PRIVATE /W4 /permissive-)
            else()
                target_compile_options(test_latewarp_provider_vk_gpu PRIVATE -Wall -Wextra -Wpedantic)
            endif()
            add_test(NAME test_latewarp_provider_vk_gpu COMMAND test_latewarp_provider_vk_gpu)
            set_tests_properties(test_latewarp_provider_vk_gpu PROPERTIES SKIP_RETURN_CODE 77)

            if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/refs/OptiScaler-upstream/OptiScaler/library/vulkan/vulkan-1.lib")
                add_executable(test_optiscaler_bridge_vk tests/test_optiscaler_bridge_vk.cpp)
                target_include_directories(test_optiscaler_bridge_vk PRIVATE
                    ${CMAKE_CURRENT_SOURCE_DIR}/include
                    ${CMAKE_CURRENT_SOURCE_DIR}/apps/optiscaler_bridge
                    ${OPEN_REFLEX_VULKAN_INCLUDE_DIR}
                )
                target_link_libraries(test_optiscaler_bridge_vk PRIVATE
                    "${CMAKE_CURRENT_SOURCE_DIR}/refs/OptiScaler-upstream/OptiScaler/library/vulkan/vulkan-1.lib"
                )
                add_dependencies(test_optiscaler_bridge_vk open_latewarp_provider_vk open_reflex_spirv)
                if(MSVC)
                    target_compile_options(test_optiscaler_bridge_vk PRIVATE /W4 /permissive-)
                endif()
                add_test(NAME test_optiscaler_bridge_vk
                         COMMAND test_optiscaler_bridge_vk
                                 $<TARGET_FILE:open_latewarp_provider_vk>
                                 "${CMAKE_BINARY_DIR}/shaders")
                set_tests_properties(test_optiscaler_bridge_vk PROPERTIES SKIP_RETURN_CODE 77)
            endif()
        endif()
    endif()

    if(WIN32)
        add_executable(test_reshade_depth_state tests/test_reshade_depth_state.cpp)
        target_include_directories(test_reshade_depth_state PRIVATE apps/reshade_addon)
        if(MSVC)
            target_compile_options(test_reshade_depth_state PRIVATE /W4 /permissive-)
        endif()
        add_test(NAME test_reshade_depth_state COMMAND test_reshade_depth_state)

        add_executable(bench_dx12_pacer tests/bench_dx12_pacer.cpp)
        target_link_libraries(bench_dx12_pacer PRIVATE open_reflex_core d3d12 dxgi d3dcompiler)
        if(MSVC)
            target_compile_options(bench_dx12_pacer PRIVATE /W4 /permissive-)
        endif()
        add_test(NAME bench_dx12_pacer COMMAND bench_dx12_pacer)
        set_tests_properties(bench_dx12_pacer PROPERTIES SKIP_RETURN_CODE 77)

        add_executable(bench_dxgi_step tests/bench_dxgi_step.cpp)
        target_link_libraries(bench_dxgi_step PRIVATE d3d11 dxgi user32 dwmapi)
        if(MSVC)
            target_compile_options(bench_dxgi_step PRIVATE /W4 /permissive-)
        endif()
        add_test(NAME bench_dxgi_step COMMAND bench_dxgi_step)
        set_tests_properties(bench_dxgi_step PROPERTIES SKIP_RETURN_CODE 77)
    endif()

    if(WIN32 AND TARGET open_latewarp_provider)
        add_executable(test_dx12_warp_selftest tests/test_dx12_warp_selftest.cpp)
        add_dependencies(test_dx12_warp_selftest open_latewarp_provider open_reflex_dxil)
        target_link_libraries(test_dx12_warp_selftest PRIVATE open_reflex_dx12)
        target_include_directories(test_dx12_warp_selftest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/apps/optiscaler_bridge")
        target_compile_definitions(test_dx12_warp_selftest PRIVATE
            OPEN_REFLEX_DXIL_DIR="${DXIL_DIR}"
        )
        if(MSVC)
            target_compile_options(test_dx12_warp_selftest PRIVATE /W4 /permissive-)
        endif()
        add_test(NAME test_dx12_warp_selftest COMMAND test_dx12_warp_selftest)
        set_tests_properties(test_dx12_warp_selftest PROPERTIES SKIP_RETURN_CODE 77)

        add_executable(test_feature15_fixture tests/test_feature15_fixture.cpp)
        target_link_libraries(test_feature15_fixture PRIVATE open_reflex_feature15 open_latewarp_provider open_reflex_core d3d12 dxgi)
        if(MSVC)
            target_compile_options(test_feature15_fixture PRIVATE /W4 /permissive-)
        endif()
        add_test(NAME test_feature15_fixture COMMAND test_feature15_fixture)
        set_tests_properties(test_feature15_fixture PROPERTIES SKIP_RETURN_CODE 77)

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

if(WIN32 AND OPEN_REFLEX_DXC AND (OPEN_REFLEX_BUILD_OVERLAY OR OPEN_REFLEX_BUILD_RESHADE_ADDON))
    set(OVERLAY_DXIL_DIR "${CMAKE_CURRENT_BINARY_DIR}/overlay_dxil")
    file(MAKE_DIRECTORY "${OVERLAY_DXIL_DIR}")
    set(ROT_VS_DXIL "${OVERLAY_DXIL_DIR}/rot_warp_vs.dxil")
    set(ROT_VS_HDR "${OVERLAY_DXIL_DIR}/rot_warp_vs_dxil.h")
    set(ROT_PS_DXIL "${OVERLAY_DXIL_DIR}/rot_warp_ps.dxil")
    set(ROT_PS_HDR "${OVERLAY_DXIL_DIR}/rot_warp_ps_dxil.h")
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
        COMMAND "${OPEN_REFLEX_DXC}" -T ps_6_0 -E psMain -O3 -D RESHADE_ROTATION=1 "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp_gfx.hlsl" -Fo "${ROT_PS_DXIL}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp_gfx.hlsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/static_hud.hlsli"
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
    add_custom_target(open_framewarp_rot_gfx_dxil DEPENDS "${ROT_VS_HDR}" "${ROT_PS_HDR}")
endif()

if(WIN32 AND OPEN_REFLEX_BUILD_OVERLAY AND OPEN_REFLEX_DXC)
    set(ROT_DXIL "${OVERLAY_DXIL_DIR}/rot_warp.dxil")
    set(ROT_HDR "${OVERLAY_DXIL_DIR}/rot_warp_dxil.h")
    set(PROBE_DXIL "${OVERLAY_DXIL_DIR}/luma_probe.dxil")
    set(PROBE_HDR "${OVERLAY_DXIL_DIR}/luma_probe_dxil.h")
    add_custom_command(
        OUTPUT "${ROT_DXIL}"
        COMMAND "${OPEN_REFLEX_DXC}" -T cs_6_0 -E main -O3 "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp.hlsl" -Fo "${ROT_DXIL}"
        DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp.hlsl"
                "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/static_hud.hlsli"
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
    # The ReShade consumer has a fixed three-SRV root signature.
    set(overlay_ps "${OVERLAY_DXIL_DIR}/overlay_ps.dxil")
    set(overlay_header "${OVERLAY_DXIL_DIR}/overlay_ps_dxil.h")
    add_custom_command(OUTPUT "${overlay_header}" "${overlay_ps}"
        COMMAND "${OPEN_REFLEX_DXC}" -T ps_6_0 -E psMain -O3
            "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp_gfx.hlsl" -Fo "${overlay_ps}"
        COMMAND "${CMAKE_COMMAND}" "-DINPUT_FILE=${overlay_ps}" "-DOUTPUT_FILE=${overlay_header}"
            -DSYMBOL_NAME=g_overlay_ps_dxil -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
        DEPENDS apps/rot_overlay/rot_warp_gfx.hlsl apps/rot_overlay/static_hud.hlsli cmake/EmbedBinary.cmake
        VERBATIM)
    set(AUX_HEADERS "${overlay_header}")
    foreach(pass continuity mask seed pull push)
        set(aux_bin "${OVERLAY_DXIL_DIR}/${pass}.dxil")
        set(aux_hdr "${OVERLAY_DXIL_DIR}/${pass}_dxil.h")
        add_custom_command(OUTPUT "${aux_hdr}" "${aux_bin}"
            COMMAND "${OPEN_REFLEX_DXC}" -T cs_6_0 -E "${pass}CS" -O3
                "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/reconstruction.hlsl" -Fo "${aux_bin}"
            COMMAND "${CMAKE_COMMAND}" "-DINPUT_FILE=${aux_bin}" "-DOUTPUT_FILE=${aux_hdr}"
                "-DSYMBOL_NAME=g_${pass}_dxil" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
            DEPENDS apps/rot_overlay/reconstruction.hlsl cmake/EmbedBinary.cmake
            VERBATIM)
        list(APPEND AUX_HEADERS "${aux_hdr}")
    endforeach()
    add_custom_target(open_framewarp_overlay_dxil DEPENDS "${ROT_HDR}" "${PROBE_HDR}" ${AUX_HEADERS})
    add_executable(open-framewarp-overlay
        apps/rot_overlay/main.cpp
        apps/rot_overlay/mouse_input.cpp
        apps/rot_overlay/delay_estimator.cpp
        apps/rot_overlay/capture.cpp
        apps/rot_overlay/overlay_dx12.cpp
        apps/rot_overlay/overlay_aux.cpp
    )
    add_dependencies(open-framewarp-overlay open_framewarp_overlay_dxil open_framewarp_rot_gfx_dxil)
    target_include_directories(open-framewarp-overlay PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay
        ${OVERLAY_DXIL_DIR}
    )
    target_compile_definitions(open-framewarp-overlay PRIVATE NOMINMAX)
    target_link_libraries(open-framewarp-overlay PRIVATE open_reflex_core d3d12 d3d11 dxgi dwmapi windowsapp)
    if(OPEN_REFLEX_BUILD_TESTS)
        add_test(NAME test_rotation_overlay COMMAND open-framewarp-overlay --selftest)
    endif()
    if(MSVC)
        target_compile_options(open-framewarp-overlay PRIVATE /W4 /EHsc)
    endif()
endif()

message(STATUS "=== Open Reflex Configuration Summary ===")
message(STATUS "  Core library & CPU tests : ON")
if(TARGET open_reflex_vulkan)
    if(TARGET test_vulkan_warp_selftest)
        message(STATUS "  Vulkan backend           : ON (library + SPIR-V + selftest)")
    elseif(TARGET open_reflex_spirv)
        message(STATUS "  Vulkan backend           : ON (library + SPIR-V)")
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

set(OPEN_REFLEX_RESHADE_INCLUDE_DIR "" CACHE PATH "Path to ReShade add-on include directory (contains reshade.hpp)")
if(WIN32 AND OPEN_REFLEX_BUILD_RESHADE_ADDON AND TARGET open_framewarp_rot_gfx_dxil)
    set(_ORFX_RESHADE_INC "${OPEN_REFLEX_RESHADE_INCLUDE_DIR}")
    if(NOT _ORFX_RESHADE_INC AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/refs/reflex2-framewarp-reshade/deps/reshade/include/reshade.hpp")
        set(_ORFX_RESHADE_INC "${CMAKE_CURRENT_SOURCE_DIR}/refs/reflex2-framewarp-reshade/deps/reshade/include")
    endif()
    if(_ORFX_RESHADE_INC AND EXISTS "${_ORFX_RESHADE_INC}/reshade.hpp")
        set(CONTROL_WARP_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay/rot_warp_gfx.hlsl")
        set(CONTROL_WARP_DXIL "${OVERLAY_DXIL_DIR}/control_warp_ps.dxil")
        set(CONTROL_WARP_HEADER "${OVERLAY_DXIL_DIR}/control_warp_ps_dxil.h")
        add_custom_command(
            OUTPUT "${CONTROL_WARP_HEADER}"
            COMMAND "${OPEN_REFLEX_DXC}" -T ps_6_0 -E psMain -O3 -D CONTROL_LOCK_HUD=1 "${CONTROL_WARP_SHADER}" -Fo "${CONTROL_WARP_DXIL}"
            COMMAND "${CMAKE_COMMAND}"
                "-DINPUT_FILE=${CONTROL_WARP_DXIL}"
                "-DOUTPUT_FILE=${CONTROL_WARP_HEADER}"
                -DSYMBOL_NAME=g_control_warp_ps_dxil
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
            DEPENDS "${CONTROL_WARP_SHADER}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
            VERBATIM
        )
        set(GENERIC_DEPTH_WARP_SHADER "${CMAKE_CURRENT_SOURCE_DIR}/apps/reshade_addon/generic_depth_warp.hlsl")
        set(GENERIC_DEPTH_WARP_DXIL "${OVERLAY_DXIL_DIR}/generic_depth_warp_ps.dxil")
        set(GENERIC_DEPTH_WARP_HEADER "${OVERLAY_DXIL_DIR}/generic_depth_warp_ps_dxil.h")
        add_custom_command(
            OUTPUT "${GENERIC_DEPTH_WARP_DXIL}" "${GENERIC_DEPTH_WARP_HEADER}"
            COMMAND "${OPEN_REFLEX_DXC}" -T ps_6_0 -E psMain -O3 "${GENERIC_DEPTH_WARP_SHADER}" -Fo "${GENERIC_DEPTH_WARP_DXIL}"
            COMMAND "${CMAKE_COMMAND}"
                "-DINPUT_FILE=${GENERIC_DEPTH_WARP_DXIL}"
                "-DOUTPUT_FILE=${GENERIC_DEPTH_WARP_HEADER}"
                -DSYMBOL_NAME=g_generic_depth_warp_ps_dxil
                -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
            DEPENDS "${GENERIC_DEPTH_WARP_SHADER}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedBinary.cmake"
            VERBATIM
        )
        add_custom_target(open_framewarp_generic_depth_dxil DEPENDS "${GENERIC_DEPTH_WARP_DXIL}" "${GENERIC_DEPTH_WARP_HEADER}")
        add_library(open_framewarp_input SHARED apps/reshade_addon/input_observer.cpp)
        target_compile_definitions(open_framewarp_input PRIVATE FRAMEWARP_OBSERVER_BUILD WIN32_LEAN_AND_MEAN)
        target_link_libraries(open_framewarp_input PRIVATE user32)
        if(OPEN_REFLEX_BUILD_TESTS)
            add_executable(test_input_observer tests/test_input_observer.cpp)
            target_include_directories(test_input_observer PRIVATE apps/reshade_addon)
            target_link_libraries(test_input_observer PRIVATE open_framewarp_input user32)
            add_test(NAME test_input_observer COMMAND test_input_observer)

            add_executable(test_reshade_depth_warp_gpu tests/test_reshade_depth_warp_gpu.cpp)
            add_dependencies(test_reshade_depth_warp_gpu open_framewarp_rot_gfx_dxil open_framewarp_generic_depth_dxil)
            target_link_libraries(test_reshade_depth_warp_gpu PRIVATE d3d12 dxgi)
            target_compile_definitions(test_reshade_depth_warp_gpu PRIVATE OPEN_REFLEX_OVERLAY_DXIL_DIR="${OVERLAY_DXIL_DIR}")
            if(MSVC)
                target_compile_options(test_reshade_depth_warp_gpu PRIVATE /W4 /permissive-)
            endif()
            add_test(NAME test_reshade_depth_warp_gpu COMMAND test_reshade_depth_warp_gpu)
            set_tests_properties(test_reshade_depth_warp_gpu PROPERTIES SKIP_RETURN_CODE 77)
        endif()
        add_library(open_framewarp_addon SHARED
            apps/reshade_addon/addon_main.cpp
            apps/rot_overlay/mouse_input.cpp
            "${CONTROL_WARP_HEADER}"
            "${GENERIC_DEPTH_WARP_HEADER}"
        )
        add_dependencies(open_framewarp_addon open_framewarp_rot_gfx_dxil open_framewarp_generic_depth_dxil)
        target_include_directories(open_framewarp_addon PRIVATE
            ${OVERLAY_DXIL_DIR}
            ${CMAKE_CURRENT_SOURCE_DIR}/apps/rot_overlay
            "${_ORFX_RESHADE_INC}"
        )
        target_compile_definitions(open_framewarp_addon PRIVATE NOMINMAX OPEN_REFLEX_HAS_GENERIC_DEPTH_WARP)
        target_link_libraries(open_framewarp_addon PRIVATE d3d12 dxgi user32 open_framewarp_input)
        set_target_properties(open_framewarp_addon PROPERTIES
            OUTPUT_NAME "open_framewarp"
            SUFFIX ".addon64"
            PREFIX ""
        )
        if(MSVC)
            target_compile_options(open_framewarp_addon PRIVATE /W4 /EHsc)
        endif()
        set(_ORFX_RELEASE_DIR "${CMAKE_CURRENT_BINARY_DIR}/release")
        file(MAKE_DIRECTORY "${_ORFX_RELEASE_DIR}")
        add_custom_target(open_framewarp_release
            COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:open_framewarp_input>" open_framewarp_input.dll
            COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_FILE:open_framewarp_addon>" open_framewarp.addon64
            COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_SOURCE_DIR}/apps/reshade_addon/README.md" README.md
            COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE" LICENSE
            COMMAND "${CMAKE_COMMAND}" -E tar cf "${CMAKE_CURRENT_BINARY_DIR}/open-framewarp-reshade-win64.zip"
                --format=zip open_framewarp.addon64 open_framewarp_input.dll README.md LICENSE
            WORKING_DIRECTORY "${_ORFX_RELEASE_DIR}"
            DEPENDS open_framewarp_addon open_framewarp_input
            VERBATIM
        )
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
