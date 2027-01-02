#==============================================================================
# Test CMakeLists.txt for USD Vulkan Engine (Catch2 v3.16.1)
#==============================================================================

set(TEST_SHADER_DIR "${PROJECT_BINARY_DIR}/shaders")
set(TEST_DATA_DIR "${PROJECT_SOURCE_DIR}/data")

if(NOT TARGET Catch2::Catch2WithMain)
    message(FATAL_ERROR "Catch2::Catch2WithMain target not found. Check root CMakeLists.txt CPM configuration.")
endif()

#==============================================================================
# Hermetic CTest Runtime Environment (LD_LIBRARY_PATH Isolation & Local Layers)
#==============================================================================

set(_USD_VK_TEST_LAYER_PATH "")
if(DEFINED USD_VK_LOCAL_LAYER_PATH AND NOT "${USD_VK_LOCAL_LAYER_PATH}" STREQUAL "" AND IS_DIRECTORY "${USD_VK_LOCAL_LAYER_PATH}")
    set(_USD_VK_TEST_LAYER_PATH "${USD_VK_LOCAL_LAYER_PATH}")
elseif(DEFINED USD_VK_LOCAL_VULKAN_SDK AND NOT "${USD_VK_LOCAL_VULKAN_SDK}" STREQUAL "")
    if(EXISTS "${USD_VK_LOCAL_VULKAN_SDK}/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json")
        set(_USD_VK_TEST_LAYER_PATH "${USD_VK_LOCAL_VULKAN_SDK}/share/vulkan/explicit_layer.d")
    elseif(IS_DIRECTORY "${USD_VK_LOCAL_VULKAN_SDK}/share/vulkan/explicit_layer.d")
        file(GLOB _usd_vk_layer_jsons "${USD_VK_LOCAL_VULKAN_SDK}/share/vulkan/explicit_layer.d/*.json")
        if(_usd_vk_layer_jsons)
            set(_USD_VK_TEST_LAYER_PATH "${USD_VK_LOCAL_VULKAN_SDK}/share/vulkan/explicit_layer.d")
        endif()
    elseif(WIN32 AND EXISTS "${USD_VK_LOCAL_VULKAN_SDK}/Bin/VkLayer_khronos_validation.json")
        set(_USD_VK_TEST_LAYER_PATH "${USD_VK_LOCAL_VULKAN_SDK}/Bin")
    endif()
endif()
if("${_USD_VK_TEST_LAYER_PATH}" STREQUAL "")
    file(GLOB _usd_vk_layer_candidates LIST_DIRECTORIES true
        "${PROJECT_SOURCE_DIR}/.toolchain/vulkan/*/x86_64/share/vulkan/explicit_layer.d"
        "${PROJECT_SOURCE_DIR}/.toolchain/vulkan/*/macOS/share/vulkan/explicit_layer.d"
        "${PROJECT_SOURCE_DIR}/.toolchain/vulkan/*/share/vulkan/explicit_layer.d"
    )
    if(WIN32)
        file(GLOB _usd_vk_win_layer_candidates LIST_DIRECTORIES true
            "${PROJECT_SOURCE_DIR}/.toolchain/vulkan/*/Bin"
        )
        list(APPEND _usd_vk_layer_candidates ${_usd_vk_win_layer_candidates})
    endif()
    if(_usd_vk_layer_candidates)
        list(SORT _usd_vk_layer_candidates COMPARE NATURAL ORDER DESCENDING)
        foreach(_cand IN LISTS _usd_vk_layer_candidates)
            if(EXISTS "${_cand}/VkLayer_khronos_validation.json")
                set(_USD_VK_TEST_LAYER_PATH "${_cand}")
                break()
            endif()
        endforeach()
    endif()
endif()

if(WIN32 AND TARGET usd_vulkan_engine)
    usd_vk_create_windows_runtime_stage_target(
        usd_vk_stage_test_runtime
        usd_vulkan_engine
        "${CMAKE_CURRENT_BINARY_DIR}"
    )
