#==============================================================================
# OpenUSD + MaterialX + oneTBB Configuration for USD Vulkan Engine
#==============================================================================
#
# Expected local layout produced by ./scripts/setup_usd.sh:
#   third_party/openusd/
#   ├── deps/
#   │   ├── onetbb/2023.2.0/
#   │   └── materialx/1.39.6/
#   └── install/
#       └── 26.11.1/
#
# Provides:
#   - OpenUSD targets: usd, usdGeom, usdShade, usdLux, usdSkel, usdMtlx,
#                      gf, vt, sdf, tf, arch, etc.
#   - MaterialX targets: MaterialXCore, MaterialXFormat, MaterialXGenShader,
#                        MaterialXGenGlsl
#   - PXR_INCLUDE_DIRS, MATERIALX_INCLUDE_DIRS, MATERIALX_STDLIB_DIR
#   - USD_FOUND, MATERIALX_FOUND
#
#==============================================================================

set(USD_VERSION "26.11.1" CACHE STRING "OpenUSD version")
set(ONETBB_VERSION "2023.2.0" CACHE STRING "oneTBB version")
set(MATERIALX_VERSION "1.39.6" CACHE STRING "MaterialX version")

#==============================================================================
# Locate OpenUSD, oneTBB, and MaterialX Roots
#==============================================================================
# Precedence: explicit CMake cache var (e.g. from cmake/LocalDeps.cmake) ->
# project-local third_party/openusd/ -> ambient ENV override (only when
# USD_VK_STRICT_LOCAL_DEPS is OFF).

if(DEFINED USD_ROOT AND NOT "${USD_ROOT}" STREQUAL "" AND EXISTS "${USD_ROOT}/pxrConfig.cmake")
    message(STATUS "USD_ROOT from project/cache: ${USD_ROOT}")
elseif(EXISTS "${PROJECT_SOURCE_DIR}/third_party/openusd/install/${USD_VERSION}/pxrConfig.cmake")
    set(USD_ROOT "${PROJECT_SOURCE_DIR}/third_party/openusd/install/${USD_VERSION}")
    message(STATUS "USD_ROOT from project: ${USD_ROOT}")
elseif(NOT USD_VK_STRICT_LOCAL_DEPS AND DEFINED ENV{USD_ROOT} AND NOT "$ENV{USD_ROOT}" STREQUAL "")
    set(USD_ROOT "$ENV{USD_ROOT}")
    message(STATUS "USD_ROOT from environment: ${USD_ROOT}")
elseif(NOT USD_VK_STRICT_LOCAL_DEPS AND EXISTS "${PROJECT_SOURCE_DIR}/OpenUSD/install/${USD_VERSION}/pxrConfig.cmake")
    set(USD_ROOT "${PROJECT_SOURCE_DIR}/OpenUSD/install/${USD_VERSION}")
    message(STATUS "USD_ROOT from legacy OpenUSD/ layout (DEPRECATED: run python3 scripts/bootstrap.py native-stack to migrate to third_party/openusd/): ${USD_ROOT}")
else()
    message(FATAL_ERROR
        "OpenUSD ${USD_VERSION} not found at ${PROJECT_SOURCE_DIR}/third_party/openusd/install/${USD_VERSION}.\n"
        "Run `python3 scripts/bootstrap.py native-stack` to build oneTBB, MaterialX, and OpenUSD ${USD_VERSION}.")
endif()

if(DEFINED ONETBB_ROOT AND NOT "${ONETBB_ROOT}" STREQUAL "" AND EXISTS "${ONETBB_ROOT}")
    # Keep cache/LocalDeps.cmake value
elseif(EXISTS "${PROJECT_SOURCE_DIR}/third_party/openusd/deps/onetbb/${ONETBB_VERSION}")
    set(ONETBB_ROOT "${PROJECT_SOURCE_DIR}/third_party/openusd/deps/onetbb/${ONETBB_VERSION}")
elseif(NOT USD_VK_STRICT_LOCAL_DEPS AND DEFINED ENV{ONETBB_ROOT} AND NOT "$ENV{ONETBB_ROOT}" STREQUAL "")
    set(ONETBB_ROOT "$ENV{ONETBB_ROOT}")
elseif(NOT USD_VK_STRICT_LOCAL_DEPS AND EXISTS "${PROJECT_SOURCE_DIR}/OpenUSD/deps/onetbb/${ONETBB_VERSION}")
    set(ONETBB_ROOT "${PROJECT_SOURCE_DIR}/OpenUSD/deps/onetbb/${ONETBB_VERSION}")
