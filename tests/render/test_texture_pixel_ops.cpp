#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "render/texture_pixel_ops.hpp"

#include <glm/gtc/packing.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <type_traits>
#include <vector>

namespace {

using namespace usd_vk;

float refSrgbToLinear(float s) {
    return (s <= 0.04045f) ? (s / 12.92f) : std::pow((s + 0.055f) / 1.055f, 2.4f);
}

float refLinearToSrgb(float c) {
    c = std::clamp(c, 0.0f, 1.0f);
    return (c <= 0.0031308f) ? (12.92f * c) : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
}

std::vector<uint8_t> makeAsymmetricRgba8(uint32_t w, uint32_t h) {
    std::vector<uint8_t> out(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
            out[idx + 0u] = static_cast<uint8_t>((17u + x * 37u + y * 53u) % 256u);
            out[idx + 1u] = static_cast<uint8_t>((91u + x * 19u + y * 71u) % 256u);
            out[idx + 2u] = static_cast<uint8_t>((203u + x * 41u + y * 29u) % 256u);
            out[idx + 3u] = static_cast<uint8_t>((33u + x * 61u + y * 13u) % 256u);
        }
    }
    return out;
}

std::vector<float> makeAsymmetricRgba32F(uint32_t w, uint32_t h) {
    std::vector<float> out(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0.0f);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
            const float fx = static_cast<float>(x);
            const float fy = static_cast<float>(y);
            out[idx + 0u] = -0.75f + 0.45f * fx + 0.30f * fy;
            out[idx + 1u] = 0.125f + 0.20f * fx - 0.35f * fy;
            out[idx + 2u] = 2.50f - 0.30f * fx + 0.65f * fy;
            out[idx + 3u] = 0.25f + 0.15f * fx + 0.10f * fy;
        }
    }
    return out;
}

std::vector<uint16_t> packFloatVecToHalf(const std::vector<float>& src) {
    std::vector<uint16_t> out(src.size(), 0u);
    for (size_t i = 0; i < src.size(); ++i) {
        out[i] = glm::packHalf1x16(src[i]);
    }
    return out;
}

std::vector<float> makeAsymmetricScalar32F(uint32_t w, uint32_t h) {
    std::vector<float> out(static_cast<size_t>(w) * static_cast<size_t>(h), 0.0f);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            const size_t idx = static_cast<size_t>(y) * w + x;
            out[idx] = -0.60f + 0.37f * static_cast<float>(x) + 0.51f * static_cast<float>(y);
        }
    }
    return out;
}

std::vector<uint8_t> refTransformRgba8(const std::vector<uint8_t>& src, bool isSRGB,
                                       const PixelTransformParams& params) {
    std::vector<uint8_t> out(src.size(), 0u);
    const size_t pxCount = src.size() / 4u;
    for (size_t i = 0; i < pxCount; ++i) {
        for (size_t c = 0; c < 4u; ++c) {
            float v = static_cast<float>(src[i * 4u + c]) * (1.0f / 255.0f);
            if (isSRGB && c < 3u) {
                v = refSrgbToLinear(v);
            }
            v = v * params.valueScale[c] + params.valueBias[c];
            if (!std::isfinite(v)) {
                v = 0.0f;
            }
            v = std::clamp(v, 0.0f, 1.0f);
            if (isSRGB && c < 3u) {
                v = refLinearToSrgb(v);
            }
            out[i * 4u + c] = static_cast<uint8_t>(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f));
        }
    }
    return out;
}

std::vector<uint8_t> refBox2x2Rgba8(const std::vector<uint8_t>& src, uint32_t srcW, uint32_t srcH, uint32_t& outW,
                                    uint32_t& outH) {
    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<uint8_t> dst(static_cast<size_t>(outW) * static_cast<size_t>(outH) * 4u, 0u);
    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            for (size_t c = 0; c < 4u; ++c) {
                const uint32_t sum = static_cast<uint32_t>(src[(static_cast<size_t>(sy0) * srcW + sx0) * 4u + c]) +
                                     static_cast<uint32_t>(src[(static_cast<size_t>(sy0) * srcW + sx1) * 4u + c]) +
                                     static_cast<uint32_t>(src[(static_cast<size_t>(sy1) * srcW + sx0) * 4u + c]) +
                                     static_cast<uint32_t>(src[(static_cast<size_t>(sy1) * srcW + sx1) * 4u + c]);
                dst[(static_cast<size_t>(y) * outW + x) * 4u + c] = static_cast<uint8_t>((sum + 2u) / 4u);
            }
        }
    }
    return dst;
}

std::vector<float> refBox2x2Float(const std::vector<float>& src, uint32_t srcW, uint32_t srcH, size_t channels,
                                  uint32_t& outW, uint32_t& outH) {
    outW = std::max(1u, srcW / 2u);
    outH = std::max(1u, srcH / 2u);
    std::vector<float> dst(static_cast<size_t>(outW) * static_cast<size_t>(outH) * channels, 0.0f);
    for (uint32_t y = 0; y < outH; ++y) {
        const uint32_t sy0 = std::min(y * 2u, srcH - 1u);
        const uint32_t sy1 = std::min(sy0 + 1u, srcH - 1u);
        for (uint32_t x = 0; x < outW; ++x) {
            const uint32_t sx0 = std::min(x * 2u, srcW - 1u);
            const uint32_t sx1 = std::min(sx0 + 1u, srcW - 1u);
            for (size_t c = 0; c < channels; ++c) {
                const float avg = 0.25f * (src[(static_cast<size_t>(sy0) * srcW + sx0) * channels + c] +
                                           src[(static_cast<size_t>(sy0) * srcW + sx1) * channels + c] +
                                           src[(static_cast<size_t>(sy1) * srcW + sx0) * channels + c] +
                                           src[(static_cast<size_t>(sy1) * srcW + sx1) * channels + c]);
                dst[(static_cast<size_t>(y) * outW + x) * channels + c] = std::isfinite(avg) ? avg : 0.0f;
            }
        }
    }
    return dst;
}

uint8_t encodeNormalComponent(float n) {
    return static_cast<uint8_t>(std::lround(std::clamp(n * 0.5f + 0.5f, 0.0f, 1.0f) * 255.0f));
}

} // namespace

