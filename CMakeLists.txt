cmake_minimum_required(VERSION 3.27)
project(usd_vulkan_engine VERSION 0.2.0 LANGUAGES C CXX)

#==============================================================================
# Language Standard & Global Configuration
#==============================================================================
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Project Options
option(USD_VULKAN_ENGINE_BUILD_TESTS "Build unit and integration tests" ON)
option(USD_VULKAN_ENGINE_VALIDATION "Enable Vulkan validation layers" ON)
option(USD_VK_ENABLE_WAYLAND "Enable native Linux Wayland WSI support" OFF)
option(USD_VK_BUILD_SHADERC_FROM_SOURCE "Build shaderc from source via CPM instead of using local VULKAN_SDK" OFF)
option(USD_VK_PREFETCH_DEPS_ONLY "Populate CPM dependency cache and return without configuring targets" OFF)
option(USD_VK_REQUIRE_USD "Require local OpenUSD + MaterialX stack (set OFF for core-only builds when OpenUSD is absent)" ON)

# Global math and validation compile definitions
add_compile_definitions(
    GLM_FORCE_DEPTH_ZERO_TO_ONE
    GLM_FORCE_RADIANS
)
if(USD_VULKAN_ENGINE_VALIDATION)
    add_compile_definitions(USD_VULKAN_ENGINE_VALIDATION=1)
endif()

#==============================================================================
# Platform-Specific Compiler Flags, Definitions & SDK Discovery
#==============================================================================
if(WIN32)
    add_compile_definitions(
        NOMINMAX
        WIN32_LEAN_AND_MEAN
    )
    if(MSVC)
        add_compile_options(
            /utf-8
            $<$<COMPILE_LANGUAGE:CXX>:/permissive->
            $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
        )
    endif()
    if(USD_VK_ENABLE_WAYLAND)
        message(STATUS "USD_VK_ENABLE_WAYLAND=ON ignored on Windows (using Win32 WSI)")
    endif()
elseif(APPLE)
    add_compile_definitions(USD_VK_APPLE_MOLTENVK=1)
    if(USD_VK_ENABLE_WAYLAND)
        message(STATUS "USD_VK_ENABLE_WAYLAND=ON ignored on macOS (using Cocoa / MoltenVK WSI)")
    endif()

    set(_APPLE_VULKAN_SDK_HINTS)
    if(DEFINED ENV{VULKAN_SDK} AND NOT "$ENV{VULKAN_SDK}" STREQUAL "")
        list(APPEND _APPLE_VULKAN_SDK_HINTS "$ENV{VULKAN_SDK}")
    endif()
    list(APPEND _APPLE_VULKAN_SDK_HINTS
        "/opt/homebrew"
        "/usr/local"
    )

    find_library(USD_VK_MOLTENVK_LIBRARY
        NAMES MoltenVK
        HINTS ${_APPLE_VULKAN_SDK_HINTS}
        PATH_SUFFIXES lib
    )
    find_file(USD_VK_MOLTENVK_ICD_FILE
        NAMES MoltenVK_icd.json
        HINTS ${_APPLE_VULKAN_SDK_HINTS}
        PATH_SUFFIXES share/vulkan/icd.d etc/vulkan/icd.d
    )

    if(USD_VK_MOLTENVK_LIBRARY)
        get_filename_component(_MOLTENVK_LIB_DIR "${USD_VK_MOLTENVK_LIBRARY}" DIRECTORY)
        message(STATUS "macOS MoltenVK library: ${USD_VK_MOLTENVK_LIBRARY}")
    else()
        message(STATUS "macOS MoltenVK library not found in VULKAN_SDK/Homebrew (relying on runtime ICD discovery)")
    endif()
    if(USD_VK_MOLTENVK_ICD_FILE)
        message(STATUS "macOS MoltenVK ICD manifest: ${USD_VK_MOLTENVK_ICD_FILE}")
    endif()
else()
    if(USD_VK_ENABLE_WAYLAND)
        add_compile_definitions(USD_VK_ENABLE_WAYLAND=1)
        message(STATUS "Linux WSI: X11/XCB + Wayland enabled (USD_VK_ENABLE_WAYLAND=ON)")
    else()
        message(STATUS "Linux WSI: X11/XCB only (USD_VK_ENABLE_WAYLAND=OFF)")
    endif()
