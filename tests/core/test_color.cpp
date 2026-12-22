#include <catch2/catch_all.hpp>

#include <core/color.hpp>

#include <cmath>
#include <limits>

using Catch::Approx;
using namespace usd_vk;

TEST_CASE("Color: Default construction", "[core][color]") {
    Color color;

    SECTION("Default is opaque black") {
        REQUIRE(color.getR() == 0.0f);
        REQUIRE(color.getG() == 0.0f);
        REQUIRE(color.getB() == 0.0f);
        REQUIRE(color.getA() == 1.0f);
    }

    SECTION("toRGB and toRGBA match defaults") {
        REQUIRE(color.toRGB() == glm::vec3(0.0f));
        REQUIRE(color.toRGBA() == glm::vec4(0.0f, 0.0f, 0.0f, 1.0f));
    }
}

TEST_CASE("Color: RGB and RGBA construction", "[core][color]") {
    SECTION("RGB defaults alpha to 1.0") {
        Color color(0.5f, 0.75f, 1.0f);
        REQUIRE(color.getR() == 0.5f);
        REQUIRE(color.getG() == 0.75f);
        REQUIRE(color.getB() == 1.0f);
        REQUIRE(color.getA() == 1.0f);
    }

    SECTION("RGBA preserves all channels") {
        Color color(0.2f, 0.4f, 0.6f, 0.8f);
        REQUIRE(color.getR() == 0.2f);
        REQUIRE(color.getG() == 0.4f);
        REQUIRE(color.getB() == 0.6f);
        REQUIRE(color.getA() == 0.8f);
    }

    SECTION("HDR linear radiance values are NOT clamped on construction") {
        Color emissive(15.0f, 8.5f, 2.25f, 1.0f);
        REQUIRE(emissive.getR() == Approx(15.0f));
        REQUIRE(emissive.getG() == Approx(8.5f));
        REQUIRE(emissive.getB() == Approx(2.25f));

        Color vecHdr(glm::vec3(120.0f, 0.0f, 45.0f));
        REQUIRE(vecHdr.getR() == Approx(120.0f));
        REQUIRE(vecHdr.getB() == Approx(45.0f));
    }
}

TEST_CASE("Color: Grayscale construction", "[core][color]") {
    Color color = Color::gray(0.5f);

    REQUIRE(color.getR() == 0.5f);
    REQUIRE(color.getG() == 0.5f);
    REQUIRE(color.getB() == 0.5f);
    REQUIRE(color.getA() == 1.0f);
}

TEST_CASE("Color: From hex uint32_t", "[core][color]") {
    SECTION("Opaque red") {
        Color color = Color::fromHex(0xFF0000FF);
        REQUIRE(color.getR() == Approx(1.0f));
        REQUIRE(color.getG() == Approx(0.0f));
        REQUIRE(color.getB() == Approx(0.0f));
        REQUIRE(color.getA() == Approx(1.0f));
    }

    SECTION("Opaque green") {
        Color color = Color::fromHex(0x00FF00FF);
        REQUIRE(color.getR() == Approx(0.0f));
        REQUIRE(color.getG() == Approx(1.0f));
        REQUIRE(color.getB() == Approx(0.0f));
        REQUIRE(color.getA() == Approx(1.0f));
    }

    SECTION("Opaque blue") {
        Color color = Color::fromHex(0x0000FFFF);
        REQUIRE(color.getR() == Approx(0.0f));
        REQUIRE(color.getG() == Approx(0.0f));
        REQUIRE(color.getB() == Approx(1.0f));
        REQUIRE(color.getA() == Approx(1.0f));
    }

    SECTION("Semi-transparent white") {
        Color color = Color::fromHex(0xFFFFFF80);
        REQUIRE(color.getR() == Approx(1.0f));
        REQUIRE(color.getG() == Approx(1.0f));
        REQUIRE(color.getB() == Approx(1.0f));
        REQUIRE(color.getA() == Approx(0.5f).margin(0.01f));
    }

    SECTION("Black") {
        Color color = Color::fromHex(0x000000FF);
        REQUIRE(color.getR() == Approx(0.0f));
        REQUIRE(color.getG() == Approx(0.0f));
        REQUIRE(color.getB() == Approx(0.0f));
        REQUIRE(color.getA() == Approx(1.0f));
    }

    SECTION("Gray") {
        Color color = Color::fromHex(0x808080FF);
        REQUIRE(color.getR() == Approx(0.5f).margin(0.01f));
        REQUIRE(color.getG() == Approx(0.5f).margin(0.01f));
        REQUIRE(color.getB() == Approx(0.5f).margin(0.01f));
        REQUIRE(color.getA() == Approx(1.0f));
    }

    SECTION("Yellow") {
        Color color = Color::fromHex(0xFFFF00FF);
        REQUIRE(color.getR() == Approx(1.0f));
        REQUIRE(color.getG() == Approx(1.0f));
        REQUIRE(color.getB() == Approx(0.0f));
        REQUIRE(color.getA() == Approx(1.0f));
    }
}

