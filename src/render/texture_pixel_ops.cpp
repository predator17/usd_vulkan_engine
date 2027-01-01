#include "render/texture_pixel_ops.hpp"

#include <glm/gtc/packing.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace usd_vk {

namespace {

inline float srgbToLinear(float s) {
    return (s <= 0.04045f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
}

inline float linearToSrgb(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    return (c <= 0.0031308f) ? (12.92f * c) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
}

inline bool isNormalMapGutterPixel(float r, float g, float b) {
    return (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) || (r < 0.05f && g < 0.05f && b < 0.10f);
}

} // namespace

std::vector<uint8_t> downsampleRgba8Box2x2(std::span<const uint8_t> src, uint32_t srcW, uint32_t srcH, uint32_t& outW,
                                           uint32_t& outH) {
    const auto expectedElems = checkedPixelElementCount(srcW, srcH, 4u, sizeof(uint8_t));
    if (!expectedElems || src.size() != *expectedElems) {
        outW = 0u;
        outH = 0u;
        return {};
    }

    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<uint8_t> dst(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u, 0u);

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            const std::array<size_t, 4> idx = {
                (static_cast<size_t>(sy0) * srcW + sx0) * 4u, (static_cast<size_t>(sy0) * srcW + sx1) * 4u,
                (static_cast<size_t>(sy1) * srcW + sx0) * 4u, (static_cast<size_t>(sy1) * srcW + sx1) * 4u};
            const size_t dstIdx = (static_cast<size_t>(y) * outW + x) * 4u;
            for (size_t c = 0; c < 4u; ++c) {
                const uint32_t sum = static_cast<uint32_t>(src[idx[0] + c]) + static_cast<uint32_t>(src[idx[1] + c]) +
                                     static_cast<uint32_t>(src[idx[2] + c]) + static_cast<uint32_t>(src[idx[3] + c]);
                dst[dstIdx + c] = static_cast<uint8_t>((sum + 2u) / 4u);
            }
        }
    }
    return dst;
}