endif()

function(_usd_vk_configure_test_runtime_env test_name)
    set(_stage_runtime TRUE)
    if(ARGC GREATER 1 AND "${ARGV1}" STREQUAL "NO_WINDOWS_RUNTIME")
        set(_stage_runtime FALSE)
    endif()
    if(WIN32 AND _stage_runtime)
        if(TARGET usd_vk_stage_test_runtime)
            add_dependencies(${test_name} usd_vk_stage_test_runtime)
        else()
            usd_vk_stage_windows_runtime(${test_name})
        endif()
    endif()
    if(UNIX AND NOT APPLE)
        set_property(TEST ${test_name} APPEND PROPERTY
            ENVIRONMENT_MODIFICATION "LD_LIBRARY_PATH=unset:"
        )
    endif()
    if(NOT "${_USD_VK_TEST_LAYER_PATH}" STREQUAL "")
        set_property(TEST ${test_name} APPEND PROPERTY
            ENVIRONMENT_MODIFICATION "VK_ADD_LAYER_PATH=path_list_prepend:${_USD_VK_TEST_LAYER_PATH}"
        )
    endif()
endfunction()

#==============================================================================
# Test Executable Helper Functions
#==============================================================================

function(add_usd_vk_core_test test_name)
    add_executable(${test_name} ${ARGN})
    target_link_libraries(${test_name}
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
    target_include_directories(${test_name}
        PRIVATE
            "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/tests"
    )
    target_compile_definitions(${test_name} PRIVATE
        TEST_SHADER_DIR="${TEST_SHADER_DIR}"
        TEST_SHADER_SOURCE_DIR="${PROJECT_SOURCE_DIR}/src/shaders"
        TEST_DATA_DIR="${TEST_DATA_DIR}"
    )
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 60
        LABELS "core;unit;cpu"
    )
    _usd_vk_configure_test_runtime_env(${test_name} NO_WINDOWS_RUNTIME)
    set_target_properties(${test_name} PROPERTIES FOLDER "Tests")
endfunction()

function(add_usd_vk_usd_test test_name)
    add_executable(${test_name} ${ARGN})
    target_link_libraries(${test_name}
        PRIVATE
            usd_vk_core
            usd_vk_usd
            usd_vk_scene
            usd_vk_compiler_options
            Catch2::Catch2WithMain
            Threads::Threads
    )
    target_include_directories(${test_name}
        PRIVATE
            "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/tests"
    )
    target_compile_definitions(${test_name} PRIVATE
        TEST_SHADER_DIR="${TEST_SHADER_DIR}"
        TEST_SHADER_SOURCE_DIR="${PROJECT_SOURCE_DIR}/src/shaders"
        TEST_DATA_DIR="${TEST_DATA_DIR}"
    )
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 180
        LABELS "usd;unit;cpu"
    )
    _usd_vk_configure_test_runtime_env(${test_name})
    set_target_properties(${test_name} PROPERTIES FOLDER "Tests")
endfunction()

function(add_usd_vk_command_test test_name)
    add_executable(${test_name} ${ARGN})
    target_link_libraries(${test_name}
        PRIVATE
            usd_vk_command
            usd_vk_scene
            usd_vk_core
            usd_vk_camera
            usd_vk_animation
            usd_vk_material
            usd_vk_compiler_options
            Catch2::Catch2WithMain
            Threads::Threads
    )
    target_include_directories(${test_name}
        PRIVATE
            "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/tests"
    )
    target_compile_definitions(${test_name} PRIVATE
        TEST_SHADER_DIR="${TEST_SHADER_DIR}"
        TEST_SHADER_SOURCE_DIR="${PROJECT_SOURCE_DIR}/src/shaders"
        TEST_DATA_DIR="${TEST_DATA_DIR}"
    )
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 180
        LABELS "command;unit;cpu"
    )
    _usd_vk_configure_test_runtime_env(${test_name})
    set_target_properties(${test_name} PROPERTIES FOLDER "Tests")
