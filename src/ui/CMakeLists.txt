# UI library - Dear ImGui v1.93.1 + ImGuiFileDialog v0.6.8

set(UI_SOURCES
    imgui_context.cpp
    imgui_renderer.cpp
    imgui_ui.cpp
)

set(UI_HEADERS
    imgui_context.hpp
    imgui_renderer.hpp
    imgui_ui.hpp
    ui.hpp
)

add_library(usd_vk_ui ${UI_SOURCES} ${UI_HEADERS})

target_include_directories(usd_vk_ui PUBLIC
    "${CMAKE_SOURCE_DIR}/src"
)

target_link_libraries(usd_vk_ui PUBLIC
    usd_vk_core
    usd_vk_render
    Vulkan::Vulkan
    Vulkan::Loader
    glfw
    imgui
    ImGuiFileDialog
)

target_compile_definitions(usd_vk_ui PUBLIC GLFW_INCLUDE_NONE)
target_compile_options(usd_vk_ui PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-sign-compare
    -Wno-missing-field-initializers
)
