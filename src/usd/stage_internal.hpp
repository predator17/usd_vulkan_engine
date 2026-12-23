#pragma once

#include "usd/stage.hpp"

#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wcpp"
#endif
#include <pxr/usd/usd/stage.h>
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic pop
#endif

namespace usd_vk {

/**
 * @brief Internal OpenUSD bridge accessor isolating `<pxr/usd/usd/stage.h>`
 *        out of the public `usd/stage.hpp` header.
 *
 * Include only inside `src/usd/`, `src/scene/`, or OpenUSD-specific unit tests.
 */
struct USDStageInternal {
    [[nodiscard]] static pxr::UsdStageRefPtr getRawStage(const USDStage& stage);
};

} // namespace usd_vk