std::vector<uint8_t> downsampleNormalRgba8Box2x2(std::span<const uint8_t> src, uint32_t srcW, uint32_t srcH,
                                                 uint32_t& outW, uint32_t& outH) {
    const auto expectedElems = checkedPixelElementCount(srcW, srcH, 4u, sizeof(uint8_t));
    if (!expectedElems || src.size() != *expectedElems) {
        outW = 0u;
        outH = 0u;
        return {};
    }

    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<uint8_t> dst(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u, 0u);

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            const std::array<size_t, 4> idx = {
                (static_cast<size_t>(sy0) * srcW + sx0) * 4u, (static_cast<size_t>(sy0) * srcW + sx1) * 4u,
                (static_cast<size_t>(sy1) * srcW + sx0) * 4u, (static_cast<size_t>(sy1) * srcW + sx1) * 4u};
            float nx = 0.0f;
            float ny = 0.0f;
            float nz = 0.0f;
            uint32_t aSum = 0u;
            int valid = 0;
            for (size_t k = 0; k < 4u; ++k) {
                const float r = static_cast<float>(src[idx[k] + 0u]) * (1.0f / 255.0f);
                const float g = static_cast<float>(src[idx[k] + 1u]) * (1.0f / 255.0f);
                const float b = static_cast<float>(src[idx[k] + 2u]) * (1.0f / 255.0f);
                aSum += static_cast<uint32_t>(src[idx[k] + 3u]);
                if (!(r < 0.05f && g < 0.05f && b < 0.10f)) {
                    nx += r * 2.0f - 1.0f;
                    ny += g * 2.0f - 1.0f;
                    nz += b * 2.0f - 1.0f;
                    ++valid;
                }
            }
            const size_t dstIdx = (static_cast<size_t>(y) * outW + x) * 4u;
            if (valid == 0) {
                dst[dstIdx + 0u] = 128u;
                dst[dstIdx + 1u] = 128u;
                dst[dstIdx + 2u] = 255u;
            } else {
                const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (len > 1e-5f) {
                    nx /= len;
                    ny /= len;
                    nz /= len;
                } else {
                    nx = 0.0f;
                    ny = 0.0f;
                    nz = 1.0f;
                }
                dst[dstIdx + 0u] = static_cast<uint8_t>(std::lround(std::clamp(nx * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
                dst[dstIdx + 1u] = static_cast<uint8_t>(std::lround(std::clamp(ny * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
                dst[dstIdx + 2u] = static_cast<uint8_t>(std::lround(std::clamp(nz * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
            }
            dst[dstIdx + 3u] = static_cast<uint8_t>((aSum + 2u) / 4u);
        }
    }
    return dst;
}

std::vector<uint16_t> downsampleRgbaHalfBox2x2(std::span<const uint16_t> src, uint32_t srcW, uint32_t srcH,
                                               uint32_t& outW, uint32_t& outH) {
    const auto expectedElems = checkedPixelElementCount(srcW, srcH, 4u, sizeof(uint16_t));
    if (!expectedElems || src.size() != *expectedElems) {
        outW = 0u;
        outH = 0u;
        return {};
    }

    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<uint16_t> dst(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u, 0u);

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            const std::array<size_t, 4> idx = {
                (static_cast<size_t>(sy0) * srcW + sx0) * 4u, (static_cast<size_t>(sy0) * srcW + sx1) * 4u,
                (static_cast<size_t>(sy1) * srcW + sx0) * 4u, (static_cast<size_t>(sy1) * srcW + sx1) * 4u};
            const size_t dstIdx = (static_cast<size_t>(y) * outW + x) * 4u;
            for (size_t c = 0; c < 4u; ++c) {
                float avg = 0.25f * (glm::unpackHalf1x16(src[idx[0] + c]) + glm::unpackHalf1x16(src[idx[1] + c]) +
                                     glm::unpackHalf1x16(src[idx[2] + c]) + glm::unpackHalf1x16(src[idx[3] + c]));
                if (!std::isfinite(avg)) {
                    avg = 0.0f;
                }
                dst[dstIdx + c] = glm::packHalf1x16(std::clamp(avg, -65504.0f, 65504.0f));
            }
        }
    }
    return dst;
}

std::vector<float> downsampleRgbaFloat2x2(std::span<const float> src, uint32_t srcW, uint32_t srcH, uint32_t& outW,
                                          uint32_t& outH) {
    const auto expectedElems = checkedPixelElementCount(srcW, srcH, 4u, sizeof(float));
    if (!expectedElems || src.size() != *expectedElems) {
        outW = 0u;
        outH = 0u;
        return {};
    }

    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<float> dst(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u, 0.0f);

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            const std::array<size_t, 4> idx = {
                (static_cast<size_t>(sy0) * srcW + sx0) * 4u, (static_cast<size_t>(sy0) * srcW + sx1) * 4u,
                (static_cast<size_t>(sy1) * srcW + sx0) * 4u, (static_cast<size_t>(sy1) * srcW + sx1) * 4u};
            const size_t dstIdx = (static_cast<size_t>(y) * outW + x) * 4u;
            for (size_t c = 0; c < 4u; ++c) {
                const float avg = 0.25f * (src[idx[0] + c] + src[idx[1] + c] + src[idx[2] + c] + src[idx[3] + c]);
                dst[dstIdx + c] = std::isfinite(avg) ? avg : 0.0f;
            }
        }
    }
    return dst;
}

std::vector<float> downsampleNormalRgbaFloat2x2(std::span<const float> src, uint32_t srcW, uint32_t srcH,
                                                uint32_t& outW, uint32_t& outH) {
    const auto expectedElems = checkedPixelElementCount(srcW, srcH, 4u, sizeof(float));
    if (!expectedElems || src.size() != *expectedElems) {
        outW = 0u;
        outH = 0u;
        return {};
    }

    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<float> dst(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u, 0.0f);

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            const std::array<size_t, 4> idx = {
                (static_cast<size_t>(sy0) * srcW + sx0) * 4u, (static_cast<size_t>(sy0) * srcW + sx1) * 4u,
                (static_cast<size_t>(sy1) * srcW + sx0) * 4u, (static_cast<size_t>(sy1) * srcW + sx1) * 4u};
            float nx = 0.0f;
            float ny = 0.0f;
            float nz = 0.0f;
            float aSum = 0.0f;
            int valid = 0;
            for (size_t k = 0; k < 4u; ++k) {
                const float r = src[idx[k] + 0u];
                const float g = src[idx[k] + 1u];
                const float b = src[idx[k] + 2u];
                aSum += src[idx[k] + 3u];
                if (!isNormalMapGutterPixel(r, g, b)) {
                    nx += r * 2.0f - 1.0f;
                    ny += g * 2.0f - 1.0f;
                    nz += b * 2.0f - 1.0f;
                    ++valid;
                }
            }
            const size_t dstIdx = (static_cast<size_t>(y) * outW + x) * 4u;
            if (valid == 0) {
                dst[dstIdx + 0u] = 0.5f;
                dst[dstIdx + 1u] = 0.5f;
                dst[dstIdx + 2u] = 1.0f;
            } else {
                const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
                if (len > 1e-5f) {
                    nx /= len;
                    ny /= len;
                    nz /= len;
                } else {
                    nx = 0.0f;
                    ny = 0.0f;
                    nz = 1.0f;
                }
                dst[dstIdx + 0u] = std::clamp(nx * 0.5f + 0.5f, 0.0f, 1.0f);
                dst[dstIdx + 1u] = std::clamp(ny * 0.5f + 0.5f, 0.0f, 1.0f);
                dst[dstIdx + 2u] = std::clamp(nz * 0.5f + 0.5f, 0.0f, 1.0f);
            }
            const float aAvg = 0.25f * aSum;
            dst[dstIdx + 3u] = std::isfinite(aAvg) ? aAvg : 0.0f;
        }
    }
    return dst;
}

std::vector<float> downsampleScalarFloat2x2(std::span<const float> src, uint32_t srcW, uint32_t srcH, uint32_t& outW,
                                            uint32_t& outH) {
    const auto expectedElems = checkedPixelElementCount(srcW, srcH, 1u, sizeof(float));
    if (!expectedElems || src.size() != *expectedElems) {
        outW = 0u;
        outH = 0u;
        return {};
    }

    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<float> dst(static_cast<size_t>(outW) * static_cast<size_t>(outH), 0.0f);

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            const float avg =
                0.25f * (src[static_cast<size_t>(sy0) * srcW + sx0] + src[static_cast<size_t>(sy0) * srcW + sx1] +
                         src[static_cast<size_t>(sy1) * srcW + sx0] + src[static_cast<size_t>(sy1) * srcW + sx1]);
            dst[static_cast<size_t>(y) * outW + x] = std::isfinite(avg) ? avg : 0.0f;
        }
    }
    return dst;
}