TEST_CASE("TexturePixelOps: format traits, checkedPixelElementCount guards, fail-closed inputs, and row flip",
          "[render][texture][pixel_ops][cpu]") {
    SECTION("PixelFormatTraits and checkedFormatElementCount for all 6 formats") {
        static_assert(std::is_same_v<PixelScalar_t<UncompressedPixelFormat::Rgba8Srgb>, uint8_t>);
        static_assert(std::is_same_v<PixelScalar_t<UncompressedPixelFormat::Rgba8Unorm>, uint8_t>);
        static_assert(std::is_same_v<PixelScalar_t<UncompressedPixelFormat::Rgba16F>, uint16_t>);
        static_assert(std::is_same_v<PixelScalar_t<UncompressedPixelFormat::Rgba32F>, float>);
        static_assert(std::is_same_v<PixelScalar_t<UncompressedPixelFormat::R16F>, uint16_t>);
        static_assert(std::is_same_v<PixelScalar_t<UncompressedPixelFormat::R32F>, float>);

        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::Rgba8Srgb>::kChannels == 4u);
        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::Rgba8Srgb>::kIsSRGB);
        REQUIRE(!PixelFormatTraits<UncompressedPixelFormat::Rgba8Srgb>::kIsHDR);

        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::Rgba8Unorm>::kChannels == 4u);
        REQUIRE(!PixelFormatTraits<UncompressedPixelFormat::Rgba8Unorm>::kIsSRGB);
        REQUIRE(!PixelFormatTraits<UncompressedPixelFormat::Rgba8Unorm>::kIsHDR);

        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::Rgba16F>::kChannels == 4u);
        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::Rgba16F>::kIsHDR);
        REQUIRE(!PixelFormatTraits<UncompressedPixelFormat::Rgba16F>::kIsSRGB);

        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::Rgba32F>::kChannels == 4u);
        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::Rgba32F>::kIsHDR);

        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::R16F>::kChannels == 1u);
        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::R16F>::kIsHDR);

        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::R32F>::kChannels == 1u);
        REQUIRE(PixelFormatTraits<UncompressedPixelFormat::R32F>::kIsHDR);

        REQUIRE(checkedFormatElementCount<UncompressedPixelFormat::Rgba8Srgb>(5u, 3u) == 60u);
        REQUIRE(checkedFormatElementCount<UncompressedPixelFormat::Rgba8Unorm>(8u, 4u) == 128u);
        REQUIRE(checkedFormatElementCount<UncompressedPixelFormat::Rgba16F>(4u, 4u) == 64u);
        REQUIRE(checkedFormatElementCount<UncompressedPixelFormat::Rgba32F>(4096u, 4096u) == 67108864u);
        REQUIRE(checkedFormatElementCount<UncompressedPixelFormat::R16F>(5u, 3u) == 15u);
        REQUIRE(checkedFormatElementCount<UncompressedPixelFormat::R32F>(1u, 4u) == 4u);

        PixelTransformParams tp{};
        REQUIRE(!tp.hasValueTransform());
        for (size_t c = 0; c < 4u; ++c) {
            PixelTransformParams scaled{};
            scaled.valueScale[c] = 1.25f;
            REQUIRE(scaled.hasValueTransform());

            PixelTransformParams biased{};
            biased.valueBias[c] = -0.1f;
            REQUIRE(biased.hasValueTransform());
        }
    }

    SECTION("Zero dimensions and 64-bit multiplication overflows fail closed") {
        REQUIRE(!checkedPixelElementCount(0u, 4u, 4u, 1u).has_value());
        REQUIRE(!checkedPixelElementCount(4u, 0u, 4u, 1u).has_value());
        REQUIRE(!checkedPixelElementCount(0u, 0u, 4u, 1u).has_value());
        REQUIRE(!checkedPixelElementCount(4u, 4u, 0u, 1u).has_value());
        REQUIRE(!checkedPixelElementCount(4u, 4u, 4u, 0u).has_value());

        // 2^31 * 2^31 * 4 wraps uint64_t to 0 without overflow protection
        constexpr uint32_t kTwoPow31 = 1u << 31;
        constexpr uint32_t kTwoPow30 = 1u << 30;
        REQUIRE(!checkedPixelElementCount(kTwoPow31, kTwoPow31, 4u, 1u).has_value());
        REQUIRE(!checkedPixelElementCount(kTwoPow30, kTwoPow30, 4u, 4u).has_value());
        REQUIRE(!checkedPixelElementCount(UINT32_MAX, UINT32_MAX, 1u, 1u).has_value());
        REQUIRE(!checkedPixelElementCount(4u, 4u, std::numeric_limits<size_t>::max() / 2u, 4u).has_value());

        REQUIRE(!checkedFormatElementCount<UncompressedPixelFormat::Rgba8Srgb>(kTwoPow31, kTwoPow31).has_value());
        REQUIRE(!checkedFormatElementCount<UncompressedPixelFormat::Rgba8Unorm>(kTwoPow31, kTwoPow31).has_value());
        REQUIRE(!checkedFormatElementCount<UncompressedPixelFormat::Rgba16F>(kTwoPow31, kTwoPow31).has_value());
        REQUIRE(!checkedFormatElementCount<UncompressedPixelFormat::Rgba32F>(kTwoPow31, kTwoPow31).has_value());
        REQUIRE(!checkedFormatElementCount<UncompressedPixelFormat::R16F>(kTwoPow31, kTwoPow31).has_value());
        REQUIRE(!checkedFormatElementCount<UncompressedPixelFormat::R32F>(kTwoPow31, kTwoPow31).has_value());
    }

    SECTION("Every prepare*Pixels, downsampler, and mipgen rejects zero-dim, overflow, and mismatched span sizes") {
        constexpr uint32_t kTwoPow31 = 1u << 31;
        const PixelTransformParams defaultParams{};
        const std::vector<uint8_t> u8Short(4u * 4u * 4u - 1u, 128u);
        const std::vector<uint8_t> u8Long(4u * 4u * 4u + 1u, 128u);
        const std::vector<uint16_t> u16RgbaShort(4u * 4u * 4u - 1u, glm::packHalf1x16(0.5f));
        const std::vector<uint16_t> u16RgbaLong(4u * 4u * 4u + 1u, glm::packHalf1x16(0.5f));
        const std::vector<float> f32RgbaShort(4u * 4u * 4u - 1u, 0.5f);
        const std::vector<float> f32RgbaLong(4u * 4u * 4u + 1u, 0.5f);
        const std::vector<uint16_t> u16ScalarShort(4u * 4u - 1u, glm::packHalf1x16(0.5f));
        const std::vector<uint16_t> u16ScalarLong(4u * 4u + 1u, glm::packHalf1x16(0.5f));
        const std::vector<float> f32ScalarShort(4u * 4u - 1u, 0.5f);
        const std::vector<float> f32ScalarLong(4u * 4u + 1u, 0.5f);

        auto checkBadPrepared = [](const auto& prep) {
            REQUIRE(!prep.valid());
            REQUIRE(prep.width == 0u);
            REQUIRE(prep.height == 0u);
            REQUIRE(prep.active().empty());
        };

        // Zero-dim, overflow, short, and long spans across all 6 format pipelines
        for (bool isSrgb : {false, true}) {
            checkBadPrepared(prepareRgba8Pixels({}, 0u, 4u, isSrgb, 1u, defaultParams));
            checkBadPrepared(prepareRgba8Pixels({}, 4u, 0u, isSrgb, 1u, defaultParams));
            checkBadPrepared(prepareRgba8Pixels(u8Short, kTwoPow31, kTwoPow31, isSrgb, 1u, defaultParams));
            checkBadPrepared(prepareRgba8Pixels(u8Short, 4u, 4u, isSrgb, 1u, defaultParams));
            checkBadPrepared(prepareRgba8Pixels(u8Long, 4u, 4u, isSrgb, 1u, defaultParams));
        }

        checkBadPrepared(prepareRgba16FPixels({}, 0u, 4u, 1u, defaultParams));
        checkBadPrepared(prepareRgba16FPixels({}, 4u, 0u, 1u, defaultParams));
        checkBadPrepared(prepareRgba16FPixels(u16RgbaShort, kTwoPow31, kTwoPow31, 1u, defaultParams));
        checkBadPrepared(prepareRgba16FPixels(u16RgbaShort, 4u, 4u, 1u, defaultParams));
        checkBadPrepared(prepareRgba16FPixels(u16RgbaLong, 4u, 4u, 1u, defaultParams));

        checkBadPrepared(prepareRgba32FPixels({}, 0u, 4u, 1u, defaultParams));
        checkBadPrepared(prepareRgba32FPixels({}, 4u, 0u, 1u, defaultParams));
        checkBadPrepared(prepareRgba32FPixels(f32RgbaShort, kTwoPow31, kTwoPow31, 1u, defaultParams));
        checkBadPrepared(prepareRgba32FPixels(f32RgbaShort, 4u, 4u, 1u, defaultParams));
        checkBadPrepared(prepareRgba32FPixels(f32RgbaLong, 4u, 4u, 1u, defaultParams));

        checkBadPrepared(prepareR16FPixels({}, 0u, 4u, 1u, defaultParams));
        checkBadPrepared(prepareR16FPixels({}, 4u, 0u, 1u, defaultParams));
        checkBadPrepared(prepareR16FPixels(u16ScalarShort, kTwoPow31, kTwoPow31, 1u, defaultParams));
        checkBadPrepared(prepareR16FPixels(u16ScalarShort, 4u, 4u, 1u, defaultParams));
        checkBadPrepared(prepareR16FPixels(u16ScalarLong, 4u, 4u, 1u, defaultParams));

        checkBadPrepared(prepareR32FPixels({}, 0u, 4u, 1u, defaultParams));
        checkBadPrepared(prepareR32FPixels({}, 4u, 0u, 1u, defaultParams));
        checkBadPrepared(prepareR32FPixels(f32ScalarShort, kTwoPow31, kTwoPow31, 1u, defaultParams));
        checkBadPrepared(prepareR32FPixels(f32ScalarShort, 4u, 4u, 1u, defaultParams));
        checkBadPrepared(prepareR32FPixels(f32ScalarLong, 4u, 4u, 1u, defaultParams));

        // All 7 downsamplers must zero outW/outH and return {}
        auto checkBadDownsample = [](const auto& fn, auto badSpan, uint32_t w, uint32_t h) {
            uint32_t outW = 99u;
            uint32_t outH = 77u;
            const auto out = fn(badSpan, w, h, outW, outH);
            REQUIRE(out.empty());
            REQUIRE(outW == 0u);
            REQUIRE(outH == 0u);
        };

        for (const auto& [bw, bh] :
             std::array<std::pair<uint32_t, uint32_t>, 3>{{{0u, 4u}, {4u, 0u}, {kTwoPow31, kTwoPow31}}}) {
            checkBadDownsample(downsampleRgba8Box2x2, std::span<const uint8_t>{u8Short}, bw, bh);
            checkBadDownsample(downsampleNormalRgba8Box2x2, std::span<const uint8_t>{u8Short}, bw, bh);
            checkBadDownsample(downsampleRgbaHalfBox2x2, std::span<const uint16_t>{u16RgbaShort}, bw, bh);
            checkBadDownsample(downsampleRgbaFloat2x2, std::span<const float>{f32RgbaShort}, bw, bh);
            checkBadDownsample(downsampleNormalRgbaFloat2x2, std::span<const float>{f32RgbaShort}, bw, bh);
            checkBadDownsample(downsampleScalarFloat2x2, std::span<const float>{f32ScalarShort}, bw, bh);
            checkBadDownsample(downsampleScalarHalfBox2x2, std::span<const uint16_t>{u16ScalarShort}, bw, bh);
        }
        checkBadDownsample(downsampleRgba8Box2x2, std::span<const uint8_t>{u8Short}, 4u, 4u);
        checkBadDownsample(downsampleNormalRgba8Box2x2, std::span<const uint8_t>{u8Long}, 4u, 4u);
        checkBadDownsample(downsampleRgbaHalfBox2x2, std::span<const uint16_t>{u16RgbaShort}, 4u, 4u);
        checkBadDownsample(downsampleRgbaFloat2x2, std::span<const float>{f32RgbaLong}, 4u, 4u);
        checkBadDownsample(downsampleNormalRgbaFloat2x2, std::span<const float>{f32RgbaShort}, 4u, 4u);
        checkBadDownsample(downsampleScalarFloat2x2, std::span<const float>{f32ScalarLong}, 4u, 4u);
        checkBadDownsample(downsampleScalarHalfBox2x2, std::span<const uint16_t>{u16ScalarShort}, 4u, 4u);

        // generateRgba32FExtraMips invalid calls
        REQUIRE(generateRgba32FExtraMips({}, 0u, 4u, 3u).empty());
        REQUIRE(generateRgba32FExtraMips({}, 4u, 0u, 3u).empty());
        REQUIRE(generateRgba32FExtraMips(f32RgbaShort, kTwoPow31, kTwoPow31, 3u).empty());
        REQUIRE(generateRgba32FExtraMips(f32RgbaShort, 4u, 4u, 3u).empty());
        REQUIRE(generateRgba32FExtraMips(f32RgbaLong, 4u, 4u, 3u).empty());
    }

    SECTION("flipImageRowsInPlace handles even, odd, 1-row, and malformed spans cleanly") {
        // Odd height 5x3 float scalar
        std::vector<float> img5x3 = makeAsymmetricScalar32F(5u, 3u);
        const std::vector<float> orig5x3 = img5x3;
        flipImageRowsInPlace(std::span<float>{img5x3}, 5u, 3u, 1u);
        for (uint32_t x = 0; x < 5u; ++x) {
            REQUIRE(img5x3[0u * 5u + x] == orig5x3[2u * 5u + x]);
            REQUIRE(img5x3[1u * 5u + x] == orig5x3[1u * 5u + x]); // Middle row preserved
            REQUIRE(img5x3[2u * 5u + x] == orig5x3[0u * 5u + x]);
        }

        // Even height 4x4 RGBA8
        std::vector<uint8_t> img4x4 = makeAsymmetricRgba8(4u, 4u);
        const std::vector<uint8_t> orig4x4 = img4x4;
        flipImageRowsInPlace(std::span<uint8_t>{img4x4}, 4u, 4u, 4u);
        for (uint32_t y = 0; y < 4u; ++y) {
            for (uint32_t x = 0; x < 4u; ++x) {
                for (size_t c = 0; c < 4u; ++c) {
                    REQUIRE(img4x4[(static_cast<size_t>(y) * 4u + x) * 4u + c] ==
                            orig4x4[(static_cast<size_t>(3u - y) * 4u + x) * 4u + c]);
                }
            }
        }

        // Height == 1 and mismatched span are safe no-ops
        std::vector<uint16_t> img4x1 = packFloatVecToHalf(makeAsymmetricScalar32F(4u, 1u));
        const std::vector<uint16_t> orig4x1 = img4x1;
        flipImageRowsInPlace(std::span<uint16_t>{img4x1}, 4u, 1u, 1u);
        REQUIRE(img4x1 == orig4x1);
        flipImageRowsInPlace(std::span<uint16_t>{img4x1}, 4u, 2u, 1u); // mismatched size
        REQUIRE(img4x1 == orig4x1);
    }
}

