#include "color.hpp"

#include <glm/gtc/color_space.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string_view>

namespace usd_vk {

Color::Color(float r, float g, float b, float a)
    : m_r(r), m_g(g), m_b(b), m_a(a) {}

Color::Color(const glm::vec3& rgb)
    : m_r(rgb.r), m_g(rgb.g), m_b(rgb.b), m_a(1.0f) {}

Color::Color(const glm::vec4& rgba)
    : m_r(rgba.r), m_g(rgba.g), m_b(rgba.b), m_a(rgba.a) {}

Color Color::fromHex(uint32_t hex) {
    const float r = static_cast<float>((hex >> 24) & 0xFFu) / 255.0f;
    const float g = static_cast<float>((hex >> 16) & 0xFFu) / 255.0f;
    const float b = static_cast<float>((hex >> 8) & 0xFFu) / 255.0f;
    const float a = static_cast<float>(hex & 0xFFu) / 255.0f;
    return Color(r, g, b, a);
}

Color Color::fromHex(const std::string& hex) {
    if (hex.empty()) {
        return Color();
    }

    std::string_view sv(hex);
    if (sv.starts_with('#')) {
        sv.remove_prefix(1);
    } else if (sv.starts_with("0x") || sv.starts_with("0X")) {
        sv.remove_prefix(2);
    }

    std::string normalized;
    if (sv.size() == 3 || sv.size() == 4) {
        normalized.reserve(8);
        for (char c : sv) {
            normalized.push_back(c);
            normalized.push_back(c);
        }
        if (sv.size() == 3) {
            normalized += "FF";
        }
    } else if (sv.size() == 6) {
        normalized.reserve(8);
        normalized.append(sv);
        normalized += "FF";
    } else if (sv.size() == 8) {
        normalized.assign(sv);
    } else {
        return Color();
    }

    uint32_t value = 0;
    const char* begin = normalized.data();
    const char* end = begin + normalized.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value, 16);
    if (ec != std::errc{} || ptr != end) {
        return Color();
    }

    return fromHex(value);
}

namespace {

inline float clampUnitSanitized(float v) {
    if (std::isnan(v)) {
        return 0.0f;
    }
    return std::clamp(v, 0.0f, 1.0f);
}

inline float clampNonNegativeFinite(float v) {
    if (!std::isfinite(v) || v < 0.0f) {
        return 0.0f;
    }
    return v;
}

} // namespace

uint32_t Color::toHex() const {
    const uint32_t r = static_cast<uint32_t>(std::round(clampUnitSanitized(m_r) * 255.0f));
    const uint32_t g = static_cast<uint32_t>(std::round(clampUnitSanitized(m_g) * 255.0f));
    const uint32_t b = static_cast<uint32_t>(std::round(clampUnitSanitized(m_b) * 255.0f));
    const uint32_t a = static_cast<uint32_t>(std::round(clampUnitSanitized(m_a) * 255.0f));
    return (r << 24) | (g << 16) | (b << 8) | a;
}

float Color::luminance() const {
    // Rec. 709 luminance coefficients
    return 0.2126f * m_r + 0.7152f * m_g + 0.0722f * m_b;
}

Color Color::toLinear() const {
    const glm::vec3 safeRgb(
        clampNonNegativeFinite(m_r),
        clampNonNegativeFinite(m_g),
        clampNonNegativeFinite(m_b));
    const glm::vec3 linear = glm::convertSRGBToLinear(safeRgb);
    return Color(linear.r, linear.g, linear.b, clampUnitSanitized(m_a));
}

Color Color::toSRGB() const {
    const glm::vec3 safeRgb(
        clampNonNegativeFinite(m_r),
        clampNonNegativeFinite(m_g),
        clampNonNegativeFinite(m_b));
    const glm::vec3 srgb = glm::convertLinearToSRGB(safeRgb);
    return Color(srgb.r, srgb.g, srgb.b, clampUnitSanitized(m_a));
}

Color Color::clamped() const {
    return clamp(*this);
}

Color Color::lerp(const Color& a, const Color& b, float t) {
    return Color(
        a.m_r + (b.m_r - a.m_r) * t,
        a.m_g + (b.m_g - a.m_g) * t,
        a.m_b + (b.m_b - a.m_b) * t,
        a.m_a + (b.m_a - a.m_a) * t
    );
}

Color Color::clamp(const Color& c) {
    return Color(
        clampUnitSanitized(c.m_r),
        clampUnitSanitized(c.m_g),
        clampUnitSanitized(c.m_b),
        clampUnitSanitized(c.m_a)
    );
}

Color Color::gray(float value) {
    return Color(value, value, value);
}

Color Color::red() {
    return Color(1.0f, 0.0f, 0.0f);
}

Color Color::green() {
    return Color(0.0f, 1.0f, 0.0f);
}

Color Color::blue() {
    return Color(0.0f, 0.0f, 1.0f);
}

Color Color::white() {
    return Color(1.0f, 1.0f, 1.0f);
}

Color Color::black() {
    return Color(0.0f, 0.0f, 0.0f);
}

} // namespace usd_vk