std::vector<uint16_t> downsampleScalarHalfBox2x2(std::span<const uint16_t> src, uint32_t srcW, uint32_t srcH,
                                                 uint32_t& outW, uint32_t& outH) {
    const auto expectedElems = checkedPixelElementCount(srcW, srcH, 1u, sizeof(uint16_t));
    if (!expectedElems || src.size() != *expectedElems) {
        outW = 0u;
        outH = 0u;
        return {};
    }

    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<uint16_t> dst(static_cast<size_t>(outW) * static_cast<size_t>(outH), 0u);

    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            float avg = 0.25f * (glm::unpackHalf1x16(src[static_cast<size_t>(sy0) * srcW + sx0]) +
                                 glm::unpackHalf1x16(src[static_cast<size_t>(sy0) * srcW + sx1]) +
                                 glm::unpackHalf1x16(src[static_cast<size_t>(sy1) * srcW + sx0]) +
                                 glm::unpackHalf1x16(src[static_cast<size_t>(sy1) * srcW + sx1]));
            if (!std::isfinite(avg)) {
                avg = 0.0f;
            }
            dst[static_cast<size_t>(y) * outW + x] = glm::packHalf1x16(std::clamp(avg, -65504.0f, 65504.0f));
        }
    }
    return dst;
}

PreparedPixels<uint8_t> prepareRgba8Pixels(std::span<const uint8_t> pixels, uint32_t width, uint32_t height,
                                           bool isSRGB, uint32_t extraSkipMips, const PixelTransformParams& params) {
    const auto expectedElems = checkedPixelElementCount(width, height, 4u, sizeof(uint8_t));
    if (!expectedElems || pixels.size() != *expectedElems) {
        return {};
    }

    std::vector<uint8_t> owned;
    std::span<const uint8_t> current = pixels;

    if (!params.isNormalMap && params.hasValueTransform()) {
        owned.resize(*expectedElems);
        const size_t pxCount = static_cast<size_t>(width) * static_cast<size_t>(height);
        const auto& sc = params.valueScale;
        const auto& bi = params.valueBias;
        for (size_t i = 0; i < pxCount; ++i) {
            for (size_t c = 0; c < 4u; ++c) {
                float v = static_cast<float>(pixels[i * 4u + c]) * (1.0f / 255.0f);
                if (isSRGB && c < 3u) {
                    v = srgbToLinear(v);
                }
                v = v * sc[c] + bi[c];
                if (!std::isfinite(v)) {
                    v = 0.0f;
                }
                v = std::clamp(v, 0.0f, 1.0f);
                if (isSRGB && c < 3u) {
                    v = linearToSrgb(v);
                }
                owned[i * 4u + c] = static_cast<uint8_t>(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f));
            }
        }
        current = owned;
    }

    uint32_t curW = width;
    uint32_t curH = height;
    uint32_t actualSkipped = 0u;
    for (uint32_t s = 0; s < extraSkipMips && (curW > 1u || curH > 1u); ++s) {
        uint32_t nextW = 1u;
        uint32_t nextH = 1u;
        std::vector<uint8_t> next = (params.isNormalMap && !isSRGB)
                                        ? downsampleNormalRgba8Box2x2(current, curW, curH, nextW, nextH)
                                        : downsampleRgba8Box2x2(current, curW, curH, nextW, nextH);
        if (next.empty()) {
            return {};
        }
        owned = std::move(next);
        current = owned;
        curW = nextW;
        curH = nextH;
        ++actualSkipped;
    }

    PreparedPixels<uint8_t> result{};
    if (owned.empty()) {
        result.source = pixels;
    } else {
        result.owned = std::move(owned);
    }
    result.width = curW;
    result.height = curH;
    result.actualSkippedMips = actualSkipped;
    return result;
}

