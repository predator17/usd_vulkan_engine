#==============================================================================
# Material Library - Official ASWF MaterialX v1.39.6 (OpenPBR v1.1.2) + Codecs
#==============================================================================

set(MATERIAL_SOURCES
    image_io_impl.cpp
    material.cpp
    materialx_compiler.cpp
)

set(MATERIAL_HEADERS
    openpbr_material.hpp
    material.hpp
    materialx_compiler.hpp
)

add_library(usd_vk_material STATIC ${MATERIAL_SOURCES} ${MATERIAL_HEADERS})

target_include_directories(usd_vk_material PUBLIC "${CMAKE_SOURCE_DIR}/src")

if(DEFINED MATERIALX_INCLUDE_DIRS)
    target_include_directories(usd_vk_material SYSTEM PUBLIC ${MATERIALX_INCLUDE_DIRS})
endif()

if(DEFINED MATERIALX_STDLIB_DIR)
    target_compile_definitions(usd_vk_material PUBLIC
        MATERIALX_STDLIB_DIR="${MATERIALX_STDLIB_DIR}"
    )
endif()

target_link_libraries(usd_vk_material
    PUBLIC
        usd_vk_core
        MaterialXCore
        MaterialXFormat
        MaterialXGenShader
        MaterialXGenGlsl
        stb
        tinyexr
    PRIVATE
        shaderc_shared
)

target_compile_options(usd_vk_material PRIVATE
    "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>"
)

# Suppress third-party warnings inside the dedicated stb_image / tinyexr implementation TU
set_source_files_properties(image_io_impl.cpp PROPERTIES
    COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>"
)