endfunction()

function(add_usd_vk_material_test test_name)
    add_executable(${test_name} ${ARGN})
    target_link_libraries(${test_name}
        PRIVATE
            usd_vk_core
            usd_vk_render
            usd_vk_material
            usd_vk_usd
            usd_vk_compiler_options
            stb::stb
            tinyexr::tinyexr
            Catch2::Catch2WithMain
            Threads::Threads
            glfw
    )
    target_include_directories(${test_name}
        PRIVATE
            "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/tests"
    )
    target_compile_definitions(${test_name} PRIVATE
        TEST_SHADER_DIR="${TEST_SHADER_DIR}"
        TEST_SHADER_SOURCE_DIR="${PROJECT_SOURCE_DIR}/src/shaders"
        TEST_DATA_DIR="${TEST_DATA_DIR}"
        TEST_REPO_ROOT="${PROJECT_SOURCE_DIR}"
    )
    add_dependencies(${test_name} shaders)
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 240
        LABELS "material;gpu;vulkan"
    )
    _usd_vk_configure_test_runtime_env(${test_name})
    set_target_properties(${test_name} PROPERTIES FOLDER "Tests")
endfunction()

function(add_usd_vk_render_test test_name)
    add_executable(${test_name} ${ARGN})
    target_link_libraries(${test_name}
        PRIVATE
            usd_vk_core
            usd_vk_render
            usd_vk_compiler_options
            stb::stb
            tinyexr::tinyexr
            Catch2::Catch2WithMain
            Vulkan::Vulkan
            Vulkan::Loader
            glm::glm
            spdlog::spdlog
            Threads::Threads
            glfw
    )
    target_include_directories(${test_name}
        PRIVATE
            "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/tests"
    )
    target_compile_definitions(${test_name} PRIVATE
        TEST_SHADER_DIR="${TEST_SHADER_DIR}"
        TEST_SHADER_SOURCE_DIR="${PROJECT_SOURCE_DIR}/src/shaders"
        TEST_DATA_DIR="${TEST_DATA_DIR}"
    )
    add_dependencies(${test_name} shaders)
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 240
        LABELS "render;gpu;vulkan"
    )
    _usd_vk_configure_test_runtime_env(${test_name})
    set_target_properties(${test_name} PROPERTIES FOLDER "Tests")
endfunction()

function(add_usd_vk_lumen_gi_test test_name)
    add_executable(${test_name} ${ARGN})
    target_link_libraries(${test_name}
        PRIVATE
            usd_vk_core
            usd_vk_render
            usd_vk_ui
            usd_vk_scene
            usd_vk_camera
            usd_vk_material
            usd_vk_usd
            usd_vk_compiler_options
            stb::stb
            tinyexr::tinyexr
            Catch2::Catch2WithMain
            Vulkan::Vulkan
            Vulkan::Loader
            glm::glm
            spdlog::spdlog
            Threads::Threads
            glfw
    )
    target_include_directories(${test_name}
        PRIVATE
            "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/tests"
    )
    target_compile_definitions(${test_name} PRIVATE
        TEST_SHADER_DIR="${TEST_SHADER_DIR}"
        TEST_SHADER_SOURCE_DIR="${PROJECT_SOURCE_DIR}/src/shaders"
        TEST_DATA_DIR="${TEST_DATA_DIR}"
        TEST_REPO_ROOT="${PROJECT_SOURCE_DIR}"
    )
    add_dependencies(${test_name} shaders)
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 600
        LABELS "lumen_gi;integration;gpu;vulkan"
    )
    _usd_vk_configure_test_runtime_env(${test_name})
    set_target_properties(${test_name} PROPERTIES FOLDER "Tests")
endfunction()

