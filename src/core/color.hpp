#pragma once

#include <glm/glm.hpp>

#include <cstdint>
#include <string>

namespace usd_vk {

/**
 * @brief Linear / HDR RGBA color supporting unclamped emissive and radiance values.
 */
class Color {
public:
    Color() = default;
    Color(float r, float g, float b, float a = 1.0f);
    explicit Color(const glm::vec3& rgb);
    explicit Color(const glm::vec4& rgba);

    [[nodiscard]] static Color fromHex(uint32_t hex);
    [[nodiscard]] static Color fromHex(const std::string& hex);
    [[nodiscard]] static Color gray(float value);
    [[nodiscard]] static Color red();
    [[nodiscard]] static Color green();
    [[nodiscard]] static Color blue();
    [[nodiscard]] static Color white();
    [[nodiscard]] static Color black();

    [[nodiscard]] glm::vec3 toRGB() const noexcept { return glm::vec3(m_r, m_g, m_b); }
    [[nodiscard]] glm::vec4 toRGBA() const noexcept { return glm::vec4(m_r, m_g, m_b, m_a); }
    [[nodiscard]] uint32_t toHex() const;

    [[nodiscard]] float getR() const noexcept { return m_r; }
    [[nodiscard]] float getG() const noexcept { return m_g; }
    [[nodiscard]] float getB() const noexcept { return m_b; }
    [[nodiscard]] float getA() const noexcept { return m_a; }

    [[nodiscard]] float luminance() const;
    [[nodiscard]] Color toLinear() const;
    [[nodiscard]] Color toSRGB() const;
    [[nodiscard]] Color clamped() const;

    [[nodiscard]] static Color lerp(const Color& a, const Color& b, float t);
    [[nodiscard]] static Color clamp(const Color& c);

    friend Color operator+(const Color& a, const Color& b);
    friend Color operator*(const Color& c, float s);

private:
    float m_r = 0.0f;
    float m_g = 0.0f;
    float m_b = 0.0f;
    float m_a = 1.0f;
};

inline Color operator+(const Color& a, const Color& b) {
    return Color(a.m_r + b.m_r, a.m_g + b.m_g, a.m_b + b.m_b, a.m_a + b.m_a);
}

inline Color operator*(const Color& c, float s) {
    return Color(c.m_r * s, c.m_g * s, c.m_b * s, c.m_a * s);
}

} // namespace usd_vk
