cmake_minimum_required(VERSION 3.18)
project(openmw_dlss_fsr_linux LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_program(GLSLANG_VALIDATOR glslangValidator REQUIRED)
find_package(Vulkan REQUIRED)
find_package(Threads REQUIRED)

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(FFX_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/fidelityfx-vk/sdk")
set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(FFX_SHADER_DIR "${CMAKE_CURRENT_BINARY_DIR}/ffx_shaders")
set(DIST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/dist")

file(MAKE_DIRECTORY "${GEN_DIR}" "${FFX_SHADER_DIR}" "${DIST_DIR}/shaders" "${CMAKE_CURRENT_SOURCE_DIR}/build")

# 1. Compile official AMD FidelityFX SDK v1.1.4 Vulkan GLSL shaders
set(FFX_SHADERS_STAMP "${FFX_SHADER_DIR}/.ffx_shaders_v114.ok")
add_custom_command(
    OUTPUT "${FFX_SHADERS_STAMP}"
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_ffx_shaders.py"
            "${FFX_SDK_DIR}" "${FFX_SHADER_DIR}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/compile_ffx_shaders.py"
    COMMENT "Compiling AMD FidelityFX SDK v1.1.4 Vulkan compute shaders"
)
add_custom_target(ffx_vk_shaders DEPENDS "${FFX_SHADERS_STAMP}")

# 2. Compile our Vulkan presentation & post-upscale shaders to SPIR-V headers
macro(compile_spv_header SHADER_SRC VAR_NAME OUT_HDR)
    add_custom_command(
        OUTPUT "${OUT_HDR}"
        COMMAND "${GLSLANG_VALIDATOR}" -V --vn "${VAR_NAME}" "${SHADER_SRC}" -o "${OUT_HDR}"
        DEPENDS "${SHADER_SRC}"
        COMMENT "Compiling ${SHADER_SRC} -> ${OUT_HDR}"
    )
endmacro()

compile_spv_header("${CMAKE_CURRENT_SOURCE_DIR}/shaders/up_post.comp"       kUpPostCompSpv      "${GEN_DIR}/up_post_comp_spv.hpp")
compile_spv_header("${CMAKE_CURRENT_SOURCE_DIR}/shaders/fsr_reactive.comp"  kFsrReactiveCompSpv "${GEN_DIR}/fsr_reactive_comp_spv.hpp")
compile_spv_header("${CMAKE_CURRENT_SOURCE_DIR}/shaders/composite.vert"     kCompositeVertSpv   "${GEN_DIR}/composite_vert_spv.hpp")
compile_spv_header("${CMAKE_CURRENT_SOURCE_DIR}/shaders/composite.frag"     kCompositeFragSpv   "${GEN_DIR}/composite_frag_spv.hpp")
compile_spv_header("${CMAKE_CURRENT_SOURCE_DIR}/shaders/fg_ui_overlay.frag" kFgUiOverlayFragSpv "${GEN_DIR}/fg_ui_overlay_frag_spv.hpp")

set(LOCAL_SPV_HEADERS
    "${GEN_DIR}/up_post_comp_spv.hpp"
    "${GEN_DIR}/fsr_reactive_comp_spv.hpp"
    "${GEN_DIR}/composite_vert_spv.hpp"
    "${GEN_DIR}/composite_frag_spv.hpp"
    "${GEN_DIR}/fg_ui_overlay_frag_spv.hpp"
)
add_custom_target(local_vk_shaders DEPENDS ${LOCAL_SPV_HEADERS})

# 3. Official AMD FidelityFX SDK v1.1.4 static object library (FSR 3.1.4 SR + OpticalFlow + FrameInterpolation)
set(FFX_SOURCES
    "${FFX_SDK_DIR}/src/shared/ffx_assert.cpp"
    "${FFX_SDK_DIR}/src/shared/ffx_message.cpp"
    "${FFX_SDK_DIR}/src/shared/ffx_object_management.cpp"
    "${FFX_SDK_DIR}/src/shared/ffx_breadcrumbs_list.cpp"
    "${FFX_SDK_DIR}/src/backends/shared/ffx_shader_blobs.cpp"
    "${FFX_SDK_DIR}/src/backends/shared/blob_accessors/ffx_fsr3upscaler_shaderblobs.cpp"
    "${FFX_SDK_DIR}/src/backends/shared/blob_accessors/ffx_opticalflow_shaderblobs.cpp"
    "${FFX_SDK_DIR}/src/backends/shared/blob_accessors/ffx_frameinterpolation_shaderblobs.cpp"
    "${FFX_SDK_DIR}/src/backends/vk/ffx_vk.cpp"
    "${FFX_SDK_DIR}/src/components/fsr3upscaler/ffx_fsr3upscaler.cpp"
    "${FFX_SDK_DIR}/src/components/opticalflow/ffx_opticalflow.cpp"
    "${FFX_SDK_DIR}/src/components/frameinterpolation/ffx_frameinterpolation.cpp"
)

add_library(ffx_vk_core OBJECT ${FFX_SOURCES})
add_dependencies(ffx_vk_core ffx_vk_shaders)
target_compile_definitions(ffx_vk_core PRIVATE
    FFX_GCC=1
    FFX_FSR3UPSCALER=1
    FFX_OF=1
    FFX_FI=1
)
target_include_directories(ffx_vk_core PRIVATE
    "${FFX_SDK_DIR}/include"
    "${FFX_SDK_DIR}/src/shared"
    "${FFX_SDK_DIR}/src/backends/shared"
    "${FFX_SDK_DIR}/src/components"
    "${FFX_SHADER_DIR}"
)
target_compile_options(ffx_vk_core PRIVATE
    -O2 -fPIC -fvisibility=hidden -fvisibility-inlines-hidden
    -include "${CMAKE_CURRENT_SOURCE_DIR}/src/ffx_linux_compat.hpp"
    -w
)

# 4. Main LD_PRELOAD shared library (strict -Wall -Wextra -Werror on all our code)
add_library(openmw_dlss_fsr SHARED
    src/linux_log.cpp
    src/ngx_vk_loader.cpp
    src/vk_upscaler.cpp
    src/gl_preload.cpp
    $<TARGET_OBJECTS:ffx_vk_core>
)
add_dependencies(openmw_dlss_fsr local_vk_shaders ffx_vk_shaders)
set_target_properties(openmw_dlss_fsr PROPERTIES
    OUTPUT_NAME "openmw_dlss_fsr"
    PREFIX "lib"
    LIBRARY_OUTPUT_DIRECTORY "${DIST_DIR}"
)
target_include_directories(openmw_dlss_fsr PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}"
    "${REPO_ROOT}/shared"
    "${REPO_ROOT}/src"
)
target_include_directories(openmw_dlss_fsr SYSTEM PRIVATE
    "${FFX_SDK_DIR}/include"
)
target_compile_options(openmw_dlss_fsr PRIVATE
    -O2 -fPIC -Wall -Wextra -Werror
    -fvisibility=hidden -fvisibility-inlines-hidden
)
target_link_libraries(openmw_dlss_fsr PRIVATE
    Vulkan::Vulkan
    Threads::Threads
    ${CMAKE_DL_LIBS}
)
target_link_options(openmw_dlss_fsr PRIVATE
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map"
    "-Wl,--exclude-libs,ALL"
    "-Wl,--no-undefined"
)

# 5. End-to-end integration test binary
add_executable(test_linux_upscaler tests/test_linux_upscaler.cpp)
set_target_properties(test_linux_upscaler PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/build"
)
target_compile_options(test_linux_upscaler PRIVATE -O2 -Wall -Wextra -Werror)
target_link_libraries(test_linux_upscaler PRIVATE EGL GL ${CMAKE_DL_LIBS})
