#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "camera/camera.hpp"

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>

#include <cmath>
#include <limits>

using Catch::Approx;
using usd_vk::Camera;

namespace {

bool isFiniteMatrix(const glm::mat4& m) {
    for (int col = 0; col < 4; ++col) {
        for (int row = 0; row < 4; ++row) {
            if (!std::isfinite(m[col][row])) {
                return false;
            }
        }
    }
    return true;
}

glm::vec2 projectWorldToScreen(const Camera& cam,
                               const glm::vec3& worldPt,
                               float width,
                               float height,
                               float fovY,
                               float nearPlane = 0.05f,
                               float farPlane  = 1000.0f) {
    const glm::mat4 vp = cam.getProjectionMatrix(width / height, fovY, nearPlane, farPlane) *
                         cam.getViewMatrix();
    const glm::vec4 clip = vp * glm::vec4(worldPt, 1.0f);
    const glm::vec3 ndc  = glm::vec3(clip) / clip.w;
    return glm::vec2((ndc.x * 0.5f + 0.5f) * width,
                     (ndc.y * 0.5f + 0.5f) * height);
}

} // namespace

TEST_CASE("Camera: Default construction, spherical sync & orthonormal basis", "[core][camera]") {
    Camera cam;

    REQUIRE(cam.getTarget() == glm::vec3(0.0f));
    REQUIRE(cam.getUp() == glm::vec3(0.0f, 1.0f, 0.0f));
    REQUIRE(cam.getRadius() == Approx(3.5f).margin(1e-5f));
    REQUIRE(cam.getAzimuth() == Approx(glm::radians(45.0f)).margin(1e-5f));
    REQUIRE(cam.getElevation() == Approx(glm::radians(30.0f)).margin(1e-5f));
    REQUIRE(glm::length(cam.getPosition() - cam.getTarget()) == Approx(cam.getRadius()).margin(1e-5f));

    // Orthonormal right-handed camera basis
    const glm::vec3 f = cam.getForward();
    const glm::vec3 r = cam.getRight();
    const glm::vec3 u = cam.getCameraUp();
    REQUIRE(glm::length(f) == Approx(1.0f).margin(1e-5f));
    REQUIRE(glm::length(r) == Approx(1.0f).margin(1e-5f));
    REQUIRE(glm::length(u) == Approx(1.0f).margin(1e-5f));
    REQUIRE(glm::dot(f, r) == Approx(0.0f).margin(1e-5f));
    REQUIRE(glm::dot(f, u) == Approx(0.0f).margin(1e-5f));
    REQUIRE(glm::dot(r, u) == Approx(0.0f).margin(1e-5f));

    REQUIRE(isFiniteMatrix(cam.getViewMatrix()));
    REQUIRE(isFiniteMatrix(cam.getProjectionMatrix()));
}