TEST_CASE("TexturePixelOps: zero-copy fast path across all 6 formats and 1x1 clamp",
          "[render][texture][pixel_ops][cpu]") {
    const std::array<std::pair<uint32_t, uint32_t>, 5> dims = {{{4u, 4u}, {8u, 4u}, {5u, 3u}, {1u, 4u}, {1u, 1u}}};
    const PixelTransformParams identityParams{};
    PixelTransformParams normalWithScale{};
    normalWithScale.isNormalMap = true;
    normalWithScale.valueScale = {3.0f, -2.0f, 0.5f, 2.0f};
    normalWithScale.valueBias = {0.4f, -0.3f, 0.2f, -0.1f};

    for (const auto& [w, h] : dims) {
        const uint32_t skip = (w == 1u && h == 1u) ? 4u : 0u; // 1x1 with extraSkipMips > 0 still stays zero-copy!

        const std::vector<uint8_t> rgba8 = makeAsymmetricRgba8(w, h);
        const std::vector<float> rgba32 = makeAsymmetricRgba32F(w, h);
        const std::vector<uint16_t> rgba16 = packFloatVecToHalf(rgba32);
        const std::vector<float> r32 = makeAsymmetricScalar32F(w, h);
        const std::vector<uint16_t> r16 = packFloatVecToHalf(r32);

        for (const PixelTransformParams& params : {identityParams, normalWithScale}) {
            // 1. Rgba8Srgb
            const auto pSrgb = prepareRgba8Pixels(rgba8, w, h, true, skip, params);
            REQUIRE(pSrgb.valid());
            REQUIRE(pSrgb.owned.empty());
            REQUIRE(pSrgb.active().data() == rgba8.data());
            REQUIRE(pSrgb.active().size() == rgba8.size());
            REQUIRE(pSrgb.width == w);
            REQUIRE(pSrgb.height == h);
            REQUIRE(pSrgb.actualSkippedMips == 0u);

            // 2. Rgba8Unorm
            const auto pUnorm = prepareRgba8Pixels(rgba8, w, h, false, skip, params);
            REQUIRE(pUnorm.valid());
            REQUIRE(pUnorm.owned.empty());
            REQUIRE(pUnorm.active().data() == rgba8.data());
            REQUIRE(pUnorm.active().size() == rgba8.size());
            REQUIRE(pUnorm.width == w);
            REQUIRE(pUnorm.height == h);
            REQUIRE(pUnorm.actualSkippedMips == 0u);

            // 3. Rgba16F
            const auto pRgba16 = prepareRgba16FPixels(rgba16, w, h, skip, params);
            REQUIRE(pRgba16.valid());
            REQUIRE(pRgba16.owned.empty());
            REQUIRE(pRgba16.active().data() == rgba16.data());
            REQUIRE(pRgba16.active().size() == rgba16.size());
            REQUIRE(pRgba16.width == w);
            REQUIRE(pRgba16.height == h);
            REQUIRE(pRgba16.actualSkippedMips == 0u);

            // 4. Rgba32F
            const auto pRgba32 = prepareRgba32FPixels(rgba32, w, h, skip, params);
            REQUIRE(pRgba32.valid());
            REQUIRE(pRgba32.owned.empty());
            REQUIRE(pRgba32.active().data() == rgba32.data());
            REQUIRE(pRgba32.active().size() == rgba32.size());
            REQUIRE(pRgba32.width == w);
            REQUIRE(pRgba32.height == h);
            REQUIRE(pRgba32.actualSkippedMips == 0u);

            // 5. R16F
            const auto pR16 = prepareR16FPixels(r16, w, h, skip, params);
            REQUIRE(pR16.valid());
            REQUIRE(pR16.owned.empty());
            REQUIRE(pR16.active().data() == r16.data());
            REQUIRE(pR16.active().size() == r16.size());
            REQUIRE(pR16.width == w);
            REQUIRE(pR16.height == h);
            REQUIRE(pR16.actualSkippedMips == 0u);

            // 6. R32F
            const auto pR32 = prepareR32FPixels(r32, w, h, skip, params);
            REQUIRE(pR32.valid());
            REQUIRE(pR32.owned.empty());
            REQUIRE(pR32.active().data() == r32.data());
            REQUIRE(pR32.active().size() == r32.size());
            REQUIRE(pR32.width == w);
            REQUIRE(pR32.height == h);
            REQUIRE(pR32.actualSkippedMips == 0u);
        }
    }
}

