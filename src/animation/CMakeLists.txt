# Animation library

set(ANIMATION_SOURCES
    player.cpp
)

set(ANIMATION_HEADERS
    player.hpp
)

add_library(usd_vk_animation STATIC ${ANIMATION_SOURCES} ${ANIMATION_HEADERS})
target_include_directories(usd_vk_animation PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(usd_vk_animation
    PUBLIC
        usd_vk_core
    PRIVATE
        usd_vk_compiler_options
)