TEST_CASE("Camera: Maya tumble sign conventions, 360-deg wrap & pole clamping", "[core][camera][maya]") {
    Camera cam;
    cam.setViewportSize(1280u, 720u);
    cam.setFromPose(glm::vec3(0.0f, 0.0f, 5.0f), glm::vec3(0.0f, 0.0f, 0.0f));

    const glm::vec3 frontPt(0.0f, 0.0f, 1.0f);
    const glm::vec2 basePx = projectWorldToScreen(cam, frontPt, 1280.0f, 720.0f, 45.0f);
    REQUIRE(basePx.x == Approx(640.0f).margin(1e-2f));
    REQUIRE(basePx.y == Approx(360.0f).margin(1e-2f));

    SECTION("Drag right (dx > 0) decreases azimuth & rotates object front RIGHT on screen") {
        Camera c = cam;
        const float az0 = c.getAzimuth();
        c.tumble(+100.0f, 0.0f);
        REQUIRE(c.getAzimuth() == Approx(az0 - 100.0f * Camera::kDefaultTumbleSensitivity).margin(1e-5f));
        REQUIRE(c.getPosition().x < 0.0f);
        const glm::vec2 px = projectWorldToScreen(c, frontPt, 1280.0f, 720.0f, 45.0f);
        REQUIRE(px.x > basePx.x + 20.0f);
    }

    SECTION("Drag left (dx < 0) increases azimuth & rotates object front LEFT on screen") {
        Camera c = cam;
        const float az0 = c.getAzimuth();
        c.tumble(-100.0f, 0.0f);
        REQUIRE(c.getAzimuth() == Approx(az0 + 100.0f * Camera::kDefaultTumbleSensitivity).margin(1e-5f));
        REQUIRE(c.getPosition().x > 0.0f);
        const glm::vec2 px = projectWorldToScreen(c, frontPt, 1280.0f, 720.0f, 45.0f);
        REQUIRE(px.x < basePx.x - 20.0f);
    }

    SECTION("Drag down (dy > 0) increases elevation & tilts object front DOWN on screen") {
        Camera c = cam;
        const float el0 = c.getElevation();
        c.tumble(0.0f, +100.0f);
        REQUIRE(c.getElevation() == Approx(el0 + 100.0f * Camera::kDefaultTumbleSensitivity).margin(1e-5f));
        REQUIRE(c.getPosition().y > 0.0f);
        const glm::vec2 px = projectWorldToScreen(c, frontPt, 1280.0f, 720.0f, 45.0f);
        REQUIRE(px.y > basePx.y + 20.0f);
    }

    SECTION("Drag up (dy < 0) decreases elevation & tilts object front UP on screen") {
        Camera c = cam;
        const float el0 = c.getElevation();
        c.tumble(0.0f, -100.0f);
        REQUIRE(c.getElevation() == Approx(el0 - 100.0f * Camera::kDefaultTumbleSensitivity).margin(1e-5f));
        REQUIRE(c.getPosition().y < 0.0f);
        const glm::vec2 px = projectWorldToScreen(c, frontPt, 1280.0f, 720.0f, 45.0f);
        REQUIRE(px.y < basePx.y - 20.0f);
    }

    SECTION("Full 360-degree horizontal tumble returns smoothly to initial position") {
        Camera c = cam;
        const glm::vec3 startPos = c.getPosition();
        const float fullTurnPx   = glm::two_pi<float>() / Camera::kDefaultTumbleSensitivity;
        constexpr int steps      = 36;
        for (int i = 0; i < steps; ++i) {
            c.tumble(fullTurnPx / static_cast<float>(steps), 0.0f);
        }
        REQUIRE(c.getPosition().x == Approx(startPos.x).margin(1e-3f));
        REQUIRE(c.getPosition().y == Approx(startPos.y).margin(1e-3f));
        REQUIRE(c.getPosition().z == Approx(startPos.z).margin(1e-3f));
        REQUIRE(isFiniteMatrix(c.getViewMatrix()));
    }

    SECTION("Elevation clamps strictly to [-89.5 deg, +89.5 deg] without gimbal lock") {
        Camera c = cam;
        const float maxRad = glm::radians(Camera::kMaxElevationDegrees);

        c.tumble(0.0f, +1.0e6f);
        REQUIRE(c.getElevation() == Approx(maxRad).margin(1e-5f));
        REQUIRE(isFiniteMatrix(c.getViewMatrix()));

        c.tumble(0.0f, -2.0e6f);
        REQUIRE(c.getElevation() == Approx(-maxRad).margin(1e-5f));
        REQUIRE(isFiniteMatrix(c.getViewMatrix()));

        c.setElevation(glm::half_pi<float>());
        REQUIRE(c.getElevation() == Approx(maxRad).margin(1e-5f));
    }
}