TEST_CASE("Color: From hex string", "[core][color]") {
    SECTION("With # prefix, 6 digits") {
        Color color = Color::fromHex("#FF0000");
        REQUIRE(color.getR() == Approx(1.0f));
        REQUIRE(color.getG() == Approx(0.0f));
        REQUIRE(color.getB() == Approx(0.0f));
        REQUIRE(color.getA() == Approx(1.0f));
    }

    SECTION("Without # prefix, 6 digits") {
        Color color = Color::fromHex("00FF00");
        REQUIRE(color.getR() == Approx(0.0f));
        REQUIRE(color.getG() == Approx(1.0f));
        REQUIRE(color.getB() == Approx(0.0f));
        REQUIRE(color.getA() == Approx(1.0f));
    }

    SECTION("With # prefix, 8 digits with alpha") {
        Color color = Color::fromHex("#FF000080");
        REQUIRE(color.getR() == Approx(1.0f));
        REQUIRE(color.getG() == Approx(0.0f));
        REQUIRE(color.getB() == Approx(0.0f));
        REQUIRE(color.getA() == Approx(0.5f).margin(0.01f));
    }

    SECTION("With 0x prefix") {
        Color color = Color::fromHex("0x0000FFFF");
        REQUIRE(color.getR() == Approx(0.0f));
        REQUIRE(color.getG() == Approx(0.0f));
        REQUIRE(color.getB() == Approx(1.0f));
        REQUIRE(color.getA() == Approx(1.0f));
    }

    SECTION("3-digit and 4-digit shorthand") {
        Color rgb = Color::fromHex("#F0F");
        REQUIRE(rgb.getR() == Approx(1.0f));
        REQUIRE(rgb.getG() == Approx(0.0f));
        REQUIRE(rgb.getB() == Approx(1.0f));
        REQUIRE(rgb.getA() == Approx(1.0f));

        Color rgba = Color::fromHex("#F0F0");
        REQUIRE(rgba.getR() == Approx(1.0f));
        REQUIRE(rgba.getA() == Approx(0.0f));
    }

    SECTION("Invalid hex strings fall back cleanly to default black") {
        for (const char* bad : {"", "#", "#12", "#12345", "#1234567", "#GGGGGG", "#FF00ZZ"}) {
            Color color = Color::fromHex(std::string(bad));
            REQUIRE(color.getR() == 0.0f);
            REQUIRE(color.getG() == 0.0f);
            REQUIRE(color.getB() == 0.0f);
            REQUIRE(color.getA() == 1.0f);
        }
    }
}