endif()

if(DEFINED MATERIALX_ROOT AND NOT "${MATERIALX_ROOT}" STREQUAL "" AND EXISTS "${MATERIALX_ROOT}")
    # Keep cache/LocalDeps.cmake value
elseif(EXISTS "${PROJECT_SOURCE_DIR}/third_party/openusd/deps/materialx/${MATERIALX_VERSION}")
    set(MATERIALX_ROOT "${PROJECT_SOURCE_DIR}/third_party/openusd/deps/materialx/${MATERIALX_VERSION}")
elseif(NOT USD_VK_STRICT_LOCAL_DEPS AND DEFINED ENV{MATERIALX_ROOT} AND NOT "$ENV{MATERIALX_ROOT}" STREQUAL "")
    set(MATERIALX_ROOT "$ENV{MATERIALX_ROOT}")
elseif(NOT USD_VK_STRICT_LOCAL_DEPS AND EXISTS "${PROJECT_SOURCE_DIR}/OpenUSD/deps/materialx/${MATERIALX_VERSION}")
    set(MATERIALX_ROOT "${PROJECT_SOURCE_DIR}/OpenUSD/deps/materialx/${MATERIALX_VERSION}")
endif()

#==============================================================================
# Prepend oneTBB & MaterialX BEFORE find_package(pxr)
#==============================================================================
# CRITICAL: OpenUSD v26.11.1 pxrConfig.cmake calls find_dependency(TBB ...)
# without saving TBB_DIR. Pre-resolving local oneTBB with NO_DEFAULT_PATH and
# setting TBB_DIR/MaterialX_DIR prevents falling back to system tbb-2020.3.

if(DEFINED ONETBB_ROOT AND EXISTS "${ONETBB_ROOT}")
    list(PREPEND CMAKE_PREFIX_PATH "${ONETBB_ROOT}")
    if(EXISTS "${ONETBB_ROOT}/lib/cmake/TBB")
        set(TBB_DIR "${ONETBB_ROOT}/lib/cmake/TBB" CACHE PATH "oneTBB CMake config dir" FORCE)
    elseif(EXISTS "${ONETBB_ROOT}/lib64/cmake/TBB")
        set(TBB_DIR "${ONETBB_ROOT}/lib64/cmake/TBB" CACHE PATH "oneTBB CMake config dir" FORCE)
    endif()
    set(TBB_ROOT "${ONETBB_ROOT}" CACHE PATH "oneTBB root" FORCE)
    find_package(TBB ${ONETBB_VERSION} CONFIG REQUIRED PATHS "${ONETBB_ROOT}" NO_DEFAULT_PATH)
    if(MSVC AND TARGET TBB::tbb)
        # Prevent oneTBB header auto-link pragma from requesting tbb12_debug.lib when _DEBUG is defined
        target_compile_definitions(TBB::tbb INTERFACE __TBB_NO_IMPLICIT_LINKAGE=1)
    endif()
    message(STATUS "oneTBB root: ${ONETBB_ROOT} (TBB_DIR=${TBB_DIR})")
endif()

if(DEFINED MATERIALX_ROOT AND EXISTS "${MATERIALX_ROOT}")
    list(PREPEND CMAKE_PREFIX_PATH "${MATERIALX_ROOT}")
    if(EXISTS "${MATERIALX_ROOT}/lib/cmake/MaterialX")
        set(MaterialX_DIR "${MATERIALX_ROOT}/lib/cmake/MaterialX" CACHE PATH "MaterialX CMake config dir" FORCE)
    elseif(EXISTS "${MATERIALX_ROOT}/lib64/cmake/MaterialX")
        set(MaterialX_DIR "${MATERIALX_ROOT}/lib64/cmake/MaterialX" CACHE PATH "MaterialX CMake config dir" FORCE)
    endif()
    message(STATUS "MaterialX root: ${MATERIALX_ROOT} (MaterialX_DIR=${MaterialX_DIR})")
endif()

#==============================================================================
# Find OpenUSD (pxr) and MaterialX Packages
#==============================================================================

find_package(pxr CONFIG REQUIRED PATHS "${USD_ROOT}" NO_DEFAULT_PATH)
set(USD_FOUND TRUE)