endif()

list(PREPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")
include(CompilerWarnings)

# Mark third-party target include directories as SYSTEM so external headers
# never leak compiler warnings into engine translation units.
function(_usd_vk_mark_system_target _target)
    if(TARGET "${_target}")
        get_target_property(_aliased "${_target}" ALIASED_TARGET)
        if(_aliased)
            set(_target "${_aliased}")
        endif()
        set_target_properties("${_target}" PROPERTIES SYSTEM TRUE)
        get_target_property(_inc_dirs "${_target}" INTERFACE_INCLUDE_DIRECTORIES)
        if(_inc_dirs)
            set_target_properties("${_target}" PROPERTIES
                INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${_inc_dirs}"
            )
        endif()
    endif()
endfunction()

#==============================================================================
# CPM.cmake Configuration (v0.43.2)
#==============================================================================
set(CPM_SOURCE_CACHE "${PROJECT_SOURCE_DIR}/.cpm-cache" CACHE PATH "CPM cache directory")
set(CPM_USE_NAMED_CACHE_DIRECTORIES TRUE)

if(EXISTS "${PROJECT_SOURCE_DIR}/cmake/CPM.cmake")
    include(${PROJECT_SOURCE_DIR}/cmake/CPM.cmake)
    message(STATUS "CPM.cmake loaded from cmake/CPM.cmake")
else()
    message(FATAL_ERROR "cmake/CPM.cmake not found. Run: ./scripts/download_dependencies.sh")
endif()

#==============================================================================
# Core & Testing Dependencies via CPM
#==============================================================================

# Catch2 v3.16.1
if(USD_VULKAN_ENGINE_BUILD_TESTS OR USD_VK_PREFETCH_DEPS_ONLY)
    CPMAddPackage(
        NAME Catch2
        GITHUB_REPOSITORY catchorg/Catch2
        VERSION 3.16.1
        GIT_TAG v3.16.1
        GIT_SHALLOW TRUE
        SYSTEM YES
        OPTIONS
            "BUILD_TESTING OFF"
            "CATCH_INSTALL_DOCS OFF"
            "CATCH_INSTALL_EXTRAS OFF"
    )
    if(Catch2_ADDED)
        _usd_vk_mark_system_target(Catch2::Catch2)
        _usd_vk_mark_system_target(Catch2::Catch2WithMain)
        message(STATUS "Catch2 v3.16.1 via CPM")
    endif()
endif()

# GLM 1.0.3 (header-only math library; tag has no 'v' prefix)
CPMAddPackage(
    NAME glm
    GITHUB_REPOSITORY g-truc/glm
    VERSION 1.0.3
    GIT_TAG 1.0.3
    GIT_SHALLOW TRUE
    SYSTEM YES
    OPTIONS
        "GLM_BUILD_TESTS OFF"
        "GLM_BUILD_INSTALL OFF"
)
if(glm_ADDED)
    _usd_vk_mark_system_target(glm::glm)
    _usd_vk_mark_system_target(glm)
    message(STATUS "GLM 1.0.3 via CPM")
endif()

# spdlog v1.17.0 (bundled {fmt} 12.1.0)
CPMAddPackage(
    NAME spdlog
    GITHUB_REPOSITORY gabime/spdlog
    VERSION 1.17.0
    GIT_TAG v1.17.0
    GIT_SHALLOW TRUE
    SYSTEM YES
    OPTIONS
        "SPDLOG_BUILD_SHARED OFF"
        "SPDLOG_BUILD_TESTS OFF"
        "SPDLOG_INSTALL OFF"
        "SPDLOG_FMT_EXTERNAL OFF"
)
if(spdlog_ADDED)
    _usd_vk_mark_system_target(spdlog::spdlog)
    _usd_vk_mark_system_target(spdlog)
    message(STATUS "spdlog v1.17.0 via CPM")
endif()

#==============================================================================
# Vulkan 1.4.370 Stack (Headers + Hpp + Loader) & VMA v3.5.0 via CPM
#==============================================================================

CPMAddPackage(
    NAME Vulkan-Headers
    GITHUB_REPOSITORY KhronosGroup/Vulkan-Headers
    VERSION 1.4.370
    GIT_TAG v1.4.370
    GIT_SHALLOW TRUE
    SYSTEM YES
    OPTIONS
        "VULKAN_HEADERS_ENABLE_TESTS OFF"
        "VULKAN_HEADERS_ENABLE_INSTALL OFF"
)

CPMAddPackage(
    NAME Vulkan-Hpp
    GITHUB_REPOSITORY KhronosGroup/Vulkan-Hpp
    VERSION 1.4.370
    GIT_TAG v1.4.370
    GIT_SHALLOW TRUE
    GIT_SUBMODULES ""
    DOWNLOAD_ONLY YES
)

if(Vulkan-Headers_ADDED AND Vulkan-Hpp_ADDED)
    add_library(Vulkan_Headers INTERFACE)
    target_include_directories(Vulkan_Headers SYSTEM INTERFACE
        "${Vulkan-Headers_SOURCE_DIR}/include"
        "${Vulkan-Hpp_SOURCE_DIR}"
    )
    _usd_vk_mark_system_target(Vulkan_Headers)
    _usd_vk_mark_system_target(Vulkan::Headers)
    add_library(Vulkan::Vulkan ALIAS Vulkan_Headers)
    if(NOT TARGET Vulkan::Headers)
        add_library(Vulkan::Headers ALIAS Vulkan_Headers)
    endif()
    message(STATUS "Vulkan-Headers + Vulkan-Hpp v1.4.370 via CPM")
else()
    message(FATAL_ERROR "Failed to fetch Vulkan-Headers / Vulkan-Hpp v1.4.370 via CPM")
endif()

#==============================================================================
# Detect Local OpenUSD Stack Availability (Avoid GUI/Shaderc Fetch in Core-Only Builds)
#==============================================================================
set(USD_VERSION "26.11.1" CACHE STRING "OpenUSD version")
set(_USD_STACK_AVAILABLE FALSE)
if(DEFINED ENV{USD_ROOT} AND NOT "$ENV{USD_ROOT}" STREQUAL "" AND EXISTS "$ENV{USD_ROOT}/pxrConfig.cmake")
    set(_USD_STACK_AVAILABLE TRUE)
elseif(EXISTS "${PROJECT_SOURCE_DIR}/third_party/openusd/install/${USD_VERSION}/pxrConfig.cmake")
    set(_USD_STACK_AVAILABLE TRUE)
elseif(EXISTS "${PROJECT_SOURCE_DIR}/OpenUSD/install/${USD_VERSION}/pxrConfig.cmake")
    set(_USD_STACK_AVAILABLE TRUE)
    message(STATUS "Detected legacy OpenUSD/ layout (DEPRECATED: run ./scripts/setup_usd.sh to migrate to third_party/openusd/)")
endif()

set(_USD_VK_BUILD_FULL FALSE)
if(USD_VK_REQUIRE_USD OR _USD_STACK_AVAILABLE OR USD_VK_PREFETCH_DEPS_ONLY)
    set(_USD_VK_BUILD_FULL TRUE)
endif()

if(_USD_VK_BUILD_FULL)

set(_VULKAN_LOADER_OPTIONS
    "BUILD_TESTS OFF"
)
if(WIN32)
    if(MSVC)
        list(APPEND _VULKAN_LOADER_OPTIONS
            "DYNAMIC_LINK_MSVC_RUNTIME_LIBRARY ON"
        )
    endif()
elseif(APPLE)
    list(APPEND _VULKAN_LOADER_OPTIONS
        "BUILD_WSI_XCB_SUPPORT OFF"
        "BUILD_WSI_XLIB_SUPPORT OFF"
        "BUILD_WSI_WAYLAND_SUPPORT OFF"
    )
else()
    if(USD_VK_ENABLE_WAYLAND)
        set(_VULKAN_LOADER_WAYLAND_OPT "ON")
    else()
        set(_VULKAN_LOADER_WAYLAND_OPT "OFF")
    endif()
    list(APPEND _VULKAN_LOADER_OPTIONS
        "BUILD_WSI_XCB_SUPPORT ON"
        "BUILD_WSI_XLIB_SUPPORT ON"
        "BUILD_WSI_WAYLAND_SUPPORT ${_VULKAN_LOADER_WAYLAND_OPT}"
    )
endif()

CPMAddPackage(
    NAME Vulkan-Loader
    GITHUB_REPOSITORY KhronosGroup/Vulkan-Loader
    VERSION 1.4.370
    GIT_TAG v1.4.370
    GIT_SHALLOW TRUE
    SYSTEM YES
    OPTIONS ${_VULKAN_LOADER_OPTIONS}
)
if(Vulkan-Loader_ADDED)
    _usd_vk_mark_system_target(vulkan)
    if(TARGET vulkan AND NOT TARGET Vulkan::Loader)
        add_library(Vulkan::Loader ALIAS vulkan)
    endif()
    message(STATUS "Vulkan-Loader v1.4.370 via CPM")
endif()

# VulkanMemoryAllocator v3.5.0 (header-only; VMA_IMPLEMENTATION lives in src/render/vma_impl.cpp)
CPMAddPackage(
    NAME VulkanMemoryAllocator
    GITHUB_REPOSITORY GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator
    VERSION 3.5.0
    GIT_TAG v3.5.0
    GIT_SHALLOW TRUE
    DOWNLOAD_ONLY YES
)
if(VulkanMemoryAllocator_ADDED)
    add_library(VulkanMemoryAllocator INTERFACE)
    target_include_directories(VulkanMemoryAllocator SYSTEM INTERFACE
        "${VulkanMemoryAllocator_SOURCE_DIR}/include"
    )
    _usd_vk_mark_system_target(VulkanMemoryAllocator)
    target_link_libraries(VulkanMemoryAllocator INTERFACE Vulkan::Vulkan)
    add_library(GPUOpen::VulkanMemoryAllocator ALIAS VulkanMemoryAllocator)
    message(STATUS "VulkanMemoryAllocator v3.5.0 via CPM")
endif()

#==============================================================================
# Windowing & UI Stack (GLFW 3.5.1, Dear ImGui v1.93.1, ImGuiFileDialog v0.6.8)
#==============================================================================

set(_GLFW_OPTIONS
    "GLFW_BUILD_TESTS OFF"
    "GLFW_BUILD_DOCS OFF"
    "GLFW_BUILD_EXAMPLES OFF"
    "GLFW_USE_OSMESA OFF"
    "GLFW_INSTALL OFF"
)
if(WIN32)
    list(APPEND _GLFW_OPTIONS
        "GLFW_BUILD_WIN32 ON"
    )
elseif(APPLE)
    list(APPEND _GLFW_OPTIONS
        "GLFW_BUILD_COCOA ON"
    )
else()
    if(USD_VK_ENABLE_WAYLAND)
        set(_GLFW_WAYLAND_OPT "ON")
    else()
        set(_GLFW_WAYLAND_OPT "OFF")
    endif()
    list(APPEND _GLFW_OPTIONS
        "GLFW_BUILD_X11 ON"
        "GLFW_BUILD_WAYLAND ${_GLFW_WAYLAND_OPT}"
    )
endif()

CPMAddPackage(
    NAME glfw
    GITHUB_REPOSITORY glfw/glfw
    VERSION 3.5.1
    GIT_TAG 3.5.1
    GIT_SHALLOW TRUE
    SYSTEM YES
    OPTIONS ${_GLFW_OPTIONS}
)
if(glfw_ADDED)
    _usd_vk_mark_system_target(glfw)
    message(STATUS "GLFW 3.5.1 via CPM")
endif()

CPMAddPackage(
    NAME imgui
    GITHUB_REPOSITORY ocornut/imgui
    VERSION 1.93.1
    GIT_TAG v1.93.1
    GIT_SHALLOW TRUE
    DOWNLOAD_ONLY YES
)
if(imgui_ADDED)
    if(NOT TARGET imgui)
        add_library(imgui STATIC
            "${imgui_SOURCE_DIR}/imgui.cpp"
            "${imgui_SOURCE_DIR}/imgui_demo.cpp"
            "${imgui_SOURCE_DIR}/imgui_draw.cpp"
            "${imgui_SOURCE_DIR}/imgui_tables.cpp"
            "${imgui_SOURCE_DIR}/imgui_widgets.cpp"
            "${imgui_SOURCE_DIR}/backends/imgui_impl_glfw.cpp"
            "${imgui_SOURCE_DIR}/backends/imgui_impl_vulkan.cpp"
        )
        target_include_directories(imgui SYSTEM PUBLIC
            "${imgui_SOURCE_DIR}"
            "${imgui_SOURCE_DIR}/backends"
        )
        _usd_vk_mark_system_target(imgui)
        target_link_libraries(imgui PUBLIC glfw Vulkan::Vulkan Vulkan::Loader)
        target_compile_definitions(imgui PUBLIC GLFW_INCLUDE_NONE)
        if(USD_VULKAN_ENGINE_BUILD_TESTS)
            target_sources(imgui PRIVATE "${PROJECT_SOURCE_DIR}/src/ui/imgui_test_hooks.cpp")
            target_include_directories(imgui PRIVATE "${PROJECT_SOURCE_DIR}/src")
            target_compile_definitions(imgui PUBLIC IMGUI_ENABLE_TEST_ENGINE)
        endif()
        message(STATUS "Dear ImGui v1.93.1 via CPM")
    endif()
    set(IMGUI_ROOT_DIR "${imgui_SOURCE_DIR}" CACHE PATH "ImGui root directory" FORCE)
endif()

CPMAddPackage(
    NAME ImGuiFileDialog
    GITHUB_REPOSITORY aiekick/ImGuiFileDialog
    VERSION 0.6.8
    GIT_TAG v0.6.8
    GIT_SHALLOW TRUE
    SYSTEM YES
)
if(ImGuiFileDialog_ADDED AND TARGET ImGuiFileDialog)
    target_include_directories(ImGuiFileDialog SYSTEM PUBLIC "${ImGuiFileDialog_SOURCE_DIR}")
    _usd_vk_mark_system_target(ImGuiFileDialog)
    if(imgui_ADDED)
        target_include_directories(ImGuiFileDialog PRIVATE "${imgui_SOURCE_DIR}")
        target_link_libraries(ImGuiFileDialog PUBLIC imgui)
    endif()
    message(STATUS "ImGuiFileDialog v0.6.8 via CPM")
endif()

#==============================================================================
# Image & HDRI Loading Dependencies (stb_image v2.34 & tinyexr v1.0.13)
#==============================================================================

# nothings/stb has no Git tags; pin verified commit 21866938dc82 (stb_image v2.34)
CPMAddPackage(
    NAME stb
    GITHUB_REPOSITORY nothings/stb
    GIT_TAG 21866938dc82
    DOWNLOAD_ONLY YES
)
if(stb_ADDED)
    add_library(stb INTERFACE)
    target_include_directories(stb SYSTEM INTERFACE "${stb_SOURCE_DIR}")
    _usd_vk_mark_system_target(stb)
    add_library(stb::stb ALIAS stb)
    message(STATUS "stb (commit 21866938dc82 / stb_image v2.34) via CPM")
endif()

# syoyo/tinyexr v1.0.13 (compile bundled deps/miniz/miniz.c at -std=gnu17)
CPMAddPackage(
    NAME tinyexr
    GITHUB_REPOSITORY syoyo/tinyexr
    VERSION 1.0.13
    GIT_TAG v1.0.13
    GIT_SHALLOW TRUE
    GIT_SUBMODULES ""
    DOWNLOAD_ONLY YES
)
if(tinyexr_ADDED)
    add_library(tinyexr STATIC
        "${tinyexr_SOURCE_DIR}/deps/miniz/miniz.c"
    )
    if(MSVC)
        set_source_files_properties("${tinyexr_SOURCE_DIR}/deps/miniz/miniz.c" PROPERTIES
            COMPILE_OPTIONS "/W0"
        )
    else()
        set_source_files_properties("${tinyexr_SOURCE_DIR}/deps/miniz/miniz.c" PROPERTIES
            COMPILE_OPTIONS "-std=gnu17;-w"
        )
    endif()
    target_include_directories(tinyexr SYSTEM PUBLIC
        "${tinyexr_SOURCE_DIR}"
        "${tinyexr_SOURCE_DIR}/deps/miniz"
    )
    _usd_vk_mark_system_target(tinyexr)
    add_library(tinyexr::tinyexr ALIAS tinyexr)
    message(STATUS "tinyexr v1.0.13 (miniz.c) via CPM")
endif()

#==============================================================================
# Runtime GLSL -> SPIR-V Compiler (shaderc_shared)
#==============================================================================
# Primary: Local $VULKAN_SDK shaderc_shared (pure C ABI, zero build overhead)
# Fallback: -DUSD_VK_BUILD_SHADERC_FROM_SOURCE=ON via exact lockstep CPM pins

set(_SHADERC_FOUND_LOCAL FALSE)

if(NOT USD_VK_BUILD_SHADERC_FROM_SOURCE)
    set(_VULKAN_SDK_HINTS)
    if(DEFINED ENV{VULKAN_SDK} AND NOT "$ENV{VULKAN_SDK}" STREQUAL "")
        list(APPEND _VULKAN_SDK_HINTS "$ENV{VULKAN_SDK}")
    endif()
    if(WIN32)
        if(DEFINED ENV{ProgramFiles} AND NOT "$ENV{ProgramFiles}" STREQUAL "")
            list(APPEND _VULKAN_SDK_HINTS "$ENV{ProgramFiles}/VulkanSDK")
        endif()
    elseif(APPLE)
        list(APPEND _VULKAN_SDK_HINTS
            "/opt/homebrew"
            "/usr/local"
        )
        if(DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
            list(APPEND _VULKAN_SDK_HINTS "$ENV{HOME}/VulkanSDK")
        endif()
    elseif(UNIX)
        list(APPEND _VULKAN_SDK_HINTS
            "/usr"
            "/usr/local"
            "/opt/vulkan"
        )
    endif()

    set(_SHADERC_LIB_SUFFIXES lib lib64 Lib)
    if(CMAKE_LIBRARY_ARCHITECTURE)
        list(APPEND _SHADERC_LIB_SUFFIXES "lib/${CMAKE_LIBRARY_ARCHITECTURE}")
    endif()

    find_path(SHADERC_INCLUDE_DIR
        NAMES shaderc/shaderc.hpp
        HINTS ${_VULKAN_SDK_HINTS}
        PATH_SUFFIXES include Include
    )
    find_library(SHADERC_SHARED_LIBRARY
        NAMES shaderc_shared
        HINTS ${_VULKAN_SDK_HINTS}
        PATH_SUFFIXES ${_SHADERC_LIB_SUFFIXES}
    )
    if(WIN32)
        find_file(SHADERC_SHARED_DLL
            NAMES shaderc_shared.dll
            HINTS ${_VULKAN_SDK_HINTS}
            PATH_SUFFIXES Bin bin
        )
    endif()

    if(SHADERC_INCLUDE_DIR AND SHADERC_SHARED_LIBRARY)
        if(WIN32)
            if(SHADERC_SHARED_DLL)
                add_library(shaderc_shared SHARED IMPORTED GLOBAL)
                set_target_properties(shaderc_shared PROPERTIES
                    IMPORTED_IMPLIB "${SHADERC_SHARED_LIBRARY}"
                    IMPORTED_LOCATION "${SHADERC_SHARED_DLL}"
                    INTERFACE_INCLUDE_DIRECTORIES "${SHADERC_INCLUDE_DIR}"
                    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${SHADERC_INCLUDE_DIR}"
                )
            else()
                add_library(shaderc_shared UNKNOWN IMPORTED GLOBAL)
                set_target_properties(shaderc_shared PROPERTIES
                    IMPORTED_LOCATION "${SHADERC_SHARED_LIBRARY}"
                    INTERFACE_INCLUDE_DIRECTORIES "${SHADERC_INCLUDE_DIR}"
                    INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${SHADERC_INCLUDE_DIR}"
                )
            endif()
        else()
            add_library(shaderc_shared SHARED IMPORTED GLOBAL)
            set_target_properties(shaderc_shared PROPERTIES
                IMPORTED_LOCATION "${SHADERC_SHARED_LIBRARY}"
                INTERFACE_INCLUDE_DIRECTORIES "${SHADERC_INCLUDE_DIR}"
                INTERFACE_SYSTEM_INCLUDE_DIRECTORIES "${SHADERC_INCLUDE_DIR}"
            )
            get_filename_component(_SHADERC_LIB_DIR "${SHADERC_SHARED_LIBRARY}" DIRECTORY)
        endif()
        set(_SHADERC_FOUND_LOCAL TRUE)
        message(STATUS "shaderc_shared (local Vulkan SDK): ${SHADERC_SHARED_LIBRARY}")
        message(STATUS "  shaderc include: ${SHADERC_INCLUDE_DIR}")
    endif()
endif()

if(USD_VK_BUILD_SHADERC_FROM_SOURCE OR NOT _SHADERC_FOUND_LOCAL)
    message(STATUS "Building shaderc v2026.5 from source via CPM lockstep pins...")
    CPMAddPackage(
        NAME SPIRV-Headers
        GITHUB_REPOSITORY KhronosGroup/SPIRV-Headers
        GIT_TAG vulkan-sdk-1.4.370.0
        GIT_SHALLOW TRUE
        DOWNLOAD_ONLY YES
    )
    CPMAddPackage(
        NAME SPIRV-Tools
        GITHUB_REPOSITORY KhronosGroup/SPIRV-Tools
        GIT_TAG bae21b0eccf2959ae63addd37723403a30eb1070
        DOWNLOAD_ONLY YES
    )
    CPMAddPackage(
        NAME glslang
        GITHUB_REPOSITORY KhronosGroup/glslang
        VERSION 16.7.0
        GIT_TAG 16.7.0
        GIT_SHALLOW TRUE
        DOWNLOAD_ONLY YES
    )
    CPMAddPackage(
        NAME shaderc
        GITHUB_REPOSITORY google/shaderc
        VERSION 2026.5
        GIT_TAG v2026.5
        GIT_SHALLOW TRUE
        SYSTEM YES
        OPTIONS
            "SHADERC_SKIP_TESTS ON"
            "SHADERC_SKIP_EXAMPLES ON"
            "SHADERC_SKIP_COPYRIGHT_CHECK ON"
            "SHADERC_ENABLE_WERROR_COMPILE OFF"
            "SHADERC_SPIRV_HEADERS_DIR ${SPIRV-Headers_SOURCE_DIR}"
            "SHADERC_SPIRV_TOOLS_DIR ${SPIRV-Tools_SOURCE_DIR}"
            "SHADERC_GLSLANG_DIR ${glslang_SOURCE_DIR}"
            "SPIRV_SKIP_TESTS ON"
            "SPIRV_SKIP_EXECUTABLES ON"
            "ENABLE_GLSLANG_BINARIES OFF"
            "ENABLE_CTEST OFF"
            "SKIP_GLSLANG_INSTALL ON"
            "SKIP_SPIRV_TOOLS_INSTALL ON"
    )
endif()

endif() # _USD_VK_BUILD_FULL

if(USD_VK_PREFETCH_DEPS_ONLY)
    message(STATUS "USD_VK_PREFETCH_DEPS_ONLY=ON: CPM dependency cache populated cleanly.")
    return()
endif()

# Threads (always required)
find_package(Threads REQUIRED)

#==============================================================================
# OpenUSD + MaterialX + oneTBB (Local Native Stack)
#==============================================================================
if(USD_VK_REQUIRE_USD OR _USD_STACK_AVAILABLE)
    include(${PROJECT_SOURCE_DIR}/cmake/UsdConfig.cmake)

    #==========================================================================
    # Ordered Build RPATH (CPM Loader -> Local OpenUSD/oneTBB/MaterialX -> SDK)
    #==========================================================================
    # Keep project-built Vulkan-Loader and local OpenUSD/oneTBB/MaterialX ahead
    # of any external SDK directories, and never inject system lib dirs (/usr/lib64)
    # into RPATH where they could shadow local libraries.
    if(NOT WIN32)
        if(TARGET vulkan)
            list(PREPEND CMAKE_BUILD_RPATH "$<TARGET_FILE_DIR:vulkan>")
        endif()

        set(_USD_VK_SYSTEM_LIB_DIRS "/lib" "/lib64" "/usr/lib" "/usr/lib64")
        if(CMAKE_LIBRARY_ARCHITECTURE)
            list(APPEND _USD_VK_SYSTEM_LIB_DIRS
                "/lib/${CMAKE_LIBRARY_ARCHITECTURE}"
                "/usr/lib/${CMAKE_LIBRARY_ARCHITECTURE}"
            )
        endif()

        set(_USD_VK_EXTRA_RPATH_DIRS)
        if(DEFINED _SHADERC_LIB_DIR AND NOT "${_SHADERC_LIB_DIR}" STREQUAL "")
            if(EXISTS "${_SHADERC_LIB_DIR}/VulkanLoader/lib")
                list(APPEND _USD_VK_EXTRA_RPATH_DIRS "${_SHADERC_LIB_DIR}/VulkanLoader/lib")
            endif()
            list(APPEND _USD_VK_EXTRA_RPATH_DIRS "${_SHADERC_LIB_DIR}")
        elseif(DEFINED ENV{VULKAN_SDK} AND NOT "$ENV{VULKAN_SDK}" STREQUAL "")
            if(EXISTS "$ENV{VULKAN_SDK}/lib/VulkanLoader/lib")
                list(APPEND _USD_VK_EXTRA_RPATH_DIRS "$ENV{VULKAN_SDK}/lib/VulkanLoader/lib")
            endif()
            if(EXISTS "$ENV{VULKAN_SDK}/lib")
                list(APPEND _USD_VK_EXTRA_RPATH_DIRS "$ENV{VULKAN_SDK}/lib")
            endif()
        endif()
        if(DEFINED _MOLTENVK_LIB_DIR AND NOT "${_MOLTENVK_LIB_DIR}" STREQUAL "")
            list(APPEND _USD_VK_EXTRA_RPATH_DIRS "${_MOLTENVK_LIB_DIR}")
        endif()

        foreach(_rpath_dir IN LISTS _USD_VK_EXTRA_RPATH_DIRS)
            cmake_path(NORMAL_PATH _rpath_dir)
            string(REGEX REPLACE "/+$" "" _rpath_dir "${_rpath_dir}")
            if(NOT _rpath_dir IN_LIST _USD_VK_SYSTEM_LIB_DIRS)
                list(APPEND CMAKE_BUILD_RPATH "${_rpath_dir}")
            endif()
        endforeach()

        if(CMAKE_BUILD_RPATH)
            list(REMOVE_DUPLICATES CMAKE_BUILD_RPATH)
        endif()
        message(STATUS "Ordered CMAKE_BUILD_RPATH: ${CMAKE_BUILD_RPATH}")
    endif()

    #==========================================================================
    # Project Subdirectories (Full Engine + All Test Suites)
    #==========================================================================
    add_subdirectory(src)

    if(USD_VULKAN_ENGINE_BUILD_TESTS)
        enable_testing()
        add_subdirectory(tests)
    endif()
else()
    message(STATUS "OpenUSD not found and USD_VK_REQUIRE_USD=OFF: configuring core, camera, animation, and core tests only.")
    add_subdirectory(src/core)
    add_subdirectory(src/camera)
    add_subdirectory(src/animation)

    if(USD_VULKAN_ENGINE_BUILD_TESTS)
        enable_testing()
        file(GLOB _CORE_ONLY_TEST_SOURCES CONFIGURE_DEPENDS "${PROJECT_SOURCE_DIR}/tests/core/*.cpp")
        if(_CORE_ONLY_TEST_SOURCES)
            add_executable(usd_vk_core_tests ${_CORE_ONLY_TEST_SOURCES})
            target_link_libraries(usd_vk_core_tests
                PRIVATE
                    usd_vk_core
                    usd_vk_camera
                    usd_vk_animation
                    usd_vk_compiler_options
                    Catch2::Catch2WithMain
                    Vulkan::Vulkan
                    glm::glm
                    spdlog::spdlog
                    Threads::Threads
            )
            target_include_directories(usd_vk_core_tests
                PRIVATE
                    "${PROJECT_SOURCE_DIR}/src"
                    "${PROJECT_SOURCE_DIR}/tests"
            )
            target_compile_definitions(usd_vk_core_tests PRIVATE
                TEST_SHADER_DIR="${PROJECT_BINARY_DIR}/shaders"
                TEST_DATA_DIR="${PROJECT_SOURCE_DIR}/data"
            )
            add_test(NAME usd_vk_core_tests
                COMMAND usd_vk_core_tests --warn NoAssertions --warn UnmatchedTestSpec
                WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
            set_tests_properties(usd_vk_core_tests PROPERTIES
                TIMEOUT 60
                LABELS "core;unit;cpu"
            )
            set_target_properties(usd_vk_core_tests PROPERTIES FOLDER "Tests")
            message(STATUS "Registered core-only test suite: usd_vk_core_tests")
        endif()
    endif()
endif()