TEST_CASE("TexturePixelOps: Rgba8Unorm and Rgba8Srgb non-commuting scale/bias and extraSkipMips",
          "[render][texture][pixel_ops][cpu]") {
    PixelTransformParams params{};
    params.valueScale = {2.0f, 0.5f, -1.0f, 1.5f};
    params.valueBias = {-0.6f, 0.25f, 1.0f, -0.25f};

    SECTION("Exact transform-before-downsample across 4x4, 8x4, NPOT 5x3, 1x4, 1x1 and extraSkipMips=0,1,2,>=log2") {
        struct GeomCase {
            uint32_t w;
            uint32_t h;
            uint32_t maxPossibleDrops;
        };
        const std::array<GeomCase, 5> cases = {{
            {4u, 4u, 2u},
            {8u, 4u, 3u},
            {5u, 3u, 2u},
            {1u, 4u, 2u},
            {1u, 1u, 0u},
        }};

        for (const GeomCase& gc : cases) {
            const std::vector<uint8_t> src = makeAsymmetricRgba8(gc.w, gc.h);
            for (bool isSrgb : {false, true}) {
                for (uint32_t reqSkip : {0u, 1u, 2u, 6u}) {
                    const uint32_t expectedDrops = std::min(reqSkip, gc.maxPossibleDrops);
                    const auto res = prepareRgba8Pixels(src, gc.w, gc.h, isSrgb, reqSkip, params);
                    REQUIRE(res.valid());
                    REQUIRE(!res.owned.empty());
                    REQUIRE(res.active().data() == res.owned.data());
                    REQUIRE(res.actualSkippedMips == expectedDrops);

                    // Independent reference: transform FIRST, then downsample expectedDrops times
                    std::vector<uint8_t> ref = refTransformRgba8(src, isSrgb, params);
                    uint32_t rw = gc.w;
                    uint32_t rh = gc.h;
                    for (uint32_t s = 0; s < expectedDrops; ++s) {
                        uint32_t nw = 0u;
                        uint32_t nh = 0u;
                        ref = refBox2x2Rgba8(ref, rw, rh, nw, nh);
                        rw = nw;
                        rh = nh;
                    }

                    REQUIRE(res.width == rw);
                    REQUIRE(res.height == rh);
                    REQUIRE(res.active().size() == ref.size());
                    for (size_t i = 0; i < ref.size(); ++i) {
                        REQUIRE(res.active()[i] == ref[i]);
                    }
                }
            }
        }
    }

    SECTION("Non-commuting proof: RGBA8 transform strictly precedes 2x2 downsample; sRGB affects RGB but not Alpha") {
        // 2x2 block in R: {0, 0, 200, 255} with scale=2.0, bias=-0.6
        //   Transform-first (Unorm): {0, 0, 247, 255} -> avg = (0 + 0 + 247 + 255 + 2) / 4 = 126
        //   Wrong-order downsample-first: avg = 114 -> (114/255 * 2 - 0.6) * 255 = 75
        std::vector<uint8_t> px = {
            0u,   128u, 64u,  128u, // (0, 0)
            0u,   128u, 64u,  128u, // (1, 0)
            200u, 128u, 192u, 128u, // (0, 1)
            255u, 128u, 192u, 128u, // (1, 1)
        };
        PixelTransformParams nonComm{};
        nonComm.valueScale = {2.0f, 0.5f, 1.0f, 0.5f};
        nonComm.valueBias = {-0.6f, 0.0f, 0.0f, 0.25f};

        const auto unormRes = prepareRgba8Pixels(px, 2u, 2u, false, 1u, nonComm);
        REQUIRE(unormRes.valid());
        REQUIRE(unormRes.width == 1u);
        REQUIRE(unormRes.height == 1u);
        REQUIRE(unormRes.actualSkippedMips == 1u);
        REQUIRE(unormRes.active()[0] == 126u); // Strictly not 75u!
        REQUIRE(unormRes.active()[1] == 64u);
        REQUIRE(unormRes.active()[3] == 128u); // (128/255 * 0.5 + 0.25) * 255 = 127.75 -> 128

        const auto srgbRes = prepareRgba8Pixels(px, 2u, 2u, true, 1u, nonComm);
        REQUIRE(srgbRes.valid());
        REQUIRE(srgbRes.width == 1u);
        REQUIRE(srgbRes.height == 1u);
        REQUIRE(srgbRes.actualSkippedMips == 1u);
        // Alpha must stay strictly linear (identical to Unorm!), while midtone G (128 -> linear ~0.216 * 0.5 -> sRGB ~93)
        // differs sharply from Unorm G (64)!
        REQUIRE(srgbRes.active()[3] == unormRes.active()[3]);
        REQUIRE(srgbRes.active()[1] > unormRes.active()[1] + 20u);
        const std::vector<uint8_t> srgbRef = refTransformRgba8(px, true, nonComm);
        uint32_t rw = 0u;
        uint32_t rh = 0u;
        const std::vector<uint8_t> srgbRefDown = refBox2x2Rgba8(srgbRef, 2u, 2u, rw, rh);
        for (size_t c = 0; c < 4u; ++c) {
            REQUIRE(srgbRes.active()[c] == srgbRefDown[c]);
        }
    }
}