PreparedPixels<uint16_t> prepareRgba16FPixels(std::span<const uint16_t> pixels, uint32_t width, uint32_t height,
                                              uint32_t extraSkipMips, const PixelTransformParams& params) {
    const auto expectedElems = checkedPixelElementCount(width, height, 4u, sizeof(uint16_t));
    if (!expectedElems || pixels.size() != *expectedElems) {
        return {};
    }

    std::vector<uint16_t> owned;
    std::span<const uint16_t> current = pixels;

    if (!params.isNormalMap && params.hasValueTransform()) {
        owned.resize(*expectedElems);
        const size_t pxCount = static_cast<size_t>(width) * static_cast<size_t>(height);
        const auto& sc = params.valueScale;
        const auto& bi = params.valueBias;
        for (size_t i = 0; i < pxCount; ++i) {
            for (size_t c = 0; c < 4u; ++c) {
                float v = glm::unpackHalf1x16(pixels[i * 4u + c]) * sc[c] + bi[c];
                if (!std::isfinite(v)) {
                    v = 0.0f;
                }
                if (params.clampUnitRange) {
                    v = std::clamp(v, 0.0f, 1.0f);
                } else if (params.clampNonNegative) {
                    v = std::max(v, 0.0f);
                }
                owned[i * 4u + c] = glm::packHalf1x16(std::clamp(v, -65504.0f, 65504.0f));
            }
        }
        current = owned;
    }

    uint32_t curW = width;
    uint32_t curH = height;
    uint32_t actualSkipped = 0u;
    for (uint32_t s = 0; s < extraSkipMips && (curW > 1u || curH > 1u); ++s) {
        uint32_t nextW = 1u;
        uint32_t nextH = 1u;
        std::vector<uint16_t> next = downsampleRgbaHalfBox2x2(current, curW, curH, nextW, nextH);
        if (next.empty()) {
            return {};
        }
        owned = std::move(next);
        current = owned;
        curW = nextW;
        curH = nextH;
        ++actualSkipped;
    }

    PreparedPixels<uint16_t> result{};
    if (owned.empty()) {
        result.source = pixels;
    } else {
        result.owned = std::move(owned);
    }
    result.width = curW;
    result.height = curH;
    result.actualSkippedMips = actualSkipped;
    return result;
}

