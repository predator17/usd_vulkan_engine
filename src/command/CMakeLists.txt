# Command library (pure C++23 command bus, descriptors & undo/redo history)

set(COMMAND_SOURCES
    command_history.cpp
    command_registry.cpp
)

set(COMMAND_HEADERS
    command_types.hpp
    command.hpp
    command_history.hpp
    command_registry.hpp
)

add_library(usd_vk_command STATIC ${COMMAND_SOURCES} ${COMMAND_HEADERS})
target_include_directories(usd_vk_command PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(usd_vk_command
    PUBLIC
        usd_vk_core
        usd_vk_scene
        usd_vk_animation
        usd_vk_material
        usd_vk_camera
    PRIVATE
        usd_vk_compiler_options
)