TEST_CASE("Camera: Maya 1:1 track/pan scaling across distance and FOV", "[core][camera][maya]") {
    constexpr float vpW = 1280.0f;
    constexpr float vpH = 720.0f;

    const float radii[] = {1.0f, 5.0f, 50.0f};
    const float fovs[]  = {25.0f, 45.0f, 75.0f};

    for (float r : radii) {
        for (float fov : fovs) {
            Camera cam;
            cam.setViewportSize(static_cast<uint32_t>(vpW), static_cast<uint32_t>(vpH));
            cam.setFromPose(glm::vec3(0.0f, 0.0f, r), glm::vec3(0.0f, 0.0f, 0.0f));

            const float dx = +120.0f;
            const float dy = +85.0f;
            const float expectedWorldPerPx =
                (2.0f * r * std::tan(glm::radians(fov) * 0.5f)) / vpH;

            cam.track(dx, dy, vpH, fov);

            // Target moves LEFT (-X) and UP (+Y) so world origin shifts RIGHT (+dx) & DOWN (+dy) on screen
            REQUIRE(cam.getTarget().x == Approx(-dx * expectedWorldPerPx).margin(1e-3f));
            REQUIRE(cam.getTarget().y == Approx(+dy * expectedWorldPerPx).margin(1e-3f));
            REQUIRE(cam.getRadius() == Approx(r).margin(1e-4f));

            const glm::vec2 shiftedPx =
                projectWorldToScreen(cam, glm::vec3(0.0f), vpW, vpH, fov, 0.01f, 5000.0f);
            REQUIRE(shiftedPx.x == Approx(vpW * 0.5f + dx).margin(0.5f));
            REQUIRE(shiftedPx.y == Approx(vpH * 0.5f + dy).margin(0.5f));
        }
    }

    SECTION("pan() uses tracked viewport height when viewportHeight <= 0") {
        Camera cam;
        cam.setViewportSize(1600u, 900u);
        cam.setFromPose(glm::vec3(0.0f, 0.0f, 10.0f), glm::vec3(0.0f));

        cam.pan(+90.0f, -45.0f);
        const glm::vec2 px = projectWorldToScreen(cam, glm::vec3(0.0f), 1600.0f, 900.0f, 45.0f);
        REQUIRE(px.x == Approx(800.0f + 90.0f).margin(0.5f));
        REQUIRE(px.y == Approx(450.0f - 45.0f).margin(0.5f));
    }
}

TEST_CASE("Camera: Exponential dolly/zoom symmetry and min/max radius bounds", "[core][camera][maya]") {
    Camera cam;
    cam.setFromPose(glm::vec3(0.0f, 0.0f, 10.0f), glm::vec3(0.0f));

    const float r0 = cam.getRadius();
    REQUIRE(r0 == Approx(10.0f).margin(1e-5f));

    // Right or down drag dollies IN exponentially; opposite restores exact radius
    cam.dolly(+150.0f, 0.0f);
    const float expectedIn = r0 * std::exp(-150.0f * Camera::kDefaultDollySensitivity);
    REQUIRE(cam.getRadius() == Approx(expectedIn).margin(1e-4f));
    REQUIRE(cam.getRadius() < r0);

    cam.dolly(-150.0f, 0.0f);
    REQUIRE(cam.getRadius() == Approx(r0).margin(1e-4f));

    cam.dolly(0.0f, +100.0f);
    REQUIRE(cam.getRadius() < r0);
    cam.dolly(0.0f, -100.0f);
    REQUIRE(cam.getRadius() == Approx(r0).margin(1e-4f));

    // Scroll wheel zoom symmetry
    cam.zoom(+3.0f * Camera::kDefaultScrollSensitivity);
    REQUIRE(cam.getRadius() < r0);
    cam.zoom(-3.0f * Camera::kDefaultScrollSensitivity);
    REQUIRE(cam.getRadius() == Approx(r0).margin(1e-4f));

    // Clamping to [kMinRadius, kMaxRadius]
    cam.dolly(+1.0e6f, +1.0e6f);
    REQUIRE(cam.getRadius() == Approx(Camera::kMinRadius).margin(1e-7f));
    REQUIRE(cam.getRadius() > 0.0f);

    cam.dolly(-1.0e6f, -1.0e6f);
    REQUIRE(cam.getRadius() == Approx(Camera::kMaxRadius).margin(1e-3f));

    cam.setRadius(-50.0f);
    REQUIRE(cam.getRadius() == Approx(Camera::kMinRadius).margin(1e-7f));

    cam.setRadius(1.0e9f);
    REQUIRE(cam.getRadius() == Approx(Camera::kMaxRadius).margin(1e-3f));
}

