#==============================================================================
# Render Library - Vulkan 1.3/1.4 + VMA + shaderc
#==============================================================================

set(RENDER_SOURCES
    vma_impl.cpp
    vulkan_context.cpp
    vulkan_swapchain.cpp
    vulkan_buffer.cpp
    vulkan_pipeline.cpp
    vulkan_descriptor.cpp
    shader.cpp
    shader_compiler.cpp
    shader_loader.cpp
    texture_pixel_ops.cpp
    texture_manager.cpp
    material_pipeline_cache.cpp
    gi/accel_structure.cpp
    gi/light_sampling.cpp
    gi/scene_gpu_bridge.cpp
    gi/path_denoiser.cpp
    gi/render_backbone.cpp
    gi/lumen_gi_integrator.cpp
    gi/ray_tracer_integrator.cpp
    gi/path_tracer_integrator.cpp
    gi/lumen_gi_pipeline.cpp
    gi/gpu_profiler.cpp
    gi/gpu_culling.cpp
    gi/gpu_skinning.cpp
    gi/volumetric_pass.cpp
    gi/command_pool_ring.cpp
    gi/temporal_upscaler.cpp
    renderer.cpp
)

set(RENDER_HEADERS
    vulkan_context.hpp
    vulkan_swapchain.hpp
    vulkan_buffer.hpp
    vulkan_pipeline.hpp
    vulkan_descriptor.hpp
    shader.hpp
    shader_compiler.hpp
    shader_loader.hpp
    texture_pixel_ops.hpp
    texture_manager.hpp
    material_pipeline_cache.hpp
    gi/gi_types.hpp
    gi/accel_structure.hpp
    gi/light_sampling.hpp
    gi/radiance_cache.hpp
    gi/scene_resource_bindings.hpp
    gi/scene_gpu_bridge.hpp
    gi/render_integrator.hpp
    gi/path_denoiser.hpp
    gi/render_backbone.hpp
    gi/lumen_gi_integrator.hpp
    gi/ray_tracer_integrator.hpp
    gi/path_tracer_integrator.hpp
    gi/lumen_gi_pipeline.hpp
    gi/gpu_profiler.hpp
    gi/gpu_culling.hpp
    gi/gpu_skinning.hpp
    gi/volumetric_pass.hpp
    gi/command_pool_ring.hpp
    gi/temporal_upscaler.hpp
    renderer.hpp
)

#==============================================================================
# Build-Time GLSL -> SPIR-V Shader Compilation (Always from source)
#==============================================================================

set(SHADER_SOURCE_DIR "${PROJECT_SOURCE_DIR}/src/shaders")
set(SPIRV_OUTPUT_DIR "${PROJECT_BINARY_DIR}/shaders")
file(MAKE_DIRECTORY "${SPIRV_OUTPUT_DIR}")

set(_VULKAN_BIN_HINTS)
set(_VULKAN_BIN_NO_DEFAULT)
if(DEFINED USD_VK_LOCAL_VULKAN_SDK AND EXISTS "${USD_VK_LOCAL_VULKAN_SDK}")
    list(APPEND _VULKAN_BIN_HINTS
        "${USD_VK_LOCAL_VULKAN_SDK}/bin"
        "${USD_VK_LOCAL_VULKAN_SDK}/Bin"
    )
    set(_VULKAN_BIN_NO_DEFAULT NO_DEFAULT_PATH)
elseif(USD_VK_STRICT_LOCAL_DEPS)
    set(_VULKAN_BIN_NO_DEFAULT NO_DEFAULT_PATH)