PreparedPixels<float> prepareRgba32FPixels(std::span<const float> pixels, uint32_t width, uint32_t height,
                                           uint32_t extraSkipMips, const PixelTransformParams& params) {
    const auto expectedElems = checkedPixelElementCount(width, height, 4u, sizeof(float));
    if (!expectedElems || pixels.size() != *expectedElems) {
        return {};
    }

    std::vector<float> owned;
    std::span<const float> current = pixels;

    if (!params.isNormalMap && params.hasValueTransform()) {
        owned.resize(*expectedElems);
        const size_t pxCount = static_cast<size_t>(width) * static_cast<size_t>(height);
        const auto& sc = params.valueScale;
        const auto& bi = params.valueBias;
        for (size_t i = 0; i < pxCount; ++i) {
            for (size_t c = 0; c < 4u; ++c) {
                float v = pixels[i * 4u + c] * sc[c] + bi[c];
                if (!std::isfinite(v)) {
                    v = 0.0f;
                }
                if (params.clampUnitRange) {
                    v = std::clamp(v, 0.0f, 1.0f);
                } else if (params.clampNonNegative) {
                    v = std::max(v, 0.0f);
                }
                owned[i * 4u + c] = v;
            }
        }
        current = owned;
    }

    uint32_t curW = width;
    uint32_t curH = height;
    uint32_t actualSkipped = 0u;
    for (uint32_t s = 0; s < extraSkipMips && (curW > 1u || curH > 1u); ++s) {
        uint32_t nextW = 1u;
        uint32_t nextH = 1u;
        std::vector<float> next = downsampleRgbaFloat2x2(current, curW, curH, nextW, nextH);
        if (next.empty()) {
            return {};
        }
        owned = std::move(next);
        current = owned;
        curW = nextW;
        curH = nextH;
        ++actualSkipped;
    }

    PreparedPixels<float> result{};
    if (owned.empty()) {
        result.source = pixels;
    } else {
        result.owned = std::move(owned);
    }
    result.width = curW;
    result.height = curH;
    result.actualSkippedMips = actualSkipped;
    return result;
}

PreparedPixels<uint16_t> prepareR16FPixels(std::span<const uint16_t> pixels, uint32_t width, uint32_t height,
                                           uint32_t extraSkipMips, const PixelTransformParams& params) {
    const auto expectedElems = checkedPixelElementCount(width, height, 1u, sizeof(uint16_t));
    if (!expectedElems || pixels.size() != *expectedElems) {
        return {};
    }

    std::vector<uint16_t> owned;
    std::span<const uint16_t> current = pixels;

    if (!params.isNormalMap && params.hasValueTransform()) {
        owned.resize(*expectedElems);
        const auto& sc = params.valueScale;
        const auto& bi = params.valueBias;
        for (size_t i = 0; i < *expectedElems; ++i) {
            float v = glm::unpackHalf1x16(pixels[i]) * sc[0] + bi[0];
            if (!std::isfinite(v)) {
                v = 0.0f;
            }
            if (params.clampUnitRange) {
                v = std::clamp(v, 0.0f, 1.0f);
            } else if (params.clampNonNegative) {
                v = std::max(v, 0.0f);
            }
            owned[i] = glm::packHalf1x16(std::clamp(v, -65504.0f, 65504.0f));
        }
        current = owned;
    }

    uint32_t curW = width;
    uint32_t curH = height;
    uint32_t actualSkipped = 0u;
    for (uint32_t s = 0; s < extraSkipMips && (curW > 1u || curH > 1u); ++s) {
        uint32_t nextW = 1u;
        uint32_t nextH = 1u;
        std::vector<uint16_t> next = downsampleScalarHalfBox2x2(current, curW, curH, nextW, nextH);
        if (next.empty()) {
            return {};
        }
        owned = std::move(next);
        current = owned;
        curW = nextW;
        curH = nextH;
        ++actualSkipped;
    }

    PreparedPixels<uint16_t> result{};
    if (owned.empty()) {
        result.source = pixels;
    } else {
        result.owned = std::move(owned);
    }
    result.width = curW;
    result.height = curH;
    result.actualSkippedMips = actualSkipped;
    return result;
}