TEST_CASE("TexturePixelOps: Rgba16F, Rgba32F, R16F, R32F non-commuting scale/bias, clamp modes, and extraSkipMips",
          "[render][texture][pixel_ops][cpu]") {
    SECTION("Non-commuting transform-before-downsample proof across all 4 float/half formats") {
        // 2x2 values {-2.0, 0.25, 0.50, 1.50} with scale=2.0, bias=-0.5:
        //   Transform-first (clampUnitRange):   {0.0, 0.0, 0.5, 1.0} -> avg = 0.375
        //   Transform-first (clampNonNegative): {0.0, 0.0, 0.5, 2.5} -> avg = 0.750
        //   Wrong-order (downsample-first):     avg = 0.0625 -> *2 - 0.5 = -0.375 -> clamped = 0.0
        const std::vector<float> scalarBlock = {-2.0f, 0.25f, 0.50f, 1.50f};
        const std::vector<uint16_t> scalarHalfBlock = packFloatVecToHalf(scalarBlock);

        // Per-channel asymmetric RGBA 2x2 block
        const std::vector<float> rgbaBlock = {
            -2.0f, 0.10f, 3.0f,  0.25f, // (0,0)
            0.25f, 0.30f, 1.0f,  0.50f, // (1,0)
            0.50f, 0.50f, -1.0f, 0.75f, // (0,1)
            1.50f, 0.70f, 5.0f,  1.00f, // (1,1)
        };
        const std::vector<uint16_t> rgbaHalfBlock = packFloatVecToHalf(rgbaBlock);

        PixelTransformParams unitParams{};
        unitParams.clampUnitRange = true;
        unitParams.valueScale = {2.0f, -1.0f, 0.5f, 2.0f};
        unitParams.valueBias = {-0.5f, 0.6f, -0.5f, -0.5f};

        PixelTransformParams nonNegParams = unitParams;
        nonNegParams.clampUnitRange = false;
        nonNegParams.clampNonNegative = true;

        // R32F (note: channels 1..3 scale/bias must NOT affect scalar channel 0)
        const auto r32Unit = prepareR32FPixels(scalarBlock, 2u, 2u, 1u, unitParams);
        REQUIRE(r32Unit.valid());
        REQUIRE(r32Unit.width == 1u);
        REQUIRE(r32Unit.height == 1u);
        REQUIRE(r32Unit.actualSkippedMips == 1u);
        REQUIRE(r32Unit.active()[0] == Catch::Approx(0.375f).margin(1e-6f));

        const auto r32NonNeg = prepareR32FPixels(scalarBlock, 2u, 2u, 1u, nonNegParams);
        REQUIRE(r32NonNeg.valid());
        REQUIRE(r32NonNeg.active()[0] == Catch::Approx(0.75f).margin(1e-6f));

        // R16F
        const auto r16Unit = prepareR16FPixels(scalarHalfBlock, 2u, 2u, 1u, unitParams);
        REQUIRE(r16Unit.valid());
        REQUIRE(r16Unit.actualSkippedMips == 1u);
        REQUIRE(glm::unpackHalf1x16(r16Unit.active()[0]) == Catch::Approx(0.375f).margin(2e-3f));

        const auto r16NonNeg = prepareR16FPixels(scalarHalfBlock, 2u, 2u, 1u, nonNegParams);
        REQUIRE(r16NonNeg.valid());
        REQUIRE(glm::unpackHalf1x16(r16NonNeg.active()[0]) == Catch::Approx(0.75f).margin(2e-3f));

        // Rgba32F: verify all 4 asymmetric channels
        //   Ch0 (unit): {0, 0, 0.5, 1.0} -> 0.375; (nonNeg): {0, 0, 0.5, 2.5} -> 0.75
        //   Ch1: v * -1 + 0.6 = {0.5, 0.3, 0.1, -0.1} -> clamped >=0 = {0.5, 0.3, 0.1, 0.0} -> 0.225
        //   Ch2 (unit): v * 0.5 - 0.5 = {1.0, 0.0, -1.0, 2.0} -> clamped [0,1] = {1,0,0,1} -> 0.5
        //   Ch2 (nonNeg): {1.0, 0.0, 0.0, 2.0} -> 0.75
        //   Ch3 (unit): v * 2 - 0.5 = {0.0, 0.5, 1.0, 1.5} -> clamped [0,1] = {0.0, 0.5, 1.0, 1.0} -> 0.625
        //   Ch3 (nonNeg): {0.0, 0.5, 1.0, 1.5} -> 0.75
        const auto rgba32Unit = prepareRgba32FPixels(rgbaBlock, 2u, 2u, 1u, unitParams);
        REQUIRE(rgba32Unit.valid());
        REQUIRE(rgba32Unit.actualSkippedMips == 1u);
        REQUIRE(rgba32Unit.active()[0] == Catch::Approx(0.375f).margin(1e-6f));
        REQUIRE(rgba32Unit.active()[1] == Catch::Approx(0.225f).margin(1e-6f));
        REQUIRE(rgba32Unit.active()[2] == Catch::Approx(0.500f).margin(1e-6f));
        REQUIRE(rgba32Unit.active()[3] == Catch::Approx(0.625f).margin(1e-6f));

        const auto rgba32NonNeg = prepareRgba32FPixels(rgbaBlock, 2u, 2u, 1u, nonNegParams);
        REQUIRE(rgba32NonNeg.valid());
        REQUIRE(rgba32NonNeg.active()[0] == Catch::Approx(0.750f).margin(1e-6f));
        REQUIRE(rgba32NonNeg.active()[1] == Catch::Approx(0.225f).margin(1e-6f));
        REQUIRE(rgba32NonNeg.active()[2] == Catch::Approx(0.750f).margin(1e-6f));
        REQUIRE(rgba32NonNeg.active()[3] == Catch::Approx(0.750f).margin(1e-6f));

        // Rgba16F: identical math within fp16 precision
        const auto rgba16Unit = prepareRgba16FPixels(rgbaHalfBlock, 2u, 2u, 1u, unitParams);
        REQUIRE(rgba16Unit.valid());
        REQUIRE(rgba16Unit.actualSkippedMips == 1u);
        REQUIRE(glm::unpackHalf1x16(rgba16Unit.active()[0]) == Catch::Approx(0.375f).margin(3e-3f));
        REQUIRE(glm::unpackHalf1x16(rgba16Unit.active()[1]) == Catch::Approx(0.225f).margin(3e-3f));
        REQUIRE(glm::unpackHalf1x16(rgba16Unit.active()[2]) == Catch::Approx(0.500f).margin(3e-3f));
        REQUIRE(glm::unpackHalf1x16(rgba16Unit.active()[3]) == Catch::Approx(0.625f).margin(3e-3f));

        const auto rgba16NonNeg = prepareRgba16FPixels(rgbaHalfBlock, 2u, 2u, 1u, nonNegParams);
        REQUIRE(rgba16NonNeg.valid());
        REQUIRE(glm::unpackHalf1x16(rgba16NonNeg.active()[0]) == Catch::Approx(0.750f).margin(3e-3f));
        REQUIRE(glm::unpackHalf1x16(rgba16NonNeg.active()[1]) == Catch::Approx(0.225f).margin(3e-3f));
        REQUIRE(glm::unpackHalf1x16(rgba16NonNeg.active()[2]) == Catch::Approx(0.750f).margin(3e-3f));
        REQUIRE(glm::unpackHalf1x16(rgba16NonNeg.active()[3]) == Catch::Approx(0.750f).margin(3e-3f));
    }

    SECTION("All geometries (4x4, 8x4, NPOT 5x3, 1x4, 1x1) and extraSkipMips=1,2,>=log2 clamp at 1x1") {
        struct GeomCase {
            uint32_t w;
            uint32_t h;
            uint32_t maxDrops;
        };
        const std::array<GeomCase, 5> cases = {{{4u, 4u, 2u}, {8u, 4u, 3u}, {5u, 3u, 2u}, {1u, 4u, 2u}, {1u, 1u, 0u}}};

        PixelTransformParams unclamped{};
        unclamped.valueScale = {1.5f, -0.5f, 0.75f, 2.0f};
        unclamped.valueBias = {0.25f, 1.0f, -0.5f, -0.125f};

        for (const GeomCase& gc : cases) {
            const std::vector<float> rgba32 = makeAsymmetricRgba32F(gc.w, gc.h);
            const std::vector<uint16_t> rgba16 = packFloatVecToHalf(rgba32);
            const std::vector<float> r32 = makeAsymmetricScalar32F(gc.w, gc.h);
            const std::vector<uint16_t> r16 = packFloatVecToHalf(r32);

            for (uint32_t reqSkip : {1u, 2u, 7u}) {
                const uint32_t expectedDrops = std::min(reqSkip, gc.maxDrops);

                // Reference RGBA32F
                std::vector<float> refRgba = rgba32;
                for (size_t i = 0; i < refRgba.size(); i += 4u) {
                    for (size_t c = 0; c < 4u; ++c) {
                        refRgba[i + c] = refRgba[i + c] * unclamped.valueScale[c] + unclamped.valueBias[c];
                    }
                }
                uint32_t rw = gc.w;
                uint32_t rh = gc.h;
                for (uint32_t s = 0; s < expectedDrops; ++s) {
                    uint32_t nw = 0u;
                    uint32_t nh = 0u;
                    refRgba = refBox2x2Float(refRgba, rw, rh, 4u, nw, nh);
                    rw = nw;
                    rh = nh;
                }

                const auto p32 = prepareRgba32FPixels(rgba32, gc.w, gc.h, reqSkip, unclamped);
                REQUIRE(p32.valid());
                REQUIRE(p32.width == rw);
                REQUIRE(p32.height == rh);
                REQUIRE(p32.actualSkippedMips == expectedDrops);
                REQUIRE(p32.active().size() == refRgba.size());
                for (size_t i = 0; i < refRgba.size(); ++i) {
                    REQUIRE(p32.active()[i] == Catch::Approx(refRgba[i]).margin(1e-5f));
                }

                const auto p16 = prepareRgba16FPixels(rgba16, gc.w, gc.h, reqSkip, unclamped);
                REQUIRE(p16.valid());
                REQUIRE(p16.width == rw);
                REQUIRE(p16.height == rh);
                REQUIRE(p16.actualSkippedMips == expectedDrops);
                REQUIRE(p16.active().size() == refRgba.size());
                for (size_t i = 0; i < refRgba.size(); ++i) {
                    REQUIRE(glm::unpackHalf1x16(p16.active()[i]) == Catch::Approx(refRgba[i]).margin(2e-2f));
                }

                // Reference R32F / R16F
                std::vector<float> refScalar = r32;
                for (float& v : refScalar) {
                    v = v * unclamped.valueScale[0] + unclamped.valueBias[0];
                }
                uint32_t sw = gc.w;
                uint32_t sh = gc.h;
                for (uint32_t s = 0; s < expectedDrops; ++s) {
                    uint32_t nw = 0u;
                    uint32_t nh = 0u;
                    refScalar = refBox2x2Float(refScalar, sw, sh, 1u, nw, nh);
                    sw = nw;
                    sh = nh;
                }

                const auto ps32 = prepareR32FPixels(r32, gc.w, gc.h, reqSkip, unclamped);
                REQUIRE(ps32.valid());
                REQUIRE(ps32.width == sw);
                REQUIRE(ps32.height == sh);
                REQUIRE(ps32.actualSkippedMips == expectedDrops);
                REQUIRE(ps32.active().size() == refScalar.size());
                for (size_t i = 0; i < refScalar.size(); ++i) {
                    REQUIRE(ps32.active()[i] == Catch::Approx(refScalar[i]).margin(1e-5f));
                }

                const auto ps16 = prepareR16FPixels(r16, gc.w, gc.h, reqSkip, unclamped);
                REQUIRE(ps16.valid());
                REQUIRE(ps16.width == sw);
                REQUIRE(ps16.height == sh);
                REQUIRE(ps16.actualSkippedMips == expectedDrops);
                REQUIRE(ps16.active().size() == refScalar.size());
                for (size_t i = 0; i < refScalar.size(); ++i) {
                    REQUIRE(glm::unpackHalf1x16(ps16.active()[i]) == Catch::Approx(refScalar[i]).margin(2e-2f));
                }
            }
        }
    }

    SECTION("Half-float range clamping prevents overflow to +/-Inf on Rgba16F and R16F") {
        const std::vector<uint16_t> bigRgba = {glm::packHalf1x16(50000.0f), glm::packHalf1x16(-50000.0f),
                                               glm::packHalf1x16(100.0f), glm::packHalf1x16(1.0f)};
        const std::vector<uint16_t> bigScalar = {glm::packHalf1x16(50000.0f), glm::packHalf1x16(-50000.0f)};
        PixelTransformParams boost{};
        boost.valueScale = {3.0f, 3.0f, 1.0f, 1.0f};

        const auto rgbaRes = prepareRgba16FPixels(bigRgba, 1u, 1u, 0u, boost);
        REQUIRE(rgbaRes.valid());
        REQUIRE(std::isfinite(glm::unpackHalf1x16(rgbaRes.active()[0])));
        REQUIRE(std::isfinite(glm::unpackHalf1x16(rgbaRes.active()[1])));
        REQUIRE(glm::unpackHalf1x16(rgbaRes.active()[0]) == Catch::Approx(65504.0f).margin(1.0f));
        REQUIRE(glm::unpackHalf1x16(rgbaRes.active()[1]) == Catch::Approx(-65504.0f).margin(1.0f));

        const auto rRes = prepareR16FPixels(bigScalar, 2u, 1u, 0u, boost);
        REQUIRE(rRes.valid());
        REQUIRE(glm::unpackHalf1x16(rRes.active()[0]) == Catch::Approx(65504.0f).margin(1.0f));
        REQUIRE(glm::unpackHalf1x16(rRes.active()[1]) == Catch::Approx(-65504.0f).margin(1.0f));
    }
}