if(NOT TARGET MaterialXGenGlsl)
    if(DEFINED MATERIALX_ROOT AND EXISTS "${MATERIALX_ROOT}")
        find_package(MaterialX CONFIG REQUIRED PATHS "${MATERIALX_ROOT}" NO_DEFAULT_PATH)
    elseif(USD_VK_STRICT_LOCAL_DEPS)
        message(FATAL_ERROR
            "USD_VK_STRICT_LOCAL_DEPS=ON requires a project-local MaterialX ${MATERIALX_VERSION} installation "
            "(expected at ${PROJECT_SOURCE_DIR}/third_party/openusd/deps/materialx/${MATERIALX_VERSION} or via MATERIALX_ROOT), "
            "refusing unrestricted system find_package(MaterialX). "
            "Run `python3 scripts/bootstrap.py native-stack` or pass -DUSD_VK_STRICT_LOCAL_DEPS=OFF.")
    else()
        find_package(MaterialX CONFIG REQUIRED)
    endif()
endif()
set(MATERIALX_FOUND TRUE)

# Verify required MaterialX targets are exposed
foreach(_mx_target MaterialXCore MaterialXFormat MaterialXGenShader MaterialXGenGlsl)
    if(NOT TARGET ${_mx_target})
        message(FATAL_ERROR "Required MaterialX target '${_mx_target}' not found. "
                            "Ensure MaterialX ${MATERIALX_VERSION} was built with -DMATERIALX_BUILD_GEN_GLSL=ON.")
    endif()
endforeach()

#==============================================================================
# Mark OpenUSD & MaterialX Includes as SYSTEM (Clean GCC 15 C++23 Builds)
#==============================================================================

if(DEFINED MATERIALX_ROOT AND EXISTS "${MATERIALX_ROOT}/include")
    set(MATERIALX_INCLUDE_DIRS "${MATERIALX_ROOT}/include")
else()
    get_target_property(MATERIALX_INCLUDE_DIRS MaterialXCore INTERFACE_INCLUDE_DIRECTORIES)
endif()

if(DEFINED MATERIALX_ROOT AND EXISTS "${MATERIALX_ROOT}/libraries")
    set(MATERIALX_STDLIB_DIR "${MATERIALX_ROOT}/libraries" CACHE PATH "MaterialX standard library dir")
elseif(EXISTS "${USD_ROOT}/lib/usd/usdMtlx/resources/libraries")
    set(MATERIALX_STDLIB_DIR "${USD_ROOT}/lib/usd/usdMtlx/resources/libraries" CACHE PATH "MaterialX standard library dir")
endif()

foreach(_sys_target ${PXR_LIBRARIES} MaterialXCore MaterialXFormat MaterialXGenShader MaterialXGenGlsl TBB::tbb)
    if(TARGET ${_sys_target})
        get_target_property(_inc_dirs ${_sys_target} INTERFACE_INCLUDE_DIRECTORIES)
        if(_inc_dirs)
            set_target_properties(${_sys_target} PROPERTIES
                INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_inc_dirs}"
            )
        endif()
    endif()
endforeach()

#==============================================================================
# Runtime RPATH Configuration (Clean CMake list; NO leading colon)
#==============================================================================

if(NOT WIN32)
    set(USD_LIB_DIR "${USD_ROOT}/lib")
    if(EXISTS "${USD_LIB_DIR}")
        list(APPEND CMAKE_BUILD_RPATH "${USD_LIB_DIR}")
    endif()

    if(DEFINED ONETBB_ROOT)
        foreach(_tbb_lib_sub lib lib64)
            if(EXISTS "${ONETBB_ROOT}/${_tbb_lib_sub}")
                list(APPEND CMAKE_BUILD_RPATH "${ONETBB_ROOT}/${_tbb_lib_sub}")
            endif()
        endforeach()
    endif()

    if(DEFINED MATERIALX_ROOT)
        foreach(_mx_lib_sub lib lib64)
            if(EXISTS "${MATERIALX_ROOT}/${_mx_lib_sub}")
                list(APPEND CMAKE_BUILD_RPATH "${MATERIALX_ROOT}/${_mx_lib_sub}")
            endif()
        endforeach()
    endif()

    if(CMAKE_BUILD_RPATH)
        list(REMOVE_DUPLICATES CMAKE_BUILD_RPATH)
    endif()
    message(STATUS "Native stack CMAKE_BUILD_RPATH: ${CMAKE_BUILD_RPATH}")
endif()

#==============================================================================
# Convenience Alias & Summary
#==============================================================================

