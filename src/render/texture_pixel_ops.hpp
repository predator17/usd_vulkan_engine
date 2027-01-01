#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace usd_vk {

enum class UncompressedPixelFormat : uint8_t {
    Rgba8Srgb = 0,
    Rgba8Unorm = 1,
    Rgba16F = 2,
    Rgba32F = 3,
    R16F = 4,
    R32F = 5,
};

template <UncompressedPixelFormat Fmt> struct PixelFormatTraits;

template <> struct PixelFormatTraits<UncompressedPixelFormat::Rgba8Srgb> {
    using Scalar = uint8_t;
    static constexpr size_t kChannels = 4u;
    static constexpr bool kIsHDR = false;
    static constexpr bool kIsSRGB = true;
};

template <> struct PixelFormatTraits<UncompressedPixelFormat::Rgba8Unorm> {
    using Scalar = uint8_t;
    static constexpr size_t kChannels = 4u;
    static constexpr bool kIsHDR = false;
    static constexpr bool kIsSRGB = false;
};

template <> struct PixelFormatTraits<UncompressedPixelFormat::Rgba16F> {
    using Scalar = uint16_t;
    static constexpr size_t kChannels = 4u;
    static constexpr bool kIsHDR = true;
    static constexpr bool kIsSRGB = false;
};

template <> struct PixelFormatTraits<UncompressedPixelFormat::Rgba32F> {
    using Scalar = float;
    static constexpr size_t kChannels = 4u;
    static constexpr bool kIsHDR = true;
    static constexpr bool kIsSRGB = false;
};

template <> struct PixelFormatTraits<UncompressedPixelFormat::R16F> {
    using Scalar = uint16_t;
    static constexpr size_t kChannels = 1u;
    static constexpr bool kIsHDR = true;
    static constexpr bool kIsSRGB = false;
};

template <> struct PixelFormatTraits<UncompressedPixelFormat::R32F> {
    using Scalar = float;
    static constexpr size_t kChannels = 1u;
    static constexpr bool kIsHDR = true;
    static constexpr bool kIsSRGB = false;
};

template <UncompressedPixelFormat Fmt> using PixelScalar_t = typename PixelFormatTraits<Fmt>::Scalar;