function(add_usd_vk_gui_test test_name)
    add_executable(${test_name} ${ARGN})
    target_link_libraries(${test_name}
        PRIVATE
            usd_vk_app
            usd_vk_ui
            usd_vk_render
            usd_vk_scene
            usd_vk_camera
            usd_vk_animation
            usd_vk_material
            usd_vk_usd
            usd_vk_core
            usd_vk_compiler_options
            stb::stb
            Catch2::Catch2WithMain
            Vulkan::Vulkan
            Vulkan::Loader
            glm::glm
            spdlog::spdlog
            Threads::Threads
            glfw
            imgui
            ImGuiFileDialog
    )
    target_include_directories(${test_name}
        PRIVATE
            "${PROJECT_SOURCE_DIR}/src"
            "${PROJECT_SOURCE_DIR}/tests"
    )
    target_compile_definitions(${test_name} PRIVATE
        TEST_SHADER_DIR="${TEST_SHADER_DIR}"
        TEST_SHADER_SOURCE_DIR="${PROJECT_SOURCE_DIR}/src/shaders"
        TEST_DATA_DIR="${TEST_DATA_DIR}"
        TEST_REPO_ROOT="${PROJECT_SOURCE_DIR}"
    )
    add_dependencies(${test_name} shaders)
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 3600
        LABELS "gui;integration;gpu;vulkan"
    )
    _usd_vk_configure_test_runtime_env(${test_name})
    set_target_properties(${test_name} PROPERTIES FOLDER "Tests")
endfunction()

#==============================================================================
# Discover & Register Test Suites
#==============================================================================

file(GLOB CORE_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/core/*.cpp")
file(GLOB USD_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/usd/*.cpp")
file(GLOB COMMAND_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/command/*.cpp")
file(GLOB MATERIAL_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/material/*.cpp")
file(GLOB RENDER_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/render/*.cpp")
file(GLOB GUI_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/gui/*.cpp")

set(LUMEN_GI_TEST_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/render/test_lumen_gi.cpp"
)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/render/test_rt_and_pathtracer.cpp")
    list(APPEND LUMEN_GI_TEST_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/render/test_rt_and_pathtracer.cpp")
endif()
list(REMOVE_ITEM RENDER_TEST_SOURCES ${LUMEN_GI_TEST_SOURCES})

if(CORE_TEST_SOURCES)
    add_usd_vk_core_test(usd_vk_core_tests ${CORE_TEST_SOURCES})
endif()

if(USD_TEST_SOURCES)
    add_usd_vk_usd_test(usd_vk_usd_tests ${USD_TEST_SOURCES})
endif()

if(COMMAND_TEST_SOURCES)
    add_usd_vk_command_test(usd_vk_command_tests ${COMMAND_TEST_SOURCES})
endif()

if(MATERIAL_TEST_SOURCES)
    add_usd_vk_material_test(usd_vk_material_tests
        ${MATERIAL_TEST_SOURCES}
    )
endif()

if(RENDER_TEST_SOURCES)
    add_usd_vk_render_test(usd_vk_render_tests ${RENDER_TEST_SOURCES})
endif()

if(LUMEN_GI_TEST_SOURCES)
    add_usd_vk_lumen_gi_test(usd_vk_lumen_gi_tests ${LUMEN_GI_TEST_SOURCES})
endif()

if(GUI_TEST_SOURCES)
    add_usd_vk_gui_test(usd_vk_gui_tests ${GUI_TEST_SOURCES})
endif()

message(STATUS "Registered test suites:")
message(STATUS "  Core tests:     ${CORE_TEST_SOURCES}")
message(STATUS "  USD tests:      ${USD_TEST_SOURCES}")
message(STATUS "  Command tests:  ${COMMAND_TEST_SOURCES}")
message(STATUS "  Material tests: ${MATERIAL_TEST_SOURCES}")
message(STATUS "  Render tests:   ${RENDER_TEST_SOURCES}")
message(STATUS "  Lumen GI tests: ${LUMEN_GI_TEST_SOURCES}")
message(STATUS "  GUI tests:      ${GUI_TEST_SOURCES}")