TEST_CASE("Color: To hex", "[core][color]") {
    REQUIRE(Color(1.0f, 0.0f, 0.0f, 1.0f).toHex() == 0xFF0000FF);
    REQUIRE(Color(0.0f, 1.0f, 0.0f, 1.0f).toHex() == 0x00FF00FF);
    REQUIRE(Color(0.0f, 0.0f, 1.0f, 1.0f).toHex() == 0x0000FFFF);
    REQUIRE(Color(1.0f, 1.0f, 1.0f, 1.0f).toHex() == 0xFFFFFFFF);
    REQUIRE(Color(0.0f, 0.0f, 0.0f, 1.0f).toHex() == 0x000000FF);
    REQUIRE(Color(1.0f, 0.0f, 0.0f, 0.5f).toHex() == 0xFF000080);

    // HDR values clamp cleanly when serialized to 8-bit hex
    REQUIRE(Color(5.0f, -1.0f, 0.0f, 2.0f).toHex() == 0xFF0000FF);

    // Non-finite channels (NaN / +-Inf) must never invoke float->uint UB
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    const float infVal = std::numeric_limits<float>::infinity();
    REQUIRE(Color(nanVal, infVal, -infVal, nanVal).toHex() == 0x00FF0000);
}

TEST_CASE("Color: Luminance (Rec. 709)", "[core][color]") {
    REQUIRE(Color(0.0f, 0.0f, 0.0f).luminance() == Approx(0.0f));
    REQUIRE(Color(1.0f, 1.0f, 1.0f).luminance() == Approx(1.0f));
    REQUIRE(Color(1.0f, 0.0f, 0.0f).luminance() == Approx(0.2126f));
    REQUIRE(Color(0.0f, 1.0f, 0.0f).luminance() == Approx(0.7152f));
    REQUIRE(Color(0.0f, 0.0f, 1.0f).luminance() == Approx(0.0722f));
    REQUIRE(Color(10.0f, 10.0f, 10.0f).luminance() == Approx(10.0f));
}

TEST_CASE("Color: Linear to sRGB and sRGB to linear conversion", "[core][color]") {
    SECTION("Zero and one endpoints") {
        Color z = Color(0.0f, 0.0f, 0.0f).toSRGB();
        REQUIRE(z.getR() == Approx(0.0f));
        Color o = Color(1.0f, 1.0f, 1.0f).toSRGB();
        REQUIRE(o.getR() == Approx(1.0f));
    }

    SECTION("Middle gray round-trip") {
        Color linear(0.5f, 0.5f, 0.5f, 0.75f);
        Color srgb = linear.toSRGB();
        REQUIRE(srgb.getR() == Approx(0.7354f).margin(0.01f));
        REQUIRE(srgb.getA() == Approx(0.75f));

        Color back = srgb.toLinear();
        REQUIRE(back.getR() == Approx(0.5f).margin(0.01f));
        REQUIRE(back.getA() == Approx(0.75f));
    }

    SECTION("Linear toe segment (<= 0.0031308) and sRGB toe (<= 0.04045)") {
        const float linToe = 0.002f;
        const Color srgbToe = Color(linToe, linToe, linToe, 0.5f).toSRGB();
        REQUIRE(srgbToe.getR() == Approx(linToe * 12.92f).margin(1e-4f));
        REQUIRE(srgbToe.getA() == Approx(0.5f));

        const Color roundTrip = srgbToe.toLinear();
        REQUIRE(roundTrip.getR() == Approx(linToe).margin(1e-5f));

        const Color darkLinear = Color(0.02f, 0.02f, 0.02f).toLinear();
        REQUIRE(darkLinear.getR() == Approx(0.02f / 12.92f).margin(1e-5f));
    }

    SECTION("Non-finite and negative inputs sanitize cleanly") {
        const float nanVal = std::numeric_limits<float>::quiet_NaN();
        const float infVal = std::numeric_limits<float>::infinity();
        const Color bad(nanVal, -0.5f, infVal, nanVal);

        const Color srgb = bad.toSRGB();
        REQUIRE(std::isfinite(srgb.getR()));
        REQUIRE(std::isfinite(srgb.getG()));
        REQUIRE(std::isfinite(srgb.getB()));
        REQUIRE(std::isfinite(srgb.getA()));
        REQUIRE(srgb.getR() == 0.0f);
        REQUIRE(srgb.getG() == 0.0f);
        REQUIRE(srgb.getB() == 0.0f);
        REQUIRE(srgb.getA() == 0.0f);

        const Color lin = bad.toLinear();
        REQUIRE(lin.getR() == 0.0f);
        REQUIRE(lin.getG() == 0.0f);
        REQUIRE(lin.getB() == 0.0f);
        REQUIRE(lin.getA() == 0.0f);

        const Color clamped = bad.clamped();
        REQUIRE(clamped.getR() == 0.0f);
        REQUIRE(clamped.getG() == 0.0f);
        REQUIRE(clamped.getB() == 1.0f);
        REQUIRE(clamped.getA() == 0.0f);
    }
}