struct PixelTransformParams {
    bool isNormalMap = false;
    bool clampNonNegative = false;
    bool clampUnitRange = false;
    std::array<float, 4> valueScale = {1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> valueBias = {0.0f, 0.0f, 0.0f, 0.0f};

    [[nodiscard]] constexpr bool hasValueTransform() const noexcept {
        return valueScale[0] != 1.0f || valueScale[1] != 1.0f || valueScale[2] != 1.0f || valueScale[3] != 1.0f ||
               valueBias[0] != 0.0f || valueBias[1] != 0.0f || valueBias[2] != 0.0f || valueBias[3] != 0.0f;
    }
};

/**
 * @brief Overflow-safe element count calculation for 2D pixel buffers.
 *
 * Returns `width * height * channels` iff `width > 0`, `height > 0`, `channels > 0`, `scalarBytes > 0`,
 * and total byte count (`width * height * channels * scalarBytes`) fits strictly within `PTRDIFF_MAX`
 * (the maximum contiguous object/span size in C++). Returns `std::nullopt` otherwise.
 */
[[nodiscard]] constexpr std::optional<size_t> checkedPixelElementCount(uint32_t width, uint32_t height, size_t channels,
                                                                       size_t scalarBytes = 1u) noexcept {
    if (width == 0u || height == 0u || channels == 0u || scalarBytes == 0u) {
        return std::nullopt;
    }
    constexpr uint64_t kMaxBytes = static_cast<uint64_t>(std::numeric_limits<std::ptrdiff_t>::max());
    const uint64_t channels64 = static_cast<uint64_t>(channels);
    const uint64_t scalarBytes64 = static_cast<uint64_t>(scalarBytes);
    if (channels64 > kMaxBytes / scalarBytes64) {
        return std::nullopt;
    }
    const uint64_t bytesPerPixel = channels64 * scalarBytes64;
    const uint64_t pixels = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (pixels > kMaxBytes / bytesPerPixel) {
        return std::nullopt;
    }
    return static_cast<size_t>(pixels * channels64);
}

template <UncompressedPixelFormat Fmt>
[[nodiscard]] constexpr std::optional<size_t> checkedFormatElementCount(uint32_t width, uint32_t height) noexcept {
    return checkedPixelElementCount(width, height, PixelFormatTraits<Fmt>::kChannels, sizeof(PixelScalar_t<Fmt>));
}

/**
 * @brief Non-self-referential zero-copy result container for prepared CPU pixel data.
 *
 * When neither value transformation nor top-mip downsampling occurs, `owned` remains empty and
 * `active()` borrows `source` with zero allocation/copy. The caller must keep the underlying
 * `source` storage alive for as long as `PreparedPixels<T>` is read.
 */
template <typename T> struct PreparedPixels {
    std::span<const T> source;
    std::vector<T> owned;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t actualSkippedMips = 0u;

    [[nodiscard]] bool valid() const noexcept { return width > 0u && height > 0u && !active().empty(); }

    [[nodiscard]] std::span<const T> active() const noexcept {
        return owned.empty() ? source : std::span<const T>{owned};
    }
};

/**
 * @brief Vertically flip a typed 2D pixel buffer in place (no-op on invalid/overflowing/height<2 inputs).
 */
template <typename T> void flipImageRowsInPlace(std::span<T> pixels, uint32_t width, uint32_t height, size_t channels) {
    if (height < 2u) {
        return;
    }
    const auto expectedElems = checkedPixelElementCount(width, height, channels, sizeof(T));
    if (!expectedElems || pixels.size() != *expectedElems) {
        return;
    }
    const size_t rowElems = static_cast<size_t>(width) * channels;
    for (uint32_t y = 0; y < height / 2u; ++y) {
        const size_t topOff = static_cast<size_t>(y) * rowElems;
        const size_t botOff = static_cast<size_t>(height - 1u - y) * rowElems;
        std::swap_ranges(pixels.begin() + static_cast<std::ptrdiff_t>(topOff),
                         pixels.begin() + static_cast<std::ptrdiff_t>(topOff + rowElems),
                         pixels.begin() + static_cast<std::ptrdiff_t>(botOff));
    }
}

// ============================================================================
// Pure-CPU Span-Based 2x2 Box Downsamplers (fail closed on invalid dims/sizes)
// ============================================================================

[[nodiscard]] std::vector<uint8_t> downsampleRgba8Box2x2(std::span<const uint8_t> src, uint32_t srcW, uint32_t srcH,
                                                         uint32_t& outW, uint32_t& outH);

[[nodiscard]] std::vector<uint8_t> downsampleNormalRgba8Box2x2(std::span<const uint8_t> src, uint32_t srcW,
                                                               uint32_t srcH, uint32_t& outW, uint32_t& outH);

[[nodiscard]] std::vector<uint16_t> downsampleRgbaHalfBox2x2(std::span<const uint16_t> src, uint32_t srcW,
                                                             uint32_t srcH, uint32_t& outW, uint32_t& outH);

[[nodiscard]] std::vector<float> downsampleRgbaFloat2x2(std::span<const float> src, uint32_t srcW, uint32_t srcH,
                                                        uint32_t& outW, uint32_t& outH);

[[nodiscard]] std::vector<float> downsampleNormalRgbaFloat2x2(std::span<const float> src, uint32_t srcW, uint32_t srcH,
                                                              uint32_t& outW, uint32_t& outH);

[[nodiscard]] std::vector<float> downsampleScalarFloat2x2(std::span<const float> src, uint32_t srcW, uint32_t srcH,
                                                          uint32_t& outW, uint32_t& outH);

[[nodiscard]] std::vector<uint16_t> downsampleScalarHalfBox2x2(std::span<const uint16_t> src, uint32_t srcW,
                                                               uint32_t srcH, uint32_t& outW, uint32_t& outH);

// ============================================================================
// Pure-CPU Per-Format Pixel Preparation Pipelines (Zero-Copy Fast Path)
// ============================================================================

[[nodiscard]] PreparedPixels<uint8_t> prepareRgba8Pixels(std::span<const uint8_t> pixels, uint32_t width,
                                                         uint32_t height, bool isSRGB, uint32_t extraSkipMips,
                                                         const PixelTransformParams& params);

[[nodiscard]] PreparedPixels<uint16_t> prepareRgba16FPixels(std::span<const uint16_t> pixels, uint32_t width,
                                                            uint32_t height, uint32_t extraSkipMips,
                                                            const PixelTransformParams& params);

[[nodiscard]] PreparedPixels<float> prepareRgba32FPixels(std::span<const float> pixels, uint32_t width, uint32_t height,
                                                         uint32_t extraSkipMips, const PixelTransformParams& params);

[[nodiscard]] PreparedPixels<uint16_t> prepareR16FPixels(std::span<const uint16_t> pixels, uint32_t width,
                                                         uint32_t height, uint32_t extraSkipMips,
                                                         const PixelTransformParams& params);

[[nodiscard]] PreparedPixels<float> prepareR32FPixels(std::span<const float> pixels, uint32_t width, uint32_t height,
                                                      uint32_t extraSkipMips, const PixelTransformParams& params);

/**
 * @brief Generate CPU mip levels `1 .. mipLevels - 1` for RGBA32F fallback uploads (mip 0 remains borrowed).
 */
[[nodiscard]] std::vector<std::vector<float>> generateRgba32FExtraMips(std::span<const float> mip0, uint32_t width,
                                                                       uint32_t height, uint32_t mipLevels);

} // namespace usd_vk