TEST_CASE("TexturePixelOps: normal maps ignore scale/bias, mask (0,0,0) gutters, and renormalize",
          "[render][texture][pixel_ops][cpu]") {
    PixelTransformParams hostileNormalParams{};
    hostileNormalParams.isNormalMap = true;
    hostileNormalParams.valueScale = {5.0f, -3.0f, 0.2f, 2.5f};
    hostileNormalParams.valueBias = {0.8f, -0.5f, 0.4f, -0.7f};

    SECTION("RGBA8 Unorm normal map: gutter masking, renormalization, cancellation fallback, and scale/bias ignored") {
        std::vector<uint8_t> nrm(4u * 4u * 4u, 0u);
        auto setPx = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
            const size_t idx = (static_cast<size_t>(y) * 4u + x) * 4u;
            nrm[idx + 0u] = r;
            nrm[idx + 1u] = g;
            nrm[idx + 2u] = b;
            nrm[idx + 3u] = a;
        };

        // Quadrant (0,0): 3 valid tilted (+1, 0, 0) normals + 1 (0,0,0) UV gutter
        setPx(0, 0, 255, 128, 128, 240);
        setPx(1, 0, 255, 128, 128, 240);
        setPx(0, 1, 255, 128, 128, 240);
        setPx(1, 1, 0, 0, 0, 40);

        // Quadrant (1,0): 4 all-gutter (0,0,0) pixels -> remapped to flat (128, 128, 255)
        for (uint32_t y = 0; y < 2u; ++y) {
            for (uint32_t x = 2u; x < 4u; ++x) {
                setPx(x, y, 0, 0, 0, 255);
            }
        }

        // Quadrant (0,1): two angled unit normals (+0.6, 0, +0.8) and (0, +0.6, +0.8) -> renormalized!
        const uint8_t p6 = encodeNormalComponent(0.6f);
        const uint8_t p8 = encodeNormalComponent(0.8f);
        const uint8_t z0 = encodeNormalComponent(0.0f);
        setPx(0, 2, p6, z0, p8, 200);
        setPx(1, 2, z0, p6, p8, 200);
        setPx(0, 3, p6, z0, p8, 200);
        setPx(1, 3, z0, p6, p8, 200);

        // Quadrant (1,1): cancelling opposite normals (255,128,128) and (0,127,127) sum to exact (0,0,0) in 8-bit UNORM
        // -> length <= 1e-5 fallback to flat (128, 128, 255). Neither pixel is a gutter (g,b ~= 0.50 >= 0.05).
        setPx(2, 2, 255, 128, 128, 100);
        setPx(3, 2, 0, 127, 127, 100);
        setPx(2, 3, 255, 128, 128, 100);
        setPx(3, 3, 0, 127, 127, 100);

        const auto res = prepareRgba8Pixels(nrm, 4u, 4u, false, 1u, hostileNormalParams);
        REQUIRE(res.valid());
        REQUIRE(res.width == 2u);
        REQUIRE(res.height == 2u);
        REQUIRE(res.actualSkippedMips == 1u);

        auto pxAt = [&](uint32_t x, uint32_t y) {
            const size_t idx = (static_cast<size_t>(y) * 2u + x) * 4u;
            return std::array<uint8_t, 4>{res.active()[idx + 0u], res.active()[idx + 1u], res.active()[idx + 2u],
                                          res.active()[idx + 3u]};
        };

        // Q(0,0): gutter masked out -> pure (+1, 0, 0) = (255, 128, 128); alpha = (240*3 + 40 + 2)/4 = 190
        const auto q00 = pxAt(0, 0);
        REQUIRE(q00[0] == 255u);
        REQUIRE(q00[1] >= 127u);
        REQUIRE(q00[1] <= 129u);
        REQUIRE(q00[2] >= 127u);
        REQUIRE(q00[2] <= 129u);
        REQUIRE(q00[3] == 190u);

        // Q(1,0): all-gutter -> flat (128, 128, 255, 255)
        const auto q10 = pxAt(1, 0);
        REQUIRE(q10[0] == 128u);
        REQUIRE(q10[1] == 128u);
        REQUIRE(q10[2] == 255u);
        REQUIRE(q10[3] == 255u);

        // Q(0,1): renormalized unit normal
        const auto q01 = pxAt(0, 1);
        const float nx = static_cast<float>(q01[0]) / 255.0f * 2.0f - 1.0f;
        const float ny = static_cast<float>(q01[1]) / 255.0f * 2.0f - 1.0f;
        const float nz = static_cast<float>(q01[2]) / 255.0f * 2.0f - 1.0f;
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        const float refNorm = std::sqrt(0.6f * 0.6f + 0.6f * 0.6f + 1.6f * 1.6f);
        REQUIRE(len == Catch::Approx(1.0f).margin(0.02f));
        REQUIRE(nx == Catch::Approx(0.6f / refNorm).margin(0.02f));
        REQUIRE(ny == Catch::Approx(0.6f / refNorm).margin(0.02f));
        REQUIRE(nz == Catch::Approx(1.6f / refNorm).margin(0.02f));
        REQUIRE(q01[3] == 200u);

        // Q(1,1): opposite normals cancel -> fallback flat (128, 128, 255, 100)
        const auto q11 = pxAt(1, 1);
        REQUIRE(q11[0] == 128u);
        REQUIRE(q11[1] == 128u);
        REQUIRE(q11[2] == 255u);
        REQUIRE(q11[3] == 100u);
    }

    SECTION("downsampleNormalRgbaFloat2x2: gutter & NaN masking, renormalization, and cancellation fallback") {
        const float qNan = std::numeric_limits<float>::quiet_NaN();
        std::vector<float> nrm(4u * 4u * 4u, 0.0f);
        auto setPx = [&](uint32_t x, uint32_t y, float r, float g, float b, float a) {
            const size_t idx = (static_cast<size_t>(y) * 4u + x) * 4u;
            nrm[idx + 0u] = r;
            nrm[idx + 1u] = g;
            nrm[idx + 2u] = b;
            nrm[idx + 3u] = a;
        };

        // Q(0,0): 2 valid (+1, 0, 0) + 1 (0,0,0) gutter + 1 NaN gutter
        setPx(0, 0, 1.0f, 0.5f, 0.5f, 0.8f);
        setPx(1, 0, 1.0f, 0.5f, 0.5f, 0.8f);
        setPx(0, 1, 0.0f, 0.0f, 0.0f, 0.0f);
        setPx(1, 1, qNan, 0.5f, 1.0f, 0.4f);

        // Q(1,0): all gutters + NaN alpha
        for (uint32_t y = 0; y < 2u; ++y) {
            for (uint32_t x = 2u; x < 4u; ++x) {
                setPx(x, y, 0.0f, 0.0f, 0.0f, qNan);
            }
        }

        // Q(0,1): (+0.6, 0, +0.8) & (0, +0.6, +0.8) encoded as 0.5*n + 0.5 -> (0.8, 0.5, 0.9) & (0.5, 0.8, 0.9)
        setPx(0, 2, 0.8f, 0.5f, 0.9f, 1.0f);
        setPx(1, 2, 0.5f, 0.8f, 0.9f, 1.0f);
        setPx(0, 3, 0.8f, 0.5f, 0.9f, 1.0f);
        setPx(1, 3, 0.5f, 0.8f, 0.9f, 1.0f);

        // Q(1,1): cancelling (+1, 0, 0) and (-1, 0, 0)
        setPx(2, 2, 1.0f, 0.5f, 0.5f, 0.5f);
        setPx(3, 2, 0.0f, 0.5f, 0.5f, 0.5f);
        setPx(2, 3, 1.0f, 0.5f, 0.5f, 0.5f);
        setPx(3, 3, 0.0f, 0.5f, 0.5f, 0.5f);

        uint32_t outW = 0u;
        uint32_t outH = 0u;
        const std::vector<float> out = downsampleNormalRgbaFloat2x2(nrm, 4u, 4u, outW, outH);
        REQUIRE(outW == 2u);
        REQUIRE(outH == 2u);
        REQUIRE(out.size() == 2u * 2u * 4u);

        auto pxAt = [&](uint32_t x, uint32_t y) {
            const size_t idx = (static_cast<size_t>(y) * 2u + x) * 4u;
            return std::array<float, 4>{out[idx + 0u], out[idx + 1u], out[idx + 2u], out[idx + 3u]};
        };

        const auto q00 = pxAt(0, 0);
        REQUIRE(q00[0] == Catch::Approx(1.0f).margin(1e-5f));
        REQUIRE(q00[1] == Catch::Approx(0.5f).margin(1e-5f));
        REQUIRE(q00[2] == Catch::Approx(0.5f).margin(1e-5f));
        REQUIRE(q00[3] == Catch::Approx(0.5f).margin(1e-5f));

        const auto q10 = pxAt(1, 0);
        REQUIRE(q10[0] == Catch::Approx(0.5f).margin(1e-5f));
        REQUIRE(q10[1] == Catch::Approx(0.5f).margin(1e-5f));
        REQUIRE(q10[2] == Catch::Approx(1.0f).margin(1e-5f));
        REQUIRE(std::isfinite(q10[3]));
        REQUIRE(q10[3] == Catch::Approx(0.0f).margin(1e-5f));

        const auto q01 = pxAt(0, 1);
        const float nx = q01[0] * 2.0f - 1.0f;
        const float ny = q01[1] * 2.0f - 1.0f;
        const float nz = q01[2] * 2.0f - 1.0f;
        const float refNorm = std::sqrt(0.6f * 0.6f + 0.6f * 0.6f + 1.6f * 1.6f);
        REQUIRE(std::sqrt(nx * nx + ny * ny + nz * nz) == Catch::Approx(1.0f).margin(1e-5f));
        REQUIRE(nx == Catch::Approx(0.6f / refNorm).margin(1e-5f));
        REQUIRE(ny == Catch::Approx(0.6f / refNorm).margin(1e-5f));
        REQUIRE(nz == Catch::Approx(1.6f / refNorm).margin(1e-5f));
        REQUIRE(q01[3] == Catch::Approx(1.0f).margin(1e-5f));

        const auto q11 = pxAt(1, 1);
        REQUIRE(q11[0] == Catch::Approx(0.5f).margin(1e-5f));
        REQUIRE(q11[1] == Catch::Approx(0.5f).margin(1e-5f));
        REQUIRE(q11[2] == Catch::Approx(1.0f).margin(1e-5f));
        REQUIRE(q11[3] == Catch::Approx(0.5f).margin(1e-5f));
    }

    SECTION("Float/half pipelines also ignore valueScale/valueBias when isNormalMap=true during downsampling") {
        const std::vector<float> rgba32 = makeAsymmetricRgba32F(4u, 4u);
        const std::vector<uint16_t> rgba16 = packFloatVecToHalf(rgba32);
        const std::vector<float> r32 = makeAsymmetricScalar32F(4u, 4u);
        const std::vector<uint16_t> r16 = packFloatVecToHalf(r32);
        const PixelTransformParams identity{};

        const auto f32Norm = prepareRgba32FPixels(rgba32, 4u, 4u, 1u, hostileNormalParams);
        const auto f32Base = prepareRgba32FPixels(rgba32, 4u, 4u, 1u, identity);
        REQUIRE(f32Norm.valid());
        REQUIRE(std::equal(f32Norm.active().begin(), f32Norm.active().end(), f32Base.active().begin(),
                           f32Base.active().end()));

        const auto f16Norm = prepareRgba16FPixels(rgba16, 4u, 4u, 1u, hostileNormalParams);
        const auto f16Base = prepareRgba16FPixels(rgba16, 4u, 4u, 1u, identity);
        REQUIRE(f16Norm.valid());
        REQUIRE(std::equal(f16Norm.active().begin(), f16Norm.active().end(), f16Base.active().begin(),
                           f16Base.active().end()));

        const auto s32Norm = prepareR32FPixels(r32, 4u, 4u, 1u, hostileNormalParams);
        const auto s32Base = prepareR32FPixels(r32, 4u, 4u, 1u, identity);
        REQUIRE(s32Norm.valid());
        REQUIRE(std::equal(s32Norm.active().begin(), s32Norm.active().end(), s32Base.active().begin(),
                           s32Base.active().end()));

        const auto s16Norm = prepareR16FPixels(r16, 4u, 4u, 1u, hostileNormalParams);
        const auto s16Base = prepareR16FPixels(r16, 4u, 4u, 1u, identity);
        REQUIRE(s16Norm.valid());
        REQUIRE(std::equal(s16Norm.active().begin(), s16Norm.active().end(), s16Base.active().begin(),
                           s16Base.active().end()));
    }
}

