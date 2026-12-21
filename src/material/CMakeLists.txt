#==============================================================================
# Material Library - MaterialX v1.39.6 (OpenPBR) + stb_image + tinyexr
#==============================================================================

add_library(usd_vk_material INTERFACE)
target_include_directories(usd_vk_material INTERFACE "${CMAKE_SOURCE_DIR}/src")

if(DEFINED MATERIALX_INCLUDE_DIRS)
    target_include_directories(usd_vk_material SYSTEM INTERFACE ${MATERIALX_INCLUDE_DIRS})
endif()

if(DEFINED MATERIALX_STDLIB_DIR)
    target_compile_definitions(usd_vk_material INTERFACE
        MATERIALX_STDLIB_DIR="${MATERIALX_STDLIB_DIR}"
    )
endif()

target_link_libraries(usd_vk_material
    INTERFACE
        usd_vk_core
        MaterialXCore
        MaterialXFormat
        MaterialXGenShader
        MaterialXGenGlsl
        stb
        tinyexr
)
