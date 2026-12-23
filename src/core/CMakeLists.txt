# Core library

set(CORE_SOURCES
    assert.cpp
    bounds.cpp
    color.cpp
    logger.cpp
    path_utils.cpp
    timer.cpp
    transform.cpp
)

set(CORE_HEADERS
    assert.hpp
    bounds.hpp
    color.hpp
    logger.hpp
    path_utils.hpp
    timer.hpp
    transform.hpp
)

add_library(usd_vk_core ${CORE_SOURCES} ${CORE_HEADERS})
target_include_directories(usd_vk_core PUBLIC "${PROJECT_SOURCE_DIR}/src")
target_link_libraries(usd_vk_core
    PUBLIC
        spdlog::spdlog
        glm::glm
    PRIVATE
        usd_vk_compiler_options
)