TEST_CASE("TexturePixelOps: NaN and +/-Inf in pixels, scale, and bias sanitize to 100% finite outputs",
          "[render][texture][pixel_ops][cpu]") {
    const float qNan = std::numeric_limits<float>::quiet_NaN();
    const float pInf = std::numeric_limits<float>::infinity();
    const float nInf = -std::numeric_limits<float>::infinity();
    constexpr uint16_t kHalfNan = 0x7E00u;
    constexpr uint16_t kHalfPosInf = 0x7C00u;
    constexpr uint16_t kHalfNegInf = 0xFC00u;

    SECTION("Rgba8Unorm & Rgba8Srgb with non-finite valueScale/valueBias (no fp->uint8 UB)") {
        std::vector<uint8_t> src = makeAsymmetricRgba8(4u, 4u);
        src[0] = 0u; // Ensures 0.0f * Inf -> NaN path is exercised too
        src[1] = 0u;
        src[2] = 0u;
        src[3] = 128u;

        PixelTransformParams poison{};
        poison.valueScale = {qNan, pInf, nInf, 1.0f};
        poison.valueBias = {0.5f, 0.0f, 0.0f, qNan};

        for (bool isSrgb : {false, true}) {
            for (uint32_t skip : {0u, 1u}) {
                const auto res = prepareRgba8Pixels(src, 4u, 4u, isSrgb, skip, poison);
                REQUIRE(res.valid());
                for (size_t i = 0; i < res.active().size(); ++i) {
                    REQUIRE(res.active()[i] == 0u);
                }
            }
        }

        // Mixed finite + non-finite channels: finite channel retains exact value while poisoned channels sanitize to 0
        PixelTransformParams mixed{};
        mixed.valueScale = {qNan, 1.0f, pInf, 0.5f};
        mixed.valueBias = {0.0f, 0.25f, 0.0f, 0.0f};
        const std::vector<uint8_t> onePx = {100u, 102u, 200u, 200u};
        const auto mixedRes = prepareRgba8Pixels(onePx, 1u, 1u, false, 0u, mixed);
        REQUIRE(mixedRes.valid());
        REQUIRE(mixedRes.active()[0] == 0u);
        REQUIRE(mixedRes.active()[1] == 166u); // (102/255 + 0.25) * 255 = 165.75 -> 166
        REQUIRE(mixedRes.active()[2] == 0u);
        REQUIRE(mixedRes.active()[3] == 100u);
    }

    SECTION("Rgba16F & R16F with NaN/+Inf/-Inf in pixels and in scale/bias") {
        std::vector<uint16_t> rgba16(4u * 4u * 4u, glm::packHalf1x16(0.5f));
        rgba16[0] = kHalfNan;
        rgba16[1] = kHalfPosInf;
        rgba16[2] = kHalfNegInf;
        rgba16[3] = glm::packHalf1x16(0.75f);
        rgba16[4] = kHalfPosInf; // Will hit Inf * 0.0f = NaN

        std::vector<uint16_t> r16(4u * 4u, glm::packHalf1x16(0.5f));
        r16[0] = kHalfNan;
        r16[1] = kHalfPosInf;
        r16[2] = kHalfNegInf;
        r16[3] = glm::packHalf1x16(0.75f);

        PixelTransformParams finiteScaleZero{};
        finiteScaleZero.valueScale = {0.0f, 2.0f, 1.0f, 1.0f};
        finiteScaleZero.valueBias = {0.25f, 0.0f, 0.0f, 0.0f};

        PixelTransformParams poisonParams{};
        poisonParams.valueScale = {qNan, pInf, nInf, 1.0f};
        poisonParams.valueBias = {0.0f, 0.0f, 0.0f, pInf};

        for (bool clampUnit : {false, true}) {
            for (const PixelTransformParams& baseTp : {finiteScaleZero, poisonParams}) {
                PixelTransformParams tp = baseTp;
                tp.clampUnitRange = clampUnit;
                tp.clampNonNegative = !clampUnit;

                for (uint32_t skip : {0u, 1u}) {
                    const auto resRgba = prepareRgba16FPixels(rgba16, 4u, 4u, skip, tp);
                    REQUIRE(resRgba.valid());
                    for (uint16_t hVal : resRgba.active()) {
                        const float f = glm::unpackHalf1x16(hVal);
                        REQUIRE(std::isfinite(f));
                        REQUIRE(f >= 0.0f);
                        if (clampUnit) {
                            REQUIRE(f <= 1.0f);
                        } else {
                            REQUIRE(f <= 65504.0f);
                        }
                    }

                    const auto resScalar = prepareR16FPixels(r16, 4u, 4u, skip, tp);
                    REQUIRE(resScalar.valid());
                    for (uint16_t hVal : resScalar.active()) {
                        const float f = glm::unpackHalf1x16(hVal);
                        REQUIRE(std::isfinite(f));
                        REQUIRE(f >= 0.0f);
                        if (clampUnit) {
                            REQUIRE(f <= 1.0f);
                        } else {
                            REQUIRE(f <= 65504.0f);
                        }
                    }
                }
            }
        }

        // Direct downsamplers on raw NaN/Inf half buffers also produce 100% finite outputs
        uint32_t outW = 0u;
        uint32_t outH = 0u;
        const auto downRgba = downsampleRgbaHalfBox2x2(rgba16, 4u, 4u, outW, outH);
        REQUIRE(outW == 2u);
        REQUIRE(outH == 2u);
        for (uint16_t hVal : downRgba) {
            REQUIRE(std::isfinite(glm::unpackHalf1x16(hVal)));
        }
        REQUIRE(glm::unpackHalf1x16(downRgba[0]) == 0.0f);
        REQUIRE(glm::unpackHalf1x16(downRgba[3]) == Catch::Approx(0.5625f).margin(2e-3f));

        const auto downR = downsampleScalarHalfBox2x2(r16, 4u, 4u, outW, outH);
        REQUIRE(outW == 2u);
        REQUIRE(outH == 2u);
        for (uint16_t hVal : downR) {
            REQUIRE(std::isfinite(glm::unpackHalf1x16(hVal)));
        }
        REQUIRE(glm::unpackHalf1x16(downR[0]) == 0.0f);
    }

    SECTION("Rgba32F & R32F with NaN/+Inf/-Inf in pixels and in scale/bias") {
        std::vector<float> rgba32(4u * 4u * 4u, 0.5f);
        rgba32[0] = qNan;
        rgba32[1] = pInf;
        rgba32[2] = nInf;
        rgba32[3] = 0.75f;
        rgba32[4] = pInf;

        std::vector<float> r32(4u * 4u, 0.5f);
        r32[0] = qNan;
        r32[1] = pInf;
        r32[2] = nInf;
        r32[3] = 0.75f;

        PixelTransformParams finiteScaleZero{};
        finiteScaleZero.valueScale = {0.0f, 2.0f, 1.0f, 1.0f};
        finiteScaleZero.valueBias = {0.25f, 0.0f, 0.0f, 0.0f};

        PixelTransformParams poisonParams{};
        poisonParams.valueScale = {qNan, pInf, nInf, 1.0f};
        poisonParams.valueBias = {0.0f, 0.0f, 0.0f, nInf};

        for (const PixelTransformParams& tp : {finiteScaleZero, poisonParams}) {
            for (uint32_t skip : {0u, 1u}) {
                const auto resRgba = prepareRgba32FPixels(rgba32, 4u, 4u, skip, tp);
                REQUIRE(resRgba.valid());
                for (float f : resRgba.active()) {
                    REQUIRE(std::isfinite(f));
                }

                const auto resScalar = prepareR32FPixels(r32, 4u, 4u, skip, tp);
                REQUIRE(resScalar.valid());
                for (float f : resScalar.active()) {
                    REQUIRE(std::isfinite(f));
                }
            }
        }

        // Exact check on finiteScaleZero with skip=0: poisoned entries -> 0.0f, clean entry exact
        const auto exactRgba = prepareRgba32FPixels(rgba32, 4u, 4u, 0u, finiteScaleZero);
        REQUIRE(exactRgba.active()[0] == 0.0f); // NaN * 0 + 0.25 -> NaN -> 0
        REQUIRE(exactRgba.active()[1] == 0.0f); // +Inf * 2 -> +Inf -> 0
        REQUIRE(exactRgba.active()[2] == 0.0f); // -Inf * 1 -> -Inf -> 0
        REQUIRE(exactRgba.active()[3] == Catch::Approx(0.75f).margin(1e-6f));
        REQUIRE(exactRgba.active()[4] == 0.0f); // +Inf * 0 -> NaN -> 0

        // Direct downsamplers sanitize NaN/Inf to 0.0f
        uint32_t outW = 0u;
        uint32_t outH = 0u;
        const auto downRgba = downsampleRgbaFloat2x2(rgba32, 4u, 4u, outW, outH);
        REQUIRE(outW == 2u);
        REQUIRE(outH == 2u);
        for (float f : downRgba) {
            REQUIRE(std::isfinite(f));
        }
        REQUIRE(downRgba[0] == 0.0f);
        REQUIRE(downRgba[3] == Catch::Approx(0.5625f).margin(1e-6f));

        const auto downR = downsampleScalarFloat2x2(r32, 4u, 4u, outW, outH);
        REQUIRE(outW == 2u);
        REQUIRE(outH == 2u);
        for (float f : downR) {
            REQUIRE(std::isfinite(f));
        }
        REQUIRE(downR[0] == 0.0f);
    }
}

