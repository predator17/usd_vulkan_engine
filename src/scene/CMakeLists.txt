# Scene library

set(SCENE_SOURCES
    scene.cpp
    selection.cpp
)

set(SCENE_HEADERS
    light.hpp
    selection.hpp
    volume.hpp
    scene.hpp
)

add_library(usd_vk_scene ${SCENE_SOURCES} ${SCENE_HEADERS})
target_include_directories(usd_vk_scene PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(usd_vk_scene
    PUBLIC
        usd_vk_core
        usd_vk_animation
        glm::glm
    PRIVATE
        usd_vk_usd
        usd_vk_compiler_options
)
target_compile_options(usd_vk_scene PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wno-deprecated>)
