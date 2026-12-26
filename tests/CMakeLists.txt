#==============================================================================
# Test CMakeLists.txt for USD Vulkan Engine (Catch2 v3.16.1)
#==============================================================================

set(TEST_SHADER_DIR "${PROJECT_BINARY_DIR}/shaders")
set(TEST_DATA_DIR "${PROJECT_SOURCE_DIR}/data")

if(NOT TARGET Catch2::Catch2WithMain)
    message(FATAL_ERROR "Catch2::Catch2WithMain target not found. Check root CMakeLists.txt CPM configuration.")
endif()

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
        TEST_DATA_DIR="${TEST_DATA_DIR}"
    )
    target_compile_options(${test_name} PRIVATE
        "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>"
    )
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 60
        LABELS "core;unit;cpu"
    )
    set_target_properties(${test_name} PROPERTIES FOLDER "Tests")
endfunction()

function(add_usd_vk_usd_test test_name)
    add_executable(${test_name} ${ARGN})
    target_link_libraries(${test_name}
        PRIVATE
            usd_vk_core
            usd_vk_usd
            usd_vk_scene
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
        TEST_DATA_DIR="${TEST_DATA_DIR}"
    )
    target_compile_options(${test_name} PRIVATE
        "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>"
    )
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 180
        LABELS "usd;unit;cpu"
    )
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
        TEST_DATA_DIR="${TEST_DATA_DIR}"
    )
    target_compile_options(${test_name} PRIVATE
        "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>"
    )
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 180
        LABELS "command;unit;cpu"
    )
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
    target_compile_options(${test_name} PRIVATE
        "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>"
    )
    add_dependencies(${test_name} shaders)
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 240
        LABELS "material;gpu;vulkan"
    )
    set_target_properties(${test_name} PROPERTIES FOLDER "Tests")
endfunction()

function(add_usd_vk_render_test test_name)
    add_executable(${test_name} ${ARGN})
    target_link_libraries(${test_name}
        PRIVATE
            usd_vk_core
            usd_vk_render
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
        TEST_DATA_DIR="${TEST_DATA_DIR}"
    )
    target_compile_options(${test_name} PRIVATE
        "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>"
    )
    add_dependencies(${test_name} shaders)
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 240
        LABELS "render;gpu;vulkan"
    )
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
    target_compile_options(${test_name} PRIVATE
        "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>"
    )
    add_dependencies(${test_name} shaders)
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 600
        LABELS "lumen_gi;integration;gpu;vulkan"
    )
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
    target_compile_options(${test_name} PRIVATE
        "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>"
    )
    add_dependencies(${test_name} shaders)
    add_test(NAME ${test_name}
        COMMAND ${test_name} --warn NoAssertions --warn UnmatchedTestSpec
        WORKING_DIRECTORY "${PROJECT_BINARY_DIR}")
    set_tests_properties(${test_name} PROPERTIES
        TIMEOUT 1800
        LABELS "gui;integration;gpu;vulkan"
    )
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

set(LUMEN_GI_TEST_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/render/test_lumen_gi.cpp")
list(REMOVE_ITEM RENDER_TEST_SOURCES "${LUMEN_GI_TEST_SOURCE}")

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

if(EXISTS "${LUMEN_GI_TEST_SOURCE}")
    add_usd_vk_lumen_gi_test(usd_vk_lumen_gi_tests "${LUMEN_GI_TEST_SOURCE}")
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
message(STATUS "  Lumen GI tests: ${LUMEN_GI_TEST_SOURCE}")
message(STATUS "  GUI tests:      ${GUI_TEST_SOURCES}")
