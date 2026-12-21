# Core library

set(CORE_SOURCES
    assert.cpp
    bounds.cpp
    color.cpp
    logger.cpp
    timer.cpp
    transform.cpp
)

set(CORE_HEADERS
    assert.hpp
    bounds.hpp
    color.hpp
    logger.hpp
    timer.hpp
    transform.hpp
)

add_library(usd_vk_core ${CORE_SOURCES} ${CORE_HEADERS})
target_include_directories(usd_vk_core PUBLIC "${CMAKE_SOURCE_DIR}/src")
target_link_libraries(usd_vk_core PUBLIC spdlog::spdlog glm::glm)
target_compile_options(usd_vk_core PRIVATE "$<IF:$<CXX_COMPILER_ID:MSVC>,/W4,-Wall;-Wextra>")
