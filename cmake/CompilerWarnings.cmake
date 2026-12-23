#==============================================================================
# Shared Compiler Warning Interface for USD Vulkan Engine
#==============================================================================
#
# Provides the `usd_vk_compiler_options` INTERFACE library so every engine
# target shares a single, strict, cross-platform warning policy without
# per-subdirectory boilerplate.
#
# Third-party dependencies must expose their headers as SYSTEM so third-party
# code never leaks warnings into engine translation units.
#==============================================================================

option(USD_VK_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

if(NOT TARGET usd_vk_compiler_options)
    add_library(usd_vk_compiler_options INTERFACE)

    set(_USD_VK_IS_GCC_OR_CLANG
        $<OR:$<CXX_COMPILER_ID:GNU>,$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>>
    )
    set(_USD_VK_IS_MSVC $<CXX_COMPILER_ID:MSVC>)

    target_compile_options(usd_vk_compiler_options INTERFACE
        # GCC / Clang / AppleClang common warnings
        $<${_USD_VK_IS_GCC_OR_CLANG}:
            -Wall
            -Wextra
            -Wpedantic
            -Wshadow
            -Wformat=2
            -Wimplicit-fallthrough
        >
        # GCC / Clang / AppleClang C++-specific warnings
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,${_USD_VK_IS_GCC_OR_CLANG}>:
            -Wnon-virtual-dtor
            -Woverloaded-virtual
        >
        # MSVC warnings & conformance
        $<${_USD_VK_IS_MSVC}:
            /W4
        >
        $<$<AND:$<COMPILE_LANGUAGE:CXX>,${_USD_VK_IS_MSVC}>:
            /permissive-
        >
    )

    if(USD_VK_WARNINGS_AS_ERRORS)
        target_compile_options(usd_vk_compiler_options INTERFACE
            $<${_USD_VK_IS_GCC_OR_CLANG}:-Werror>
            $<${_USD_VK_IS_MSVC}:/WX>
        )
    endif()
endif()
