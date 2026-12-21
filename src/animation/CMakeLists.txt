# Animation library

set(ANIMATION_SOURCES
    player.cpp
)

set(ANIMATION_HEADERS
    player.hpp
)

add_library(usd_vk_animation STATIC ${ANIMATION_SOURCES} ${ANIMATION_HEADERS})
target_include_directories(usd_vk_animation PUBLIC "${CMAKE_SOURCE_DIR}/src")
target_compile_options(usd_vk_animation PRIVATE $<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall -Wextra>)
target_link_libraries(usd_vk_animation PUBLIC usd_vk_core)

# Expose AnimationPlayer transitively to Scene consumers and USD test targets
if(TARGET usd_vk_scene)
    target_link_libraries(usd_vk_scene PUBLIC usd_vk_animation)
endif()
