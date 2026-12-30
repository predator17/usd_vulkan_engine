#==============================================================================
# USD Library - OpenUSD v26.11.1 Integration
#==============================================================================

set(USD_SOURCES
    stage.cpp
    mesh.cpp
    material_extractor.cpp
    mesh_extractor.cpp
    primvar_policy.cpp
    volume_extractor.cpp
)

set(USD_HEADERS
    stage.hpp
    stage_internal.hpp
    mesh.hpp
    usd_material_data.hpp
    volume_data.hpp
    material_extractor.hpp
    mesh_extractor.hpp
    primvar_policy.hpp
    volume_extractor.hpp
)

add_library(usd_vk_usd ${USD_SOURCES} ${USD_HEADERS})
target_include_directories(usd_vk_usd PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(usd_vk_usd
    PUBLIC
        usd_vk_core
    PRIVATE
        usd_vk_material
        usd_vk_compiler_options
)

set(_REQUIRED_USD_TARGETS
    usd
    usdGeom
    usdVol
    usdShade
    usdLux
    usdSkel
    usdMtlx
    gf
    vt
    sdf
    tf
    plug
    arch
)

set(_ALL_USD_TARGETS_FOUND TRUE)
foreach(_usd_target ${_REQUIRED_USD_TARGETS})
    if(NOT TARGET ${_usd_target})
        set(_ALL_USD_TARGETS_FOUND FALSE)
        message(FATAL_ERROR "Required OpenUSD target '${_usd_target}' not found. "
                            "Rebuild OpenUSD v26.11.1 via ./scripts/setup_usd.sh.")
    endif()
endforeach()

if(_ALL_USD_TARGETS_FOUND)
    target_compile_definitions(usd_vk_usd PUBLIC USD_ENABLED=1)
    if(DEFINED USD_ROOT AND NOT "${USD_ROOT}" STREQUAL "")
        file(TO_CMAKE_PATH "${USD_ROOT}" _USD_VK_USD_ROOT_CMAKE)
        target_compile_definitions(usd_vk_usd PRIVATE USD_VK_USD_ROOT="${_USD_VK_USD_ROOT_CMAKE}")
    endif()
    if(DEFINED USD_PLUGIN_DIR AND NOT "${USD_PLUGIN_DIR}" STREQUAL "")
        file(TO_CMAKE_PATH "${USD_PLUGIN_DIR}" _USD_VK_PLUGIN_DIR_CMAKE)
        target_compile_definitions(usd_vk_usd PRIVATE USD_VK_PLUGIN_DIR="${_USD_VK_PLUGIN_DIR_CMAKE}")
    endif()
    # Silence GCC 15 backward_warning.h from OpenUSD's internal <ext/hash_set>/<ext/hash_map> (PRIVATE only)
    target_compile_options(usd_vk_usd PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wno-deprecated>)
    if(DEFINED PXR_INCLUDE_DIRS)
        target_include_directories(usd_vk_usd SYSTEM PUBLIC ${PXR_INCLUDE_DIRS})
    endif()
    target_link_libraries(usd_vk_usd PUBLIC ${_REQUIRED_USD_TARGETS})
    message(STATUS "usd_vk_usd: USD_ENABLED=1, linked ${_REQUIRED_USD_TARGETS}")
endif()