TEST_CASE("Color: Lerp (linear interpolation)", "[core][color]") {
    Color c1(1.0f, 0.0f, 0.0f, 1.0f);
    Color c2(0.0f, 1.0f, 0.0f, 0.0f);

    SECTION("Endpoints and midpoint") {
        Color r0 = Color::lerp(c1, c2, 0.0f);
        REQUIRE(r0.getR() == Approx(1.0f));
        REQUIRE(r0.getG() == Approx(0.0f));

        Color r1 = Color::lerp(c1, c2, 1.0f);
        REQUIRE(r1.getR() == Approx(0.0f));
        REQUIRE(r1.getG() == Approx(1.0f));

        Color mid = Color::lerp(c1, c2, 0.5f);
        REQUIRE(mid.getR() == Approx(0.5f));
        REQUIRE(mid.getG() == Approx(0.5f));
        REQUIRE(mid.getA() == Approx(0.5f));
    }

    SECTION("Lerp extrapolates unclamped for HDR values") {
        Color black(0.0f, 0.0f, 0.0f);
        Color white(1.0f, 1.0f, 1.0f);
        Color result = Color::lerp(black, white, 2.0f);
        REQUIRE(result.getR() == Approx(2.0f));
        REQUIRE(result.getG() == Approx(2.0f));
        REQUIRE(result.getB() == Approx(2.0f));
    }
}

TEST_CASE("Color: Explicit clamping via clamped() and Color::clamp()", "[core][color]") {
    Color hdr(-0.5f, 2.5f, 0.5f, 1.5f);

    SECTION("Constructor preserves raw values") {
        REQUIRE(hdr.getR() == Approx(-0.5f));
        REQUIRE(hdr.getG() == Approx(2.5f));
        REQUIRE(hdr.getB() == Approx(0.5f));
        REQUIRE(hdr.getA() == Approx(1.5f));
    }

    SECTION("clamped() clamps all channels to [0, 1]") {
        Color c = hdr.clamped();
        REQUIRE(c.getR() == Approx(0.0f));
        REQUIRE(c.getG() == Approx(1.0f));
        REQUIRE(c.getB() == Approx(0.5f));
        REQUIRE(c.getA() == Approx(1.0f));
    }

    SECTION("Color::clamp() matches clamped()") {
        Color c = Color::clamp(hdr);
        REQUIRE(c.getR() == Approx(0.0f));
        REQUIRE(c.getG() == Approx(1.0f));
        REQUIRE(c.getB() == Approx(0.5f));
        REQUIRE(c.getA() == Approx(1.0f));
    }
}

TEST_CASE("Color: Named colors", "[core][color]") {
    REQUIRE(Color::red().toRGB() == glm::vec3(1.0f, 0.0f, 0.0f));
    REQUIRE(Color::green().toRGB() == glm::vec3(0.0f, 1.0f, 0.0f));
    REQUIRE(Color::blue().toRGB() == glm::vec3(0.0f, 0.0f, 1.0f));
    REQUIRE(Color::white().toRGB() == glm::vec3(1.0f, 1.0f, 1.0f));
    REQUIRE(Color::black().toRGB() == glm::vec3(0.0f, 0.0f, 0.0f));
}