PreparedPixels<float> prepareR32FPixels(std::span<const float> pixels, uint32_t width, uint32_t height,
                                        uint32_t extraSkipMips, const PixelTransformParams& params) {
    const auto expectedElems = checkedPixelElementCount(width, height, 1u, sizeof(float));
    if (!expectedElems || pixels.size() != *expectedElems) {
        return {};
    }

    std::vector<float> owned;
    std::span<const float> current = pixels;

    if (!params.isNormalMap && params.hasValueTransform()) {
        owned.resize(*expectedElems);
        const auto& sc = params.valueScale;
        const auto& bi = params.valueBias;
        for (size_t i = 0; i < *expectedElems; ++i) {
            float v = pixels[i] * sc[0] + bi[0];
            if (!std::isfinite(v)) {
                v = 0.0f;
            }
            if (params.clampUnitRange) {
                v = std::clamp(v, 0.0f, 1.0f);
            } else if (params.clampNonNegative) {
                v = std::max(v, 0.0f);
            }
            owned[i] = v;
        }
        current = owned;
    }

    uint32_t curW = width;
    uint32_t curH = height;
    uint32_t actualSkipped = 0u;
    for (uint32_t s = 0; s < extraSkipMips && (curW > 1u || curH > 1u); ++s) {
        uint32_t nextW = 1u;
        uint32_t nextH = 1u;
        std::vector<float> next = downsampleScalarFloat2x2(current, curW, curH, nextW, nextH);
        if (next.empty()) {
            return {};
        }
        owned = std::move(next);
        current = owned;
        curW = nextW;
        curH = nextH;
        ++actualSkipped;
    }

    PreparedPixels<float> result{};
    if (owned.empty()) {
        result.source = pixels;
    } else {
        result.owned = std::move(owned);
    }
    result.width = curW;
    result.height = curH;
    result.actualSkippedMips = actualSkipped;
    return result;
}

std::vector<std::vector<float>> generateRgba32FExtraMips(std::span<const float> mip0, uint32_t width, uint32_t height,
                                                         uint32_t mipLevels) {
    const auto expectedElems = checkedPixelElementCount(width, height, 4u, sizeof(float));
    if (!expectedElems || mip0.size() != *expectedElems || mipLevels <= 1u) {
        return {};
    }

    std::vector<std::vector<float>> extraMips;
    extraMips.reserve(std::min<size_t>(static_cast<size_t>(mipLevels - 1u), 32u));

    std::span<const float> prev = mip0;
    uint32_t curW = width;
    uint32_t curH = height;
    for (uint32_t m = 1u; m < mipLevels && (curW > 1u || curH > 1u); ++m) {
        uint32_t nextW = 1u;
        uint32_t nextH = 1u;
        std::vector<float> next = downsampleRgbaFloat2x2(prev, curW, curH, nextW, nextH);
        if (next.empty()) {
            return {};
        }
        extraMips.push_back(std::move(next));
        prev = extraMips.back();
        curW = nextW;
        curH = nextH;
    }
    return extraMips;
}

} // namespace usd_vk