else()
    if(DEFINED ENV{VULKAN_SDK} AND NOT "$ENV{VULKAN_SDK}" STREQUAL "")
        list(APPEND _VULKAN_BIN_HINTS
            "$ENV{VULKAN_SDK}/bin"
            "$ENV{VULKAN_SDK}/Bin"
        )
    endif()
    if(WIN32)
        if(DEFINED ENV{ProgramFiles} AND NOT "$ENV{ProgramFiles}" STREQUAL "")
            list(APPEND _VULKAN_BIN_HINTS
                "$ENV{ProgramFiles}/VulkanSDK/Bin"
                "$ENV{ProgramFiles}/VulkanSDK/bin"
            )
        endif()
    elseif(APPLE)
        list(APPEND _VULKAN_BIN_HINTS
            "/opt/homebrew/bin"
            "/usr/local/bin"
        )
        if(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
            list(APPEND _VULKAN_BIN_HINTS "$ENV{HOME}/VulkanSDK/bin")
        endif()
    elseif(UNIX)
        list(APPEND _VULKAN_BIN_HINTS
            "/usr/bin"
            "/usr/local/bin"
            "/opt/vulkan/bin"
        )
    endif()
endif()

find_program(GLSLC_EXECUTABLE
    NAMES glslc
    HINTS ${_VULKAN_BIN_HINTS}
    ${_VULKAN_BIN_NO_DEFAULT}
)

find_program(GLSLANG_VALIDATOR_EXECUTABLE
    NAMES glslangValidator glslang
    HINTS ${_VULKAN_BIN_HINTS}
    ${_VULKAN_BIN_NO_DEFAULT}
)

if(GLSLC_EXECUTABLE)
    message(STATUS "Shader compiler (build-time): ${GLSLC_EXECUTABLE}")
elseif(GLSLANG_VALIDATOR_EXECUTABLE)
    message(STATUS "Shader compiler (build-time fallback): ${GLSLANG_VALIDATOR_EXECUTABLE}")
else()
    message(FATAL_ERROR "Neither glslc nor glslangValidator found. Cannot compile GLSL shaders to SPIR-V.")
endif()

file(GLOB_RECURSE GLSL_SHADERS CONFIGURE_DEPENDS
    "${SHADER_SOURCE_DIR}/*.vert"
    "${SHADER_SOURCE_DIR}/*.frag"
    "${SHADER_SOURCE_DIR}/*.comp"
    "${SHADER_SOURCE_DIR}/*.geom"
    "${SHADER_SOURCE_DIR}/*.tesc"
    "${SHADER_SOURCE_DIR}/*.tese"
    "${SHADER_SOURCE_DIR}/*.rgen"
    "${SHADER_SOURCE_DIR}/*.rmiss"
    "${SHADER_SOURCE_DIR}/*.rchit"
    "${SHADER_SOURCE_DIR}/*.rahit"
    "${SHADER_SOURCE_DIR}/*.rint"
)

file(GLOB_RECURSE GLSL_SHADER_HEADERS CONFIGURE_DEPENDS
    "${SHADER_SOURCE_DIR}/*.glsl"
    "${SHADER_SOURCE_DIR}/*.h"
)

set(SPIRV_BINARY_FILES)

foreach(GLSL ${GLSL_SHADERS})
    file(RELATIVE_PATH SHADER_REL_PATH "${SHADER_SOURCE_DIR}" "${GLSL}")
    set(OUTPUT_SPIRV "${SPIRV_OUTPUT_DIR}/${SHADER_REL_PATH}.spv")
    get_filename_component(OUTPUT_SPIRV_DIR "${OUTPUT_SPIRV}" DIRECTORY)

    if(GLSLC_EXECUTABLE)
        set(DEPFILE_PATH "${OUTPUT_SPIRV}.d")
        add_custom_command(
            OUTPUT "${OUTPUT_SPIRV}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${OUTPUT_SPIRV_DIR}"
            COMMAND "${GLSLC_EXECUTABLE}"
                --target-env=vulkan1.3
                -I "${SHADER_SOURCE_DIR}"
                -MD -MF "${DEPFILE_PATH}"
                "${GLSL}"
                -o "${OUTPUT_SPIRV}"
            DEPENDS "${GLSL}"
            DEPFILE "${DEPFILE_PATH}"
            COMMENT "Compiling GLSL -> SPIR-V: ${SHADER_REL_PATH}"
            VERBATIM
        )
    else()
        add_custom_command(
            OUTPUT "${OUTPUT_SPIRV}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${OUTPUT_SPIRV_DIR}"
            COMMAND "${GLSLANG_VALIDATOR_EXECUTABLE}"
                -V --target-env vulkan1.3
                "-I${SHADER_SOURCE_DIR}"
                "${GLSL}"
                -o "${OUTPUT_SPIRV}"
            DEPENDS "${GLSL}" ${GLSL_SHADER_HEADERS}
            COMMENT "Compiling GLSL -> SPIR-V: ${SHADER_REL_PATH}"
            VERBATIM
        )
    endif()

    list(APPEND SPIRV_BINARY_FILES "${OUTPUT_SPIRV}")
endforeach()

add_custom_target(shaders DEPENDS ${SPIRV_BINARY_FILES})

#==============================================================================
# Render Library Target
#==============================================================================

add_library(usd_vk_render ${RENDER_SOURCES} ${RENDER_HEADERS})
add_dependencies(usd_vk_render shaders)

target_include_directories(usd_vk_render PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(usd_vk_render
    PUBLIC
        usd_vk_core
        Vulkan::Vulkan
        Vulkan::Loader
        GPUOpen::VulkanMemoryAllocator
        usd_vk_material
        usd_vk_scene
        glm::glm
    PRIVATE
        usd_vk_camera
        shaderc_shared
        glfw
        stb
        tinyexr
        usd_vk_compiler_options
)
target_compile_definitions(usd_vk_render PUBLIC GLFW_INCLUDE_NONE)

# Suppress third-party macro/unused warnings inside the single VMA implementation TU
if(MSVC)
    set_source_files_properties(vma_impl.cpp PROPERTIES COMPILE_OPTIONS "/W0")
else()
    set_source_files_properties(vma_impl.cpp PROPERTIES COMPILE_OPTIONS "-w")
endif()