TEST_CASE("Camera: frameBounds() on miniature (1 mm), standard, huge (1 km) & degenerate scenes",
          "[core][camera]") {
    SECTION("Miniature 1 mm (0.001 m) scene") {
        Camera cam;
        const glm::vec3 bMin(-0.0005f, -0.0005f, -0.0005f);
        const glm::vec3 bMax(+0.0005f, +0.0005f, +0.0005f);
        cam.frameBounds(bMin, bMax, 45.0f);

        const float boundRadius = glm::length(bMax - bMin) * 0.5f;
        const float expectedDist = (boundRadius / std::sin(glm::radians(22.5f))) * 1.25f;
        REQUIRE(cam.getTarget() == glm::vec3(0.0f));
        REQUIRE(cam.getRadius() == Approx(expectedDist).margin(1e-5f));
        REQUIRE(cam.getRadius() >= Camera::kMinRadius);
        REQUIRE(cam.getRadius() < 0.01f);
        REQUIRE(isFiniteMatrix(cam.getViewMatrix()));
    }

    SECTION("Huge 1 km (1000 m) scene") {
        Camera cam;
        const glm::vec3 bMin(-500.0f, 0.0f, -500.0f);
        const glm::vec3 bMax(+500.0f, 1000.0f, +500.0f);
        cam.frameBounds(bMin, bMax, 45.0f);

        const glm::vec3 center  = 0.5f * (bMin + bMax);
        const float boundRadius = glm::length(bMax - bMin) * 0.5f;
        const float expectedDist = (boundRadius / std::sin(glm::radians(22.5f))) * 1.25f;

        REQUIRE(cam.getTarget().x == Approx(center.x).margin(1e-3f));
        REQUIRE(cam.getTarget().y == Approx(center.y).margin(1e-3f));
        REQUIRE(cam.getTarget().z == Approx(center.z).margin(1e-3f));
        REQUIRE(cam.getRadius() == Approx(expectedDist).margin(1e-1f));
        REQUIRE(cam.getRadius() <= Camera::kMaxRadius);
        REQUIRE(isFiniteMatrix(cam.getViewMatrix()));
    }

    SECTION("Degenerate zero-extent point bounds keeps valid finite radius") {
        Camera cam;
        const float radiusBefore = cam.getRadius();
        const glm::vec3 pt(4.0f, -2.0f, 7.0f);
        cam.frameBounds(pt, pt, 45.0f);

        REQUIRE(cam.getTarget() == pt);
        REQUIRE(cam.getRadius() == Approx(radiusBefore).margin(1e-5f));
        REQUIRE(isFiniteMatrix(cam.getViewMatrix()));
    }
}

TEST_CASE("Camera: getProjectionMatrix() Vulkan [0,1] depth, Y-flip & safety guards",
          "[core][camera]") {
    Camera cam;
    const float aspect = 16.0f / 9.0f;
    const float fov    = 60.0f;
    const float zNear  = 0.1f;
    const float zFar   = 250.0f;

    const glm::mat4 proj = cam.getProjectionMatrix(aspect, fov, zNear, zFar);
    REQUIRE(isFiniteMatrix(proj));

    // Vulkan clip-space Y is flipped (proj[1][1] < 0) so +Y in view space maps to -Y NDC (top)
    REQUIRE(proj[1][1] < 0.0f);
    REQUIRE(proj[0][0] > 0.0f);
    REQUIRE(std::abs(proj[1][1] / proj[0][0]) == Approx(aspect).margin(1e-4f));

    // Right-handed view space: camera looks down -Z; near plane maps to z=0.0, far plane maps to z=1.0
    const glm::vec4 clipNear = proj * glm::vec4(0.0f, 0.0f, -zNear, 1.0f);
    const glm::vec4 clipFar  = proj * glm::vec4(0.0f, 0.0f, -zFar, 1.0f);
    REQUIRE((clipNear.z / clipNear.w) == Approx(0.0f).margin(1e-5f));
    REQUIRE((clipFar.z / clipFar.w) == Approx(1.0f).margin(1e-5f));

    // Midpoint strictly inside (0, 1)
    const glm::vec4 clipMid = proj * glm::vec4(0.0f, 0.0f, -10.0f, 1.0f);
    const float ndcZMid     = clipMid.z / clipMid.w;
    REQUIRE(ndcZMid > 0.0f);
    REQUIRE(ndcZMid < 1.0f);

    // +Y view-space point projects to negative NDC Y (top of Vulkan framebuffer)
    const glm::vec4 clipUp = proj * glm::vec4(0.0f, 1.0f, -5.0f, 1.0f);
    REQUIRE((clipUp.y / clipUp.w) < 0.0f);

    // Safety guards for invalid aspect / near / far
    const glm::mat4 safeProj = cam.getProjectionMatrix(0.0f, 45.0f, -1.0f, -5.0f);
    REQUIRE(isFiniteMatrix(safeProj));
    REQUIRE(safeProj[1][1] < 0.0f);
}

