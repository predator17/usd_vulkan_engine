#==============================================================================
# Material Library - Official ASWF MaterialX v1.39.6 (OpenPBR v1.1.2) + Codecs
#==============================================================================

set(MATERIAL_SOURCES
    image_io_impl.cpp
    material.cpp
    materialx_compiler.cpp
    opacity_classifier.cpp
)

set(MATERIAL_HEADERS
    openpbr_material.hpp
    material.hpp
    materialx_compiler.hpp
    opacity_classifier.hpp
)

add_library(usd_vk_material STATIC ${MATERIAL_SOURCES} ${MATERIAL_HEADERS})

target_include_directories(usd_vk_material PUBLIC "${PROJECT_SOURCE_DIR}/src")

if(DEFINED MATERIALX_INCLUDE_DIRS)
    target_include_directories(usd_vk_material SYSTEM PRIVATE ${MATERIALX_INCLUDE_DIRS})
endif()

if(DEFINED MATERIALX_STDLIB_DIR)
    file(TO_CMAKE_PATH "${MATERIALX_STDLIB_DIR}" _USD_VK_MX_STDLIB_CMAKE)
    target_compile_definitions(usd_vk_material PRIVATE
        MATERIALX_STDLIB_DIR="${_USD_VK_MX_STDLIB_CMAKE}"
    )
endif()

target_link_libraries(usd_vk_material
    PUBLIC
        usd_vk_core
    PRIVATE
        MaterialXCore
        MaterialXFormat
        MaterialXGenShader
        MaterialXGenGlsl
        stb
        tinyexr
        shaderc_shared
        usd_vk_compiler_options
)

# Suppress third-party warnings inside the dedicated stb_image / tinyexr implementation TU
set_source_files_properties(image_io_impl.cpp PROPERTIES
    COMPILE_OPTIONS "$<IF:$<CXX_COMPILER_ID:MSVC>,/W0,-w>"
)