TEST_CASE("TexturePixelOps: generateRgba32FExtraMips produces exact mip chains on even 8x4 and NPOT 5x3",
          "[render][texture][pixel_ops][cpu]") {
    SECTION("Even 8x4 full mip chain (mips 1..3: 4x2, 2x1, 1x1)") {
        const std::vector<float> mip0 = makeAsymmetricRgba32F(8u, 4u);
        const auto extraMips = generateRgba32FExtraMips(mip0, 8u, 4u, 4u);
        REQUIRE(extraMips.size() == 3u);

        std::vector<float> expected = mip0;
        uint32_t curW = 8u;
        uint32_t curH = 4u;
        for (size_t m = 0; m < extraMips.size(); ++m) {
            uint32_t nextW = 0u;
            uint32_t nextH = 0u;
            expected = refBox2x2Float(expected, curW, curH, 4u, nextW, nextH);
            REQUIRE(extraMips[m].size() == expected.size());
            for (size_t i = 0; i < expected.size(); ++i) {
                REQUIRE(extraMips[m][i] == Catch::Approx(expected[i]).margin(1e-5f));
            }
            curW = nextW;
            curH = nextH;
        }
        REQUIRE(curW == 1u);
        REQUIRE(curH == 1u);
    }

    SECTION("NPOT 5x3 mip chain (mips 1..2: 2x1, 1x1) with distinct sentinel edge texels") {
        std::vector<float> mip0 = makeAsymmetricRgba32F(5u, 3u);
        // Set extreme sentinels on row 2 and col 4 so 2x2 box indexing is verified exactly
        for (uint32_t x = 0; x < 5u; ++x) {
            const size_t idx = (2u * 5u + x) * 4u;
            mip0[idx + 0u] = 1000.0f;
            mip0[idx + 1u] = 2000.0f;
            mip0[idx + 2u] = 3000.0f;
            mip0[idx + 3u] = 4000.0f;
        }
        for (uint32_t y = 0; y < 3u; ++y) {
            const size_t idx = (static_cast<size_t>(y) * 5u + 4u) * 4u;
            mip0[idx + 0u] = 5000.0f;
            mip0[idx + 1u] = 6000.0f;
            mip0[idx + 2u] = 7000.0f;
            mip0[idx + 3u] = 8000.0f;
        }

        const auto extraMips = generateRgba32FExtraMips(mip0, 5u, 3u, 3u);
        REQUIRE(extraMips.size() == 2u);
        REQUIRE(extraMips[0].size() == 2u * 1u * 4u);
        REQUIRE(extraMips[1].size() == 1u * 1u * 4u);

        uint32_t w1 = 0u;
        uint32_t h1 = 0u;
        const std::vector<float> refMip1 = refBox2x2Float(mip0, 5u, 3u, 4u, w1, h1);
        REQUIRE(w1 == 2u);
        REQUIRE(h1 == 1u);
        for (size_t i = 0; i < refMip1.size(); ++i) {
            REQUIRE(extraMips[0][i] == Catch::Approx(refMip1[i]).margin(1e-5f));
            REQUIRE(extraMips[0][i] < 100.0f); // Confirms row 2 / col 4 sentinels were not sampled
        }

        uint32_t w2 = 0u;
        uint32_t h2 = 0u;
        const std::vector<float> refMip2 = refBox2x2Float(refMip1, w1, h1, 4u, w2, h2);
        REQUIRE(w2 == 1u);
        REQUIRE(h2 == 1u);
        for (size_t i = 0; i < refMip2.size(); ++i) {
            REQUIRE(extraMips[1][i] == Catch::Approx(refMip2[i]).margin(1e-5f));
        }
    }

    SECTION("Boundary mipLevels and NaN/Inf sanitization inside mip chain") {
        std::vector<float> mip0 = makeAsymmetricRgba32F(4u, 4u);
        REQUIRE(generateRgba32FExtraMips(mip0, 4u, 4u, 0u).empty());
        REQUIRE(generateRgba32FExtraMips(mip0, 4u, 4u, 1u).empty());

        const std::vector<float> onePx = {1.0f, 2.0f, 3.0f, 4.0f};
        REQUIRE(generateRgba32FExtraMips(onePx, 1u, 1u, 4u).empty());

        // Requesting more mipLevels than log2(4)+1=3 stops cleanly at 1x1 (2 extra mips)
        const auto clampedMips = generateRgba32FExtraMips(mip0, 4u, 4u, 10u);
        REQUIRE(clampedMips.size() == 2u);
        REQUIRE(clampedMips[0].size() == 2u * 2u * 4u);
        REQUIRE(clampedMips[1].size() == 1u * 1u * 4u);

        // NaN / Inf in mip0 sanitizes to finite values across generated mips
        mip0[0] = std::numeric_limits<float>::quiet_NaN();
        mip0[1] = std::numeric_limits<float>::infinity();
        const auto sanitizedMips = generateRgba32FExtraMips(mip0, 4u, 4u, 3u);
        REQUIRE(sanitizedMips.size() == 2u);
        for (const auto& level : sanitizedMips) {
            for (float v : level) {
                REQUIRE(std::isfinite(v));
            }
        }
    }
}