TEST_CASE("Camera: setFromPose(), setViewportSize() & reset()", "[core][camera]") {
    SECTION("setFromPose round-trips arbitrary pose and keeps spherical params synced") {
        Camera cam;
        const glm::vec3 pos(3.0f, 4.0f, 5.0f);
        const glm::vec3 tgt(1.0f, 0.5f, -2.0f);
        const glm::vec3 up(0.0f, 2.0f, 0.0f); // unnormalized up must normalize cleanly

        cam.setFromPose(pos, tgt, up);

        REQUIRE(cam.getTarget() == tgt);
        REQUIRE(cam.getUp().y == Approx(1.0f).margin(1e-5f));
        REQUIRE(cam.getPosition().x == Approx(pos.x).margin(1e-4f));
        REQUIRE(cam.getPosition().y == Approx(pos.y).margin(1e-4f));
        REQUIRE(cam.getPosition().z == Approx(pos.z).margin(1e-4f));
        REQUIRE(cam.getRadius() == Approx(glm::length(pos - tgt)).margin(1e-4f));
        REQUIRE(isFiniteMatrix(cam.getViewMatrix()));
    }

    SECTION("setFromPose at exact vertical pole clamps cleanly with finite view matrix") {
        Camera cam;
        cam.setFromPose(glm::vec3(0.0f, 10.0f, 0.0f), glm::vec3(0.0f, 0.0f, 0.0f), glm::vec3(0.0f, 1.0f, 0.0f));
        REQUIRE(cam.getElevation() == Approx(glm::radians(Camera::kMaxElevationDegrees)).margin(1e-5f));
        REQUIRE(isFiniteMatrix(cam.getViewMatrix()));
    }

    SECTION("setFromPose with zero up preserves previous valid up vector") {
        Camera cam;
        cam.setUp(glm::vec3(0.0f, 1.0f, 0.0f));
        cam.setFromPose(glm::vec3(0.0f, 2.0f, 6.0f), glm::vec3(0.0f), glm::vec3(0.0f));
        REQUIRE(cam.getUp() == glm::vec3(0.0f, 1.0f, 0.0f));
    }

    SECTION("setViewportSize updates dimensions & aspect and ignores 0x0") {
        Camera cam;
        cam.setViewportSize(1600u, 500u);
        REQUIRE(cam.getViewportWidth() == 1600u);
        REQUIRE(cam.getViewportHeight() == 500u);
        REQUIRE(cam.getAspectRatio() == Approx(3.2f).margin(1e-5f));

        // 0x0 minimize must NOT corrupt aspect ratio or dimensions
        cam.setViewportSize(0u, 0u);
        REQUIRE(cam.getViewportWidth() == 1600u);
        REQUIRE(cam.getViewportHeight() == 500u);
        REQUIRE(cam.getAspectRatio() == Approx(3.2f).margin(1e-5f));

        // Parameterless getProjectionMatrix matches explicit tracked aspect, and 1..4-arg calls are unambiguous
        const glm::mat4 pDefault  = cam.getProjectionMatrix();
        const glm::mat4 pExplicit = cam.getProjectionMatrix(3.2f, 45.0f, 0.1f, 1000.0f);
        const glm::mat4 pOneArg   = cam.getProjectionMatrix(3.2f);
        const glm::mat4 pTwoArg   = cam.getProjectionMatrix(3.2f, 45.0f);
        const glm::mat4 pThreeArg = cam.getProjectionMatrix(3.2f, 45.0f, 0.1f);
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                REQUIRE(pDefault[c][r] == Approx(pExplicit[c][r]).margin(1e-6f));
                REQUIRE(pOneArg[c][r] == Approx(pExplicit[c][r]).margin(1e-6f));
                REQUIRE(pTwoArg[c][r] == Approx(pExplicit[c][r]).margin(1e-6f));
                REQUIRE(pThreeArg[c][r] == Approx(pExplicit[c][r]).margin(1e-6f));
            }
        }

        // setAspectRatio rejects non-finite / non-positive values
        cam.setAspectRatio(std::numeric_limits<float>::quiet_NaN());
        cam.setAspectRatio(-2.0f);
        cam.setAspectRatio(0.0f);
        REQUIRE(cam.getAspectRatio() == Approx(3.2f).margin(1e-5f));
    }

    SECTION("reset() restores canonical default pose") {
        Camera cam;
        cam.setFromPose(glm::vec3(50.0f, -20.0f, 10.0f), glm::vec3(1.0f, 2.0f, 3.0f));
        cam.reset();
        REQUIRE(cam.getTarget() == glm::vec3(0.0f));
        REQUIRE(cam.getUp() == glm::vec3(0.0f, 1.0f, 0.0f));
        REQUIRE(cam.getRadius() == Approx(3.5f).margin(1e-5f));
        REQUIRE(cam.getAzimuth() == Approx(glm::radians(45.0f)).margin(1e-5f));
        REQUIRE(cam.getElevation() == Approx(glm::radians(30.0f)).margin(1e-5f));
    }

    SECTION("setFromPose preserves subtle authored USD camera roll and rejects NaN inputs") {
        Camera cam;
        const float rollRad = glm::radians(0.8f); // Matches ALab renderCam ~0.8 deg Dutch roll
        const glm::vec3 rolledUp(std::sin(rollRad), std::cos(rollRad), 0.0f);
        const glm::vec3 pos(0.0f, 1.5f, 4.0f);
        const glm::vec3 tgt(0.0f, 1.5f, 0.0f);

        cam.setFromPose(pos, tgt, rolledUp);
        REQUIRE(cam.getUp().x == Approx(rolledUp.x).margin(1e-5f));
        REQUIRE(cam.getUp().y == Approx(rolledUp.y).margin(1e-5f));
        REQUIRE(cam.getCameraUp().x == Approx(rolledUp.x).margin(1e-4f));
        REQUIRE(cam.getCameraUp().y == Approx(rolledUp.y).margin(1e-4f));
        REQUIRE(glm::length(cam.getForward()) == Approx(1.0f).margin(1e-5f));
        REQUIRE(glm::length(cam.getRight()) == Approx(1.0f).margin(1e-5f));
        REQUIRE(glm::dot(cam.getForward(), cam.getRight()) == Approx(0.0f).margin(1e-5f));
        REQUIRE(glm::dot(cam.getCameraUp(), cam.getRight()) == Approx(0.0f).margin(1e-5f));

        // Non-finite inputs must not corrupt camera state
        const float nanVal = std::numeric_limits<float>::quiet_NaN();
        const glm::vec3 savedPos = cam.getPosition();
        cam.setPosition(glm::vec3(nanVal, 0.0f, 0.0f));
        cam.setTarget(glm::vec3(0.0f, nanVal, 0.0f));
        cam.setUp(glm::vec3(0.0f, 0.0f, nanVal));
        cam.setRadius(nanVal);
        cam.orbit(nanVal, nanVal);
        REQUIRE(cam.getPosition() == savedPos);
        REQUIRE(isFiniteMatrix(cam.getViewMatrix()));
    }

    SECTION("Projection matrix honors exact vertical fovY (not horizontal fovX) for UsdGeomCamera") {
        Camera cam;
        // 36x24mm filmback, focalLength = 24.14mm -> fovY = 2*atan(24 / (2*24.14)) = 52.87 deg
        const float fovYDeg = glm::degrees(2.0f * std::atan(24.0f / (2.0f * 24.14f)));
        const float aspect  = 36.0f / 24.0f; // 1.5
        const glm::mat4 proj = cam.getProjectionMatrix(aspect, fovYDeg, 0.1f, 1000.0f);

        const float expectedFy = 1.0f / std::tan(glm::radians(fovYDeg) * 0.5f);
        const float expectedFx = expectedFy / aspect;
        REQUIRE(proj[1][1] == Approx(-expectedFy).margin(1e-4f));
        REQUIRE(proj[0][0] == Approx(expectedFx).margin(1e-4f));
    }
}