if(TARGET usd AND NOT TARGET USD::Usd)
    add_library(USD::Usd ALIAS usd)
endif()

set(USD_PLUGIN_DIR "${USD_ROOT}/lib/usd" CACHE PATH "OpenUSD plugin directory")

#==============================================================================
# Windows Runtime DLL & Colocated OpenUSD Plugin Staging Helper
#==============================================================================
# On Windows, copying TARGET_RUNTIME_DLLS next to an executable relocates
# usd_plug.dll away from ${USD_ROOT}/lib. Colocating ${USD_PLUGIN_DIR} into
# $<TARGET_FILE_DIR>/usd ensures usd_plug.dll discovers every plugInfo.json
# automatically with zero PXR_PLUGINPATH_NAME/PATH setup AND resolves every
# "LibraryPath": "../../usd_*.dll" to the exact already-loaded DLL in the
# executable directory (preventing duplicate DLL loads / plugin deadlocks).
function(usd_vk_stage_windows_runtime target_name)
    if(NOT WIN32)
        return()
    endif()
    add_custom_command(TARGET ${target_name} POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E
            $<IF:$<BOOL:$<TARGET_RUNTIME_DLLS:${target_name}>>,copy_if_different,true>
            $<TARGET_RUNTIME_DLLS:${target_name}>
            "$<TARGET_FILE_DIR:${target_name}>"
        COMMAND_EXPAND_LISTS
        COMMENT "Copying runtime DLLs for ${target_name}"
    )
    if(DEFINED USD_PLUGIN_DIR AND IS_DIRECTORY "${USD_PLUGIN_DIR}")
        add_custom_command(TARGET ${target_name} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_directory_if_different
                "${USD_PLUGIN_DIR}"
                "$<TARGET_FILE_DIR:${target_name}>/usd"
            COMMENT "Staging OpenUSD plugin metadata for ${target_name}"
        )
    endif()
endfunction()

# Shared-directory staging helper for sibling executables emitted into the same
# output directory (e.g. all test executables in ${PROJECT_BINARY_DIR}/tests/).
# Running a single custom target once avoids concurrent POST_BUILD NTFS
# file-sharing collisions during parallel Ninja builds while still ensuring DLLs
# and OpenUSD plugins are staged when building any individual target.
function(usd_vk_create_windows_runtime_stage_target stage_target source_target dest_dir)
    if(NOT WIN32)
        return()
    endif()
    if(TARGET "${stage_target}")
        return()
    endif()
    get_property(_is_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
    if(_is_multi_config)
        set(_effective_dest "${dest_dir}/$<CONFIG>")
    else()
        set(_effective_dest "${dest_dir}")
    endif()
    set(_stage_cmds
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_effective_dest}"
        COMMAND "${CMAKE_COMMAND}" -E
            $<IF:$<BOOL:$<TARGET_RUNTIME_DLLS:${source_target}>>,copy_if_different,true>
            $<TARGET_RUNTIME_DLLS:${source_target}>
            "${_effective_dest}"
    )
    if(DEFINED USD_PLUGIN_DIR AND IS_DIRECTORY "${USD_PLUGIN_DIR}")
        list(APPEND _stage_cmds
            COMMAND "${CMAKE_COMMAND}" -E copy_directory_if_different
                "${USD_PLUGIN_DIR}"
                "${_effective_dest}/usd"
        )
    endif()
    add_custom_target(${stage_target}
        ${_stage_cmds}
        COMMAND_EXPAND_LISTS
        COMMENT "Staging Windows runtime DLLs and OpenUSD plugins into ${_effective_dest}"
    )
    if(TARGET vulkan)
        add_dependencies(${stage_target} vulkan)
    endif()
    if(TARGET shaderc_shared)
        get_target_property(_shaderc_imported shaderc_shared IMPORTED)
        if(NOT _shaderc_imported)
            add_dependencies(${stage_target} shaderc_shared)
        endif()
    endif()
endfunction()

message(STATUS "OpenUSD Configuration Summary:")
message(STATUS "  OpenUSD Version:      ${PXR_VERSION} (${USD_ROOT})")
message(STATUS "  OpenUSD Include:      ${PXR_INCLUDE_DIRS}")
message(STATUS "  OpenUSD Plugins:      ${USD_PLUGIN_DIR}")
message(STATUS "  MaterialX Include:    ${MATERIALX_INCLUDE_DIRS}")
message(STATUS "  MaterialX Stdlib:     ${MATERIALX_STDLIB_DIR}")
