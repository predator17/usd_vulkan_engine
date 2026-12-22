# Application library and main executable

set(APP_SOURCES
    application.cpp
    cli_options.cpp
)

set(APP_HEADERS
    application.hpp
    cli_options.hpp
)

add_library(usd_vk_app ${APP_SOURCES} ${APP_HEADERS})
target_include_directories(usd_vk_app PUBLIC "${CMAKE_SOURCE_DIR}/src")
target_compile_definitions(usd_vk_app PUBLIC GLFW_INCLUDE_NONE)
target_compile_options(usd_vk_app PRIVATE "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>")
target_link_libraries(usd_vk_app
    PUBLIC
        usd_vk_core
        usd_vk_animation
        usd_vk_render
        usd_vk_scene
        usd_vk_material
        usd_vk_camera
        usd_vk_ui
)

# Main executable
add_executable(usd_vulkan_engine main.cpp)
target_include_directories(usd_vulkan_engine PRIVATE "${CMAKE_SOURCE_DIR}/src")
target_compile_definitions(usd_vulkan_engine PRIVATE GLFW_INCLUDE_NONE)
target_compile_options(usd_vulkan_engine PRIVATE "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>")
target_link_libraries(usd_vulkan_engine
    PRIVATE
        usd_vk_app
        usd_vk_render
        usd_vk_scene
        usd_vk_material
        usd_vk_core
        usd_vk_usd
        usd_vk_ui
        Vulkan::Vulkan
        Vulkan::Loader
        glm::glm
        spdlog::spdlog
        Threads::Threads
        glfw
)

add_dependencies(usd_vulkan_engine shaders)

if(WIN32)
    add_custom_command(TARGET usd_vulkan_engine POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E
            $<IF:$<BOOL:$<TARGET_RUNTIME_DLLS:usd_vulkan_engine>>,copy_if_different,true>
            $<TARGET_RUNTIME_DLLS:usd_vulkan_engine>
            "$<TARGET_FILE_DIR:usd_vulkan_engine>"
        COMMAND_EXPAND_LISTS
        COMMENT "Copying runtime DLLs for usd_vulkan_engine"
    )
endif()
